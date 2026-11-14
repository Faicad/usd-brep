// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// SmApiStepIo.cpp — STEP AP203 (ISO-10303-21) import / export for smlib.
//
// Ported from brepkit `crates/io/src/step/reader.rs` and `writer.rs`.
// Everything (Part21 lexing, entity mapping, topology rebuild, serialization)
// lives in the kernel so the wasm build carries no TS-side format code and the
// browser/mini-program never needs OpenCascade.
//
// Import:  parse -> build surfaces/curves -> trim -> faces -> merge -> stitch
//          -> heal.
// Export:  walk SmBrep faces/loops/edges -> emit AP203 entities (analytic
//          surfaces written as native STEP entities, NURBS written as
//          B_SPLINE_*_WITH_KNOTS with optional RATIONAL_* weights).
//
// Bridge convention (same as SmApiStlIo): one malloc'ed buffer per call, caller
// frees with the exported `free`; 0 return => *pStatus holds the SmApiStatus.

#include "StdAfx.h"

#include <SmApiStepIo.h>

#include <SmApiBrep.h>
#include <SmApiCurves.h>
#include <SmApiGeneral.h>
#include <SmApiHeal.h>
#include <SmApiTrimmedSurfaces.h>
#include <SmApiTypes.h>

#include <SmAxis2Placement.h>
#include <SmBrep.h>
#include <SmBSplineCurve.h>
#include <SmCircle.h>
#include <SmCone.h>
#include <SmContext.h>
#include <SmCoreTypes.h>
#include <SmCurve.h>
#include <SmCurveTypes.h>
#include <SmCylinder.h>
#include <SmEdge.h>
#include <SmEdgeuse.h>
#include <SmEllipse.h>
#include <SmExtent1d.h>
#include <SmFace.h>
#include <SmFaceuse.h>
#include <SmLine.h>
#include <SmLoop.h>
#include <SmNurbs.h>
#include <SmPlane.h>
#include <SmTrimmingTools.h>
#include <SmRegion.h>
#include <SmShell.h>
#include <SmSphere.h>
#include <SmSurface.h>
#include <SmTorus.h>
#include <SmVertex.h>

#include <NL_Geometry.h>
#include <NL_Nurbsdef.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" {

namespace {

const double kPi = 3.14159265358979323846;

// STEP analytic surfaces are unbounded; the kernel still needs a finite STEP UV
// domain on every one of them before it can be trimmed. SmApiCreateCylinder /
// SmApiCreateCone set one right after CreateCanonical, so this mirrors that:
// full turn in u, and a span large enough for any plausible model in v.
const double kStepSurfaceHalfHeight = 1.0e4;

// Records the importer's current step in a fixed buffer. A wasm trap kills the
// call but not the instance's memory, so the harness can read this back and say
// *where* the kernel died instead of only "invalid funcref table index".
// Debug aid only — it never influences the topology that gets produced.
char g_stepPhase[192] = {0};

void setPhase(const char* s) { std::snprintf(g_stepPhase, sizeof(g_stepPhase), "%s", s); }

void setPhaseId(const char* what, unsigned long long id) {
  std::snprintf(g_stepPhase, sizeof(g_stepPhase), "%s #%llu", what, id);
}

// Description of the last import failure, read back through SmApiStepLastError().
// Without it every rejection surfaces as a bare SM_ERR_INVALID_INPUT and the
// caller cannot tell "not Part21" from "unsupported surface #123".
// Function-local static on purpose: a namespace-scope std::string would add a
// dynamic initializer (`_GLOBAL__sub_I_*`) to the wasm module, which both runs
// at startup and leaks into symbol-export lists.
std::string& stepError() {
  static std::string s;
  return s;
}

typedef unsigned long long U64;

struct Vec3 {
  double x, y, z;
  Vec3() : x(0), y(0), z(0) {}
  Vec3(double a, double b, double c) : x(a), y(b), z(c) {}
};

inline Vec3 sub(const Vec3& a, const Vec3& b) { return Vec3(a.x - b.x, a.y - b.y, a.z - b.z); }
inline Vec3 cross(const Vec3& a, const Vec3& b) {
  return Vec3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
inline double dot(const Vec3& a, const Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline double norm(const Vec3& a) { return std::sqrt(dot(a, a)); }
inline Vec3 unit(const Vec3& a) {
  const double n = norm(a);
  return (n < 1e-15) ? Vec3(0, 0, 1) : Vec3(a.x / n, a.y / n, a.z / n);
}
inline SmPoint3d toPoint(const Vec3& v) { return SmPoint3d(v.x, v.y, v.z); }
inline SmVector3d toVector(const Vec3& v) { return SmVector3d(v.x, v.y, v.z); }

// Bucket id for a unit normal, by dominant axis and its sign (0..5).
// Used as a cheap first-pass filter for coplanar dedupe: two normals that are
// within 1e-9 of each other can never fall into different buckets, because the
// dominant component is separated from the runners-up by far more than float
// noise for any normal that is not near a 45-degree tie.
inline int axisBucket(const Vec3& n) {
  const double ax = std::fabs(n.x), ay = std::fabs(n.y), az = std::fabs(n.z);
  if (ax >= ay && ax >= az) return (n.x >= 0.0) ? 0 : 3;
  if (ay >= az) return (n.y >= 0.0) ? 1 : 4;
  return (n.z >= 0.0) ? 2 : 5;
}

// ── tiny string helpers ────────────────────────────────────────────────
std::string trim(const std::string& s) {
  size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
  return s.substr(a, b - a);
}
// Trailing ')' and ';' belong to the entity's own delimiters, not to the value.
//
// splitArgs() keeps ')' in the piece it is scanning (it only tracks paren depth
// to avoid splitting nested lists), so the last attribute of
// ORIENTED_EDGE('',*,*,#55,.F.)) arrives as ".F.)" and a bare
// endsWith(trim(v), ".F.") never matched. Every orientation flag in the file --
// ORIENTED_EDGE, FACE_OUTER_BOUND, ADVANCED_FACE -- therefore read as .T., which
// turned a cylinder's seam edge into two co-directional lines and left its side
// loop open by the full height. Strip the delimiters before comparing.
std::string attrValue(const std::string& s) {
  std::string t = trim(s);
  while (!t.empty() && (t[t.size() - 1] == ')' || t[t.size() - 1] == ';')) {
    t.erase(t.size() - 1);
    t = trim(t);
  }
  return t;
}
std::string upper(std::string s) {
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] >= 'a' && s[i] <= 'z') s[i] = (char)(s[i] - 'a' + 'A');
  }
  return s;
}
bool startsWith(const std::string& s, const char* p) { return s.compare(0, std::strlen(p), p) == 0; }
bool endsWith(const std::string& s, const char* p) {
  const size_t n = std::strlen(p);
  return s.size() >= n && s.compare(s.size() - n, n, p) == 0;
}
// A STEP boolean attribute reads .T./.F. (short form) or .TRUE./.FALSE..
bool isFalseFlag(const std::string& s) {
  const std::string t = attrValue(s);
  return endsWith(t, ".F.") || endsWith(t, ".FALSE.");
}

// ── Part21 entity table ────────────────────────────────────────────────
struct Entity {
  std::string type;
  std::string attrs;  // text between the entity's outermost parentheses
};

typedef std::unordered_map<U64, Entity> EntityMap;

// Split a Part21 statement stream on ';' at paren depth 0 and outside strings.
std::vector<std::string> splitStatements(const std::string& text) {
  std::vector<std::string> out;
  std::string cur;
  bool inStr = false;
  int depth = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (inStr) {
      cur.push_back(c);
      if (c == '\'') {
        if (i + 1 < text.size() && text[i + 1] == '\'') {
          cur.push_back(text[++i]);  // escaped quote
        } else {
          inStr = false;
        }
      }
      continue;
    }
    if (c == '\'') { inStr = true; cur.push_back(c); continue; }
    if (c == '(') { ++depth; cur.push_back(c); continue; }
    if (c == ')') { if (depth > 0) --depth; cur.push_back(c); continue; }
    if (c == ';' && depth == 0) { out.push_back(cur); cur.clear(); continue; }
    cur.push_back(c);
  }
  if (!trim(cur).empty()) out.push_back(cur);
  return out;
}

// Split args on top-level commas.
void splitArgs(const std::string& s, std::vector<std::string>& out) {
  out.clear();
  std::string cur;
  bool inStr = false;
  int depth = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (inStr) {
      cur.push_back(c);
      if (c == '\'') {
        if (i + 1 < s.size() && s[i + 1] == '\'') cur.push_back(s[++i]);
        else inStr = false;
      }
      continue;
    }
    if (c == '\'') { inStr = true; cur.push_back(c); continue; }
    if (c == '(') { ++depth; cur.push_back(c); continue; }
    if (c == ')') { if (depth > 0) --depth; cur.push_back(c); continue; }
    if (c == ',' && depth == 0) { out.push_back(trim(cur)); cur.clear(); continue; }
    cur.push_back(c);
  }
  out.push_back(trim(cur));
}

U64 refOf(const std::string& s) {
  const std::string t = trim(s);
  if (t.size() < 2 || t[0] != '#') return 0;
  return std::strtoull(t.c_str() + 1, nullptr, 10);
}

void collectRefs(const std::string& s, std::vector<U64>& out) {
  bool inStr = false;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (inStr) {
      if (c == '\'') {
        if (i + 1 < s.size() && s[i + 1] == '\'') ++i;
        else inStr = false;
      }
      continue;
    }
    if (c == '\'') { inStr = true; continue; }
    if (c == '#') {
      size_t j = i + 1;
      while (j < s.size() && s[j] >= '0' && s[j] <= '9') ++j;
      if (j > i + 1) out.push_back(std::strtoull(s.substr(i + 1, j - i - 1).c_str(), nullptr, 10));
      i = j - 1;
    }
  }
}

void collectFloats(const std::string& s, std::vector<double>& out) {
  bool inStr = false;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (inStr) {
      if (c == '\'') {
        if (i + 1 < s.size() && s[i + 1] == '\'') ++i;
        else inStr = false;
      }
      continue;
    }
    if (c == '\'') { inStr = true; continue; }
    if (c == '#') {  // skip a reference so its digits are not read as a number
      size_t j = i + 1;
      while (j < s.size() && ((s[j] >= '0' && s[j] <= '9') || s[j] == '.')) ++j;
      i = j - 1;
      continue;
    }
    if ((c >= '0' && c <= '9') || (c == '-' || c == '+' || c == '.') || c == 'E' || c == 'e') {
      const char* start = s.c_str() + i;
      char* end = nullptr;
      const double v = std::strtod(start, &end);
      if (end && end != start) {
        out.push_back(v);
        i = (size_t)(end - s.c_str()) - 1;
      }
    }
  }
}

int intOf(const std::string& s, int defVal) {
  const std::string t = trim(s);
  if (t.empty()) return defVal;
  return (int)std::strtol(t.c_str(), nullptr, 10);
}

bool parseEntityStatement(const std::string& stmt, U64& id, Entity& e) {
  const size_t eq = stmt.find('=');
  if (eq == std::string::npos) return false;
  const std::string idPart = trim(stmt.substr(0, eq));
  if (idPart.empty() || idPart[0] != '#') return false;
  id = std::strtoull(idPart.c_str() + 1, nullptr, 10);

  std::string rest = trim(stmt.substr(eq + 1));
  if (rest.empty()) return false;
  if (rest[0] == '(') {
    // Complex (composite) entity record: (A(...) B(...) ...)
    const size_t last = rest.rfind(')');
    e.type = "COMPOSITE";
    e.attrs = rest.substr(1, (last == std::string::npos ? rest.size() : last) - 1);
    return true;
  }
  const size_t par = rest.find('(');
  if (par == std::string::npos) return false;
  const size_t last = rest.rfind(')');
  e.type = upper(trim(rest.substr(0, par)));
  e.attrs = rest.substr(par + 1, (last == std::string::npos ? rest.size() : last) - (par + 1));
  return true;
}

bool parseEntities(const std::string& text, EntityMap& out) {
  const size_t dataPos = text.find("DATA;");
  if (dataPos == std::string::npos) return false;
  // Everything after "DATA;" up to the matching "ENDSEC;".
  std::string dataSection = text.substr(dataPos + 5);
  const size_t endPos = dataSection.find("ENDSEC;");
  if (endPos != std::string::npos) dataSection = dataSection.substr(0, endPos);

  const std::vector<std::string> stmts = splitStatements(dataSection);
  for (size_t i = 0; i < stmts.size(); ++i) {
    U64 id = 0;
    Entity e;
    if (parseEntityStatement(stmts[i], id, e)) out[id] = e;
  }
  return !out.empty();
}

// Find a named component inside a composite record and return its attrs.
bool componentAttrs(const std::string& attrs, const char* name, std::string& out) {
  const std::string key = std::string(name) + "(";
  size_t p = attrs.find(key);
  if (p == std::string::npos) return false;
  p += key.size();
  int depth = 0;
  bool inStr = false;
  size_t end = std::string::npos;
  for (size_t i = p; i < attrs.size(); ++i) {
    const char c = attrs[i];
    if (inStr) {
      if (c == '\'') {
        if (i + 1 < attrs.size() && attrs[i + 1] == '\'') ++i;
        else inStr = false;
      }
      continue;
    }
    if (c == '\'') { inStr = true; continue; }
    if (c == '(') ++depth;
    else if (c == ')') {
      if (depth == 0) { end = i; break; }
      --depth;
    }
  }
  if (end == std::string::npos) return false;
  out = attrs.substr(p, end - p);
  return true;
}

// ── geometric frame from STEP AXIS2_PLACEMENT_3D ────────────────────────
struct Frame {
  Vec3 o;
  Vec3 x, y, z;
};

// ── import builder ─────────────────────────────────────────────────────
class StepImporter {
 public:
  StepImporter(const EntityMap& ents, SmContext* ctx) : m_ents(ents), m_ctx(ctx) {}

  SmBrep* build(std::string& err);

  /// Why the most recent buildFace() returned nullptr (diagnostics only).
  const std::string& why() const { return m_why; }

 private:
  const Entity& ent(U64 id, bool& ok) const {
    EntityMap::const_iterator it = m_ents.find(id);
    if (it == m_ents.end()) { ok = false; static Entity kEmpty; return kEmpty; }
    ok = true;
    return it->second;
  }

  bool pointOf(U64 id, Vec3& out);
  bool dirOf(U64 id, Vec3& out);
  bool frameOf(U64 id, Frame& out);
  bool vertexPoint(U64 vertexRef, Vec3& out);

  SmSurface* buildSurface(U64 id);
  SmCurve* buildCurve(U64 id);
  SmCurve* buildEdgeCurve(U64 id, bool forward);
  /// Peel SURFACE_CURVE / SEAM_CURVE / INTERSECTION_CURVE wrappers down to the
  /// underlying geometry entity (LINE / CIRCLE / ELLIPSE / B_SPLINE_*).
  U64 baseCurveRef(U64 id) const;

  bool buildLoop(U64 loopRef, bool loopFlip, std::vector<SmCurve*>& outCurves);
  SmBrep* buildFace(U64 faceRef, bool flipShell);

  void cleanupCurves(std::vector<SmCurve*>& curves) {
    for (size_t i = 0; i < curves.size(); ++i) delete curves[i];
    curves.clear();
  }

  const char* builtAs(SmCurve* c) {
    std::unordered_map<const void*, std::string>::const_iterator it = m_typeOf.find((const void*)c);
    return it == m_typeOf.end() ? "?" : it->second.c_str();
  }

  // The trim path requires each loop's curves to meet end to end; when it says
  // no it says so with a bare SM_ERR. Measure the worst end-to-end gap per loop
  // so a rejected face reports a number instead of "status 1001".
  std::string loopGapReport(const std::vector<SmCurve*>& curves,
                            const SmTArray<ULONG>& counts) {
    std::string r;
    size_t base = 0;
    for (ULONG li = 0; li < counts.GetSize(); ++li) {
      const size_t n = (size_t)counts[li];
      if (n == 0 || base + n > curves.size()) break;
      double worst = 0.0;
      size_t worstAt = 0;
      SmPoint3d worstEnd, worstStart;
      for (size_t i = 0; i < n; ++i) {
        SmPoint3d s0, e0, s1, e1;
        curves[base + i]->GetEnds(s0, e0);
        curves[base + (i + 1) % n]->GetEnds(s1, e1);
        const double dx = e0.x - s1.x, dy = e0.y - s1.y, dz = e0.z - s1.z;
        const double g = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (g > worst) { worst = g; worstAt = i; worstEnd = e0; worstStart = s1; }
      }
      char b[320];
      std::snprintf(b, sizeof(b),
                    " [loop %lu: %lu curves, worst gap %.6g after curve %lu: end(%.4g,%.4g,%.4g) vs next start(%.4g,%.4g,%.4g)]",
                    (unsigned long)li, (unsigned long)n, worst, (unsigned long)worstAt,
                    worstEnd.x, worstEnd.y, worstEnd.z,
                    worstStart.x, worstStart.y, worstStart.z);
      r += b;
      // Per-curve endpoints, so a mismatch can be read off directly instead of
      // guessed from one aggregate number.
      for (size_t i = 0; i < n && i < 8; ++i) {
        SmPoint3d s0, e0;
        curves[base + i]->GetEnds(s0, e0);
        const char kind = dynamic_cast<SmLine*>(curves[base + i])     ? 'L'
                          : dynamic_cast<SmCircle*>(curves[base + i]) ? 'C'
                          : dynamic_cast<SmEllipse*>(curves[base + i]) ? 'E'
                          : dynamic_cast<SmBSplineCurve*>(curves[base + i]) ? 'B'
                                                                            : '?';
        char c[320];
        std::snprintf(c, sizeof(c), " (c%lu%c@%p:%s (%.4g,%.4g,%.4g)->(%.4g,%.4g,%.4g))",
                      (unsigned long)i, kind, (void*)curves[base + i],
                      builtAs(curves[base + i]),
                      s0.x, s0.y, s0.z, e0.x, e0.y, e0.z);
        r += c;
      }
      base += n;
    }
    return r;
  }

  double paramSearch(SmCurve* curve, const Vec3& target);

  const EntityMap& m_ents;
  SmContext* m_ctx;
  std::string m_why;
  // What each constructed curve was built from, for the failure report only.
  std::unordered_map<const void*, std::string> m_typeOf;
};

bool StepImporter::pointOf(U64 id, Vec3& out) {
  bool ok = false;
  const Entity& e = ent(id, ok);
  if (!ok || e.type != "CARTESIAN_POINT") return false;
  std::vector<std::string> a;
  splitArgs(e.attrs, a);
  std::vector<double> f;
  collectFloats(a.size() > 1 ? a[1] : e.attrs, f);
  if (f.size() < 2) return false;
  out = Vec3(f[0], f[1], f.size() > 2 ? f[2] : 0.0);
  return true;
}

bool StepImporter::dirOf(U64 id, Vec3& out) {
  bool ok = false;
  const Entity& e = ent(id, ok);
  if (!ok) return false;
  if (e.type == "DIRECTION") {
    std::vector<std::string> a;
    splitArgs(e.attrs, a);
    std::vector<double> f;
    collectFloats(a.size() > 1 ? a[1] : e.attrs, f);
    if (f.size() < 2) return false;
    out = Vec3(f[0], f[1], f.size() > 2 ? f[2] : 0.0);
    return true;
  }
  if (e.type == "VECTOR") {
    std::vector<std::string> a;
    splitArgs(e.attrs, a);
    // VECTOR(name, direction_ref, magnitude)
    Vec3 d;
    if (a.size() > 1 && dirOf(refOf(a[1]), d)) {
      double mag = 1.0;
      if (a.size() > 2) { std::vector<double> f; collectFloats(a[a.size() - 1], f); if (!f.empty()) mag = f[0]; }
      out = Vec3(d.x * mag, d.y * mag, d.z * mag);
      return true;
    }
  }
  return false;
}

bool StepImporter::frameOf(U64 id, Frame& out) {
  bool ok = false;
  const Entity& e = ent(id, ok);
  if (!ok || e.type != "AXIS2_PLACEMENT_3D") return false;
  std::vector<std::string> a;
  splitArgs(e.attrs, a);
  if (a.size() < 3) return false;
  if (!pointOf(refOf(a[1]), out.o)) return false;
  if (!dirOf(refOf(a[2]), out.z)) return false;
  Vec3 xref;
  if (a.size() > 3 && !trim(a[3]).empty() && trim(a[3]) != "$" && dirOf(refOf(a[3]), xref)) {
    out.x = unit(xref);
  } else {
    // pick any axis not parallel to z
    Vec3 cand = (std::fabs(out.z.x) < 0.9) ? Vec3(1, 0, 0) : Vec3(0, 1, 0);
    out.x = unit(cand);
  }
  out.z = unit(out.z);
  out.y = unit(cross(out.z, out.x));
  out.x = unit(cross(out.y, out.z));
  return true;
}

bool StepImporter::vertexPoint(U64 vertexRef, Vec3& out) {
  bool ok = false;
  const Entity& e = ent(vertexRef, ok);
  if (!ok) return false;
  if (e.type == "VERTEX_POINT") {
    std::vector<std::string> a;
    splitArgs(e.attrs, a);
    if (a.size() < 2) return false;
    return pointOf(refOf(a[1]), out);
  }
  return pointOf(vertexRef, out);
}

// ── surfaces ───────────────────────────────────────────────────────────
SmSurface* StepImporter::buildSurface(U64 id) {
  bool ok = false;
  const Entity& e = ent(id, ok);
  if (!ok) return nullptr;
  std::vector<std::string> a;
  splitArgs(e.attrs, a);

  if (e.type == "PLANE") {
    Frame f;
    if (a.size() < 2 || !frameOf(refOf(a[1]), f)) return nullptr;
    SmAxis2Placement fr;
    fr.SetCanonical(toPoint(f.o), toVector(f.x), toVector(f.y));
    SmPlane* p = nullptr;
    if (SmPlane::CreateCanonical(*m_ctx, fr, p) != SM_SUCCESS) return nullptr;
    return p;
  }
  if (e.type == "CYLINDRICAL_SURFACE") {
    Frame f;
    if (a.size() < 3 || !frameOf(refOf(a[1]), f)) return nullptr;
    std::vector<double> fv;
    collectFloats(a[2], fv);
    if (fv.empty()) return nullptr;
    SmAxis2Placement fr;
    fr.SetCanonical(toPoint(f.o), toVector(f.x), toVector(f.y));
    SmCylinder* p = nullptr;
    if (SmCylinder::CreateCanonical(*m_ctx, fr, fv[0], p) != SM_SUCCESS) return nullptr;
    // Leave the surface on its natural parameterization. AdjustSTEPUVDomain does
    // not just record limits: it expands and re-trims the geometry
    // (SmBSplineSurface::AdjustSTEPUVDomain -> TrimWithDomain), and any domain
    // that does not match this face's own extent silently rescales the
    // parameterization the trimming curves are dropped into.
    return p;
  }
  if (e.type == "CONICAL_SURFACE") {
    Frame f;
    if (a.size() < 4 || !frameOf(refOf(a[1]), f)) return nullptr;
    std::vector<double> fv;
    collectFloats(a[2], fv);
    std::vector<double> av;
    collectFloats(a[3], av);
    if (fv.empty() || av.empty()) return nullptr;
    const double r = fv[0];
    const double semiDeg = av[0] * 180.0 / kPi;  // STEP semi-angle is radians
    const double H = 2.0 * kStepSurfaceHalfHeight;
    const double rTop = r + H * std::tan(semiDeg * kPi / 180.0);
    SmAxis2Placement fr;
    fr.SetCanonical(toPoint(f.o), toVector(f.x), toVector(f.y));
    SmCone* p = nullptr;
    if (SmCone::CreateCanonical(*m_ctx, fr, r, rTop, H, p) != SM_SUCCESS) return nullptr;
    return p;
  }
  if (e.type == "SPHERICAL_SURFACE") {
    Frame f;
    if (a.size() < 3 || !frameOf(refOf(a[1]), f)) return nullptr;
    std::vector<double> fv;
    collectFloats(a[2], fv);
    if (fv.empty()) return nullptr;
    SmAxis2Placement fr;
    fr.SetCanonical(toPoint(f.o), toVector(f.x), toVector(f.y));
    SmSphere* p = nullptr;
    if (SmSphere::CreateCanonical(*m_ctx, fr, fv[0], p) != SM_SUCCESS) return nullptr;
    return p;
  }
  if (e.type == "TOROIDAL_SURFACE") {
    Frame f;
    if (a.size() < 4 || !frameOf(refOf(a[1]), f)) return nullptr;
    std::vector<double> maj, mnr;
    collectFloats(a[2], maj);
    collectFloats(a[3], mnr);
    if (maj.empty() || mnr.empty()) return nullptr;
    SmAxis2Placement fr;
    fr.SetCanonical(toPoint(f.o), toVector(f.x), toVector(f.y));
    SmTorus* p = nullptr;
    if (SmTorus::CreateCanonical(*m_ctx, fr, maj[0], mnr[0], p) != SM_SUCCESS) return nullptr;
    return p;
  }
  // SURFACE_OF_LINEAR_EXTRUSION / B_SPLINE_SURFACE(_WITH_KNOTS): not yet
  // reconstructed analytically in this port; report by returning nullptr so the
  // caller fails loudly instead of dropping geometry.
  m_why = "surface type " + e.type + " not supported by this port";
  return nullptr;
}

// ── curves ─────────────────────────────────────────────────────────────
SmCurve* StepImporter::buildCurve(U64 id) {
  bool ok = false;
  const Entity& e = ent(id, ok);
  if (!ok) return nullptr;

  if (e.type == "SURFACE_CURVE" || e.type == "SEAM_CURVE" || e.type == "INTERSECTION_CURVE") {
    std::vector<std::string> a;
    splitArgs(e.attrs, a);
    if (a.size() >= 2) return buildCurve(refOf(a[1]));
    return nullptr;
  }

  if (e.type == "CIRCLE") {
    std::vector<std::string> a;
    splitArgs(e.attrs, a);
    Frame f;
    if (a.size() < 3 || !frameOf(refOf(a[1]), f)) return nullptr;
    std::vector<double> fv;
    collectFloats(a[2], fv);
    if (fv.empty()) return nullptr;
    return new (*m_ctx) SmCircle(toPoint(f.o), toVector(f.x), toVector(f.y),
                                 SmExtent1d(0.0, 360.0), fv[0], 3, m_ctx);
  }
  if (e.type == "ELLIPSE") {
    std::vector<std::string> a;
    splitArgs(e.attrs, a);
    Frame f;
    if (a.size() < 4 || !frameOf(refOf(a[1]), f)) return nullptr;
    std::vector<double> rx, ry;
    collectFloats(a[2], rx);
    collectFloats(a[3], ry);
    if (rx.empty() || ry.empty()) return nullptr;
    return new (*m_ctx) SmEllipse(toPoint(f.o), toVector(f.x), toVector(f.y),
                                  SmExtent1d(0.0, 360.0), rx[0], ry[0], 3, m_ctx);
  }

  // B_SPLINE_CURVE_WITH_KNOTS (plain or composite/rational)
  std::string bsAttrs;
  std::string wAttrs;
  bool isBspline = false;
  if (e.type == "B_SPLINE_CURVE_WITH_KNOTS") {
    bsAttrs = e.attrs;
    isBspline = true;
  } else if (e.type == "COMPOSITE") {
    if (componentAttrs(e.attrs, "B_SPLINE_CURVE_WITH_KNOTS", bsAttrs)) isBspline = true;
    componentAttrs(e.attrs, "RATIONAL_B_SPLINE_CURVE", wAttrs);
  }
  if (isBspline) {
    std::vector<std::string> a;
    splitArgs(bsAttrs, a);
    // name, degree, (cp refs), form, closed, selfint, (mults), (knots), knotspec
    if (a.size() < 8) return nullptr;
    const int deg = intOf(a[1], 0);
    std::vector<U64> cpRefs;
    collectRefs(a[2], cpRefs);
    std::vector<double> multsF, knotsF;
    collectFloats(a[6], multsF);
    collectFloats(a[7], knotsF);
    std::vector<double> weights;
    if (!wAttrs.empty()) collectFloats(wAttrs, weights);

    const size_t nCp = cpRefs.size();
    if (nCp < 2 || (int)nCp < deg + 1) return nullptr;
    std::vector<double> U;
    U.reserve(multsF.size() + 8);
    for (size_t i = 0; i < multsF.size() && i < knotsF.size(); ++i) {
      const int m = (int)std::llround(multsF[i]);
      for (int k = 0; k < m; ++k) U.push_back(knotsF[i]);
    }
    if (U.size() < nCp + deg + 1) return nullptr;  // malformed

    gw_CPOINT* Pw = (gw_CPOINT*)::malloc(sizeof(gw_CPOINT) * nCp);
    double* Uarr = (double*)::malloc(sizeof(double) * U.size());
    if (!Pw || !Uarr) { ::free(Pw); ::free(Uarr); return nullptr; }
    for (size_t i = 0; i < nCp; ++i) {
      Vec3 p;
      if (!pointOf(cpRefs[i], p)) { ::free(Pw); ::free(Uarr); return nullptr; }
      const double w = (i < weights.size()) ? weights[i] : 1.0;
      const bool rational = !weights.empty();
      Pw[i].x = rational ? p.x * w : p.x;
      Pw[i].y = rational ? p.y * w : p.y;
      Pw[i].z = rational ? p.z * w : p.z;
      Pw[i].w = rational ? w : NL_NOW;
    }
    for (size_t i = 0; i < U.size(); ++i) Uarr[i] = U[i];
    SmBSplineCurve* c = new (*m_ctx) SmBSplineCurve(
        3, (ULONG)(nCp - 1), (ULONG)(U.size() - 1), (short)deg, Pw, Uarr, m_ctx);
    ::free(Pw);
    ::free(Uarr);
    return c;
  }
  return nullptr;
}

// Coarse inverse-evaluate: find the parameter whose point is nearest target.
double StepImporter::paramSearch(SmCurve* curve, const Vec3& target) {
  SmExtent1d dom = curve->GetSTEPInterval();
  const double t0 = dom.GetMin();
  const double t1 = dom.GetMax();
  if (!(t1 > t0)) return t0;
  const int N = 200;
  double bestT = t0, bestD = 1e300;
  for (int i = 0; i <= N; ++i) {
    const double t = t0 + (t1 - t0) * ((double)i / (double)N);
    SmPoint3d pt;
    if (curve->EvaluatePoint(t, pt) != SM_SUCCESS) continue;
    const double d = (pt.x - target.x) * (pt.x - target.x) +
                     (pt.y - target.y) * (pt.y - target.y) +
                     (pt.z - target.z) * (pt.z - target.z);
    if (d < bestD) { bestD = d; bestT = t; }
  }
  return bestT;
}

// Peel SURFACE_CURVE / SEAM_CURVE / INTERSECTION_CURVE wrappers to the
// underlying geometry record. Attribute 1 of each wrapper is the 3d curve; the
// remaining attributes are PCURVEs / master representation, which are only
// needed for parametric trimming (not for the 3d topology rebuild).
U64 StepImporter::baseCurveRef(U64 id) const {
  for (int guard = 0; guard < 8; ++guard) {
    bool ok = false;
    const Entity& e = ent(id, ok);
    if (!ok) return 0;
    if (e.type != "SURFACE_CURVE" && e.type != "SEAM_CURVE" && e.type != "INTERSECTION_CURVE") return id;
    std::vector<std::string> a;
    splitArgs(e.attrs, a);
    if (a.size() < 2) return 0;
    const U64 next = refOf(a[1]);
    if (next == 0) return 0;
    id = next;
  }
  return 0;
}

SmCurve* StepImporter::buildEdgeCurve(U64 id, bool forward) {
  setPhaseId(forward ? "edgeCurve" : "edgeCurveRev", id);
  bool ok = false;
  const Entity& e = ent(id, ok);
  if (!ok || e.type != "EDGE_CURVE") return nullptr;
  std::vector<std::string> a;
  splitArgs(e.attrs, a);
  if (a.size() < 4) return nullptr;
  Vec3 p1, p2;
  if (!vertexPoint(refOf(a[1]), p1) || !vertexPoint(refOf(a[2]), p2)) return nullptr;
  if (!forward) std::swap(p1, p2);

  // The geometry reference is almost always a SURFACE_CURVE (with PCURVEs) even
  // when the edge itself is a plain line — the real-world exporters (OCCT and
  // friends) never put LINE directly on EDGE_CURVE. Peel the wrapper first,
  // otherwise a straight edge falls through to the analytic-curve path and dies
  // as "unsupported".
  const U64 curveRef = refOf(a[3]);
  const U64 geomRef = baseCurveRef(curveRef);
  bool cok = false;
  const Entity& ce = ent(geomRef != 0 ? geomRef : curveRef, cok);
  const std::string ctype = cok ? ce.type : std::string();

  // LINE (or a surface curve/line): exact segment between the two vertices.
  if (ctype == "LINE") {
    SmLine* l = nullptr;
    if (SmApiCreateLineSegment(toPoint(p1), toPoint(p2), l) != SM_SUCCESS) {
      m_why = "SmApiCreateLineSegment failed for edge #" + std::to_string((unsigned long long)id);
      return nullptr;
    }
    m_typeOf[(const void*)l] = "LINESEG:" + std::to_string((unsigned long long)id);
    return l;
  }

  SmCurve* base = buildCurve(geomRef != 0 ? geomRef : curveRef);
  if (!base) {
    if (m_why.empty()) m_why = "curve type " + (ctype.empty() ? std::string("?") : ctype) + " unsupported";
    return nullptr;
  }

  if (SmCircle* circ = dynamic_cast<SmCircle*>(base)) {
    const Vec3 c = Vec3(circ->GetPosition().GetOriginRef().x,
                        circ->GetPosition().GetOriginRef().y,
                        circ->GetPosition().GetOriginRef().z);
    const Vec3 ax = Vec3(circ->GetPosition().GetXAxisRef().x,
                         circ->GetPosition().GetXAxisRef().y,
                         circ->GetPosition().GetXAxisRef().z);
    const Vec3 ay = Vec3(circ->GetPosition().GetYAxisRef().x,
                         circ->GetPosition().GetYAxisRef().y,
                         circ->GetPosition().GetYAxisRef().z);
    const Vec3 d1 = sub(p1, c), d2 = sub(p2, c);
    double a0 = std::atan2(dot(d1, ay), dot(d1, ax)) * 180.0 / kPi;
    double a1 = std::atan2(dot(d2, ay), dot(d2, ax)) * 180.0 / kPi;
    if (norm(sub(p1, p2)) < 1e-9) { a0 = 0.0; a1 = 360.0; }
    else { while (a1 <= a0) a1 += 360.0; }
    circ->AdjustSTEPInterval(SmExtent1d(a0, a1));
    m_typeOf[(const void*)circ] = "CIRCLE:" + std::to_string((unsigned long long)id) +
                                  "[" + std::to_string(a0) + "," + std::to_string(a1) + "]";
    return circ;
  }
  if (SmEllipse* ell = dynamic_cast<SmEllipse*>(base)) {
    const SmPoint3d co = ell->GetPosition().GetOriginRef();
    const Vec3 c(co.x, co.y, co.z);
    const Vec3 ax(ell->GetPosition().GetXAxisRef().x, ell->GetPosition().GetXAxisRef().y,
                  ell->GetPosition().GetXAxisRef().z);
    const Vec3 ay(ell->GetPosition().GetYAxisRef().x, ell->GetPosition().GetYAxisRef().y,
                  ell->GetPosition().GetYAxisRef().z);
    const double rx = ell->GetXRadius(), ry = ell->GetYRadius();
    const Vec3 d1 = sub(p1, c), d2 = sub(p2, c);
    double a0 = std::atan2(dot(d1, ay) / (ry != 0 ? ry : 1), dot(d1, ax) / (rx != 0 ? rx : 1)) * 180.0 / kPi;
    double a1 = std::atan2(dot(d2, ay) / (ry != 0 ? ry : 1), dot(d2, ax) / (rx != 0 ? rx : 1)) * 180.0 / kPi;
    if (norm(sub(p1, p2)) < 1e-9) { a0 = 0.0; a1 = 360.0; }
    else { while (a1 <= a0) a1 += 360.0; }
    ell->AdjustSTEPInterval(SmExtent1d(a0, a1));
    m_typeOf[(const void*)ell] = "ELLIPSE:" + std::to_string((unsigned long long)id);
    return ell;
  }
  if (dynamic_cast<SmBSplineCurve*>(base)) {
    const double t0 = paramSearch(base, p1);
    const double t1 = paramSearch(base, p2);
    if (t1 > t0) base->AdjustSTEPInterval(SmExtent1d(t0, t1));
    m_typeOf[(const void*)base] = "BSPLINE:" + std::to_string((unsigned long long)id);
    return base;
  }
  m_typeOf[(const void*)base] = "OTHER:" + ctype + ":" + std::to_string((unsigned long long)id);
  return base;
}

bool StepImporter::buildLoop(U64 loopRef, bool loopFlip, std::vector<SmCurve*>& outCurves) {
  bool ok = false;
  const Entity& e = ent(loopRef, ok);
  if (!ok) { m_why = "orbit/edge loop #" + std::to_string((unsigned long long)loopRef) + " missing"; return false; }
  std::vector<U64> oeRefs;
  collectRefs(e.attrs, oeRefs);
  if (oeRefs.empty()) { m_why = "loop " + e.type + " has no ORIENTED_EDGE"; return false; }
  if (loopFlip) std::reverse(oeRefs.begin(), oeRefs.end());

  for (size_t i = 0; i < oeRefs.size(); ++i) {
    bool ook = false;
    const Entity& oe = ent(oeRefs[i], ook);
    if (!ook) { m_why = "ORIENTED_EDGE #" + std::to_string((unsigned long long)oeRefs[i]) + " missing"; return false; }
    std::vector<std::string> oa;
    splitArgs(oe.attrs, oa);
    if (oa.size() < 2) { m_why = "ORIENTED_EDGE #" + std::to_string((unsigned long long)oeRefs[i]) + " has <2 attrs"; return false; }
    const std::string tail = attrValue(oa[oa.size() - 1]);
    const bool oeReversed = isFalseFlag(tail);
    const bool forward = (oeReversed == loopFlip);
    // The edge curve reference is the first #ref in the ORIENTED_EDGE args.
    U64 ecRef = 0;
    for (size_t k = 1; k < oa.size(); ++k) {
      const U64 r = refOf(oa[k]);
      if (r != 0) { ecRef = r; break; }
    }
    if (ecRef == 0) { m_why = "ORIENTED_EDGE #" + std::to_string((unsigned long long)oeRefs[i]) + " has no edge curve ref"; return false; }
    setPhaseId("orientedEdge", oeRefs[i]);
    SmCurve* c = buildEdgeCurve(ecRef, forward);
    if (!c) {
      m_why = "edge curve #" + std::to_string((unsigned long long)ecRef) + " failed (" +
              (m_why.empty() ? std::string("unsupported") : m_why) + ")";
      return false;
    }
    outCurves.push_back(c);
  }
  return true;
}

SmBrep* StepImporter::buildFace(U64 faceRef, bool flipShell) {
  setPhaseId("face", faceRef);
  bool ok = false;
  const Entity& e = ent(faceRef, ok);
  if (!ok) { m_why = "face entity missing"; return nullptr; }
  std::vector<std::string> a;
  splitArgs(e.attrs, a);
  if (a.size() < 4) { m_why = e.type + " has <4 attrs"; return nullptr; }

  const bool faceReversed = isFalseFlag(a[a.size() - 1]);
  const U64 surfRef = refOf(a[a.size() - 2]);
  if (surfRef == 0) { m_why = "face carries no surface reference"; return nullptr; }

  m_why.clear();
  setPhaseId("surface", surfRef);
  SmSurface* surf = buildSurface(surfRef);
  if (!surf) {
    if (m_why.empty()) m_why = "unsupported surface";
    m_why = "surface #" + std::to_string((unsigned long long)surfRef) + ": " + m_why;
    return nullptr;
  }

  std::vector<U64> bounds;
  collectRefs(a[1], bounds);
  if (bounds.empty()) { delete surf; m_why = "face has no bounds"; return nullptr; }
  std::vector<U64> ordered;
  for (size_t i = 0; i < bounds.size(); ++i) {
    bool bok = false;
    const Entity& be = ent(bounds[i], bok);
    if (bok && be.type == "FACE_OUTER_BOUND") ordered.insert(ordered.begin(), bounds[i]);
    else ordered.push_back(bounds[i]);
  }

  std::vector<SmCurve*> allCurves;
  SmTArray<ULONG> loopCounts;
  for (size_t i = 0; i < ordered.size(); ++i) {
    bool bok = false;
    const Entity& be = ent(ordered[i], bok);
    if (!bok) { cleanupCurves(allCurves); delete surf; m_why = "bound entity missing"; return nullptr; }
    std::vector<std::string> ba;
    splitArgs(be.attrs, ba);
    if (ba.size() < 2) { cleanupCurves(allCurves); delete surf; m_why = be.type + " has <2 attrs"; return nullptr; }
    const bool boundReversed = isFalseFlag(ba[ba.size() - 1]);
    const bool loopFlip = (boundReversed != faceReversed) != flipShell;
    const U64 loopRef = refOf(ba[1]);
    std::vector<SmCurve*> loopCurves;
    setPhaseId("loop", loopRef);
    if (!buildLoop(loopRef, loopFlip, loopCurves)) {
      cleanupCurves(allCurves);
      cleanupCurves(loopCurves);
      delete surf;
      return nullptr;
    }
    loopCounts.Add((ULONG)loopCurves.size());
    for (size_t k = 0; k < loopCurves.size(); ++k) allCurves.push_back(loopCurves[k]);
  }

  SmBrep* out = nullptr;
  SmTArray<SmCurve*> arr;
  for (size_t i = 0; i < allCurves.size(); ++i) arr.Add(allCurves[i]);

  // buildLoop() already oriented every curve along its loop, so the orientation
  // handed to the kernel is uniformly SAME; and a STEP loop that bounds a face
  // with no vertices to keep carries no vertex-loop points.
  SmTArray<SmOrientType> curveOrients;
  for (size_t i = 0; i < allCurves.size(); ++i) curveOrients.Add(SM_OT_SAME);
  SmTArray<SmPoint3d> noVertexLoopPoints;

  // Guard: every curve handed to the kernel must be one this importer created.
  // Anything else means a stale/garbage pointer from the loop rebuild, and the
  // kernel would dereference it through a vtable slot (wasm: "invalid index N
  // into funcref table"). Catch it here while the pointer is still printable;
  // deliberately do NOT free — freeing an unattributed pointer crashes worse.
  for (size_t i = 0; i < allCurves.size(); ++i) {
    if (std::string(builtAs(allCurves[i])) == "?") {
      m_why = "curve " + std::to_string((unsigned long long)i) +
              " was not produced by this importer (dangling pointer?)" +
              loopGapReport(allCurves, loopCounts);
      delete surf;
      return nullptr;
    }
  }

  if (dynamic_cast<SmPlane*>(surf) != nullptr) {
    // SmApiCreatePlanarFaces takes the curves in any order and any orientation
    // and works out the loops itself, which is what a plane's bounds need.
    setPhase("createPlanarFaces");
    const SmApiStatus st = SmApiCreatePlanarFaces(arr, out);
    delete surf;  // not consumed by the planar path
    if (st != SM_SUCCESS || out == nullptr) {
      cleanupCurves(allCurves);
      m_why = "SmApiCreatePlanarFaces status " + std::to_string((long)st);
      return nullptr;
    }
    allCurves.clear();
    return out;
  }

  setPhase("trimSurfaceWith3dCurves");
  // Publish the per-curve trace before handing the curves to the kernel: a trap
  // inside the trim aborts the call, but the string survives in instance memory
  // and the harness can still read it.
  stepError() = "pre-trim" + loopGapReport(allCurves, loopCounts);

  // Build the face directly instead of going through SmTrimmingTools::TrimSurface*.
  //
  // Those entry points do more than trim: they demand either correctly oriented
  // loops or correctly ordered ones, then run seam splitting and a repair chain.
  // A STEP face already states its loop order and per-edge orientation, and a
  // single analytic face needs none of the repair passes. SmBrep::MakeFaceWithCurves
  // takes exactly what STEP gives us — loop sizes, per-curve orientation and the
  // surface's UV domain — and builds the face in a fresh brep, which is the same
  // shape of call the rest of this importer uses (one brep per face, merged later).
  SmBrep* faceBrep = new (*m_ctx) SmBrep();
  if (faceBrep == nullptr) { m_why = "out of memory"; return nullptr; }

  SmRegion* newRegion = nullptr;
  SmShell* newShell = nullptr;
  SmFace* newFace = nullptr;
  const SmStatus st = faceBrep->MakeFaceWithCurves(
      faceBrep->GetInfiniteRegion(), loopCounts, &arr, nullptr, curveOrients,
      noVertexLoopPoints, surf, surf->GetNaturalUVDomain(), SM_OT_SAME,
      newRegion, newShell, newFace);
  if (st != SM_SUCCESS || newFace == nullptr) {
    // The curves and surface are owned by the new face on success and are
    // consumed on most failure paths, so nothing here is freed.
    m_why = "MakeFaceWithCurves status " + std::to_string((long)st);
    return nullptr;
  }
  return faceBrep;
}

SmBrep* StepImporter::build(std::string& err) {
  // Collect brep roots (MANIFOLD_SOLID_BREP / BREP_WITH_VOIDS).
  std::vector<U64> roots;
  for (EntityMap::const_iterator it = m_ents.begin(); it != m_ents.end(); ++it) {
    if (it->second.type == "MANIFOLD_SOLID_BREP" || it->second.type == "BREP_WITH_VOIDS") {
      roots.push_back(it->first);
    }
  }
  std::sort(roots.begin(), roots.end());
  if (roots.empty()) { err = "STEP: no MANIFOLD_SOLID_BREP / BREP_WITH_VOIDS"; return nullptr; }

  std::vector<SmBrep*> faceBreps;
  for (size_t r = 0; r < roots.size(); ++r) {
    bool ok = false;
    const Entity& be = ent(roots[r], ok);
    if (!ok) continue;
    std::vector<std::string> ba;
    splitArgs(be.attrs, ba);
    if (ba.size() < 2) { err = "STEP: bad brep record"; break; }

    // Shell refs: first token is the outer CLOSED_SHELL, remaining list are voids.
    std::vector<U64> shellRefs;
    collectRefs(be.attrs, shellRefs);
    for (size_t s = 0; s < shellRefs.size(); ++s) {
      bool sok = false;
      const Entity& sh = ent(shellRefs[s], sok);
      bool fromOriented = false;
      bool orientedFlip = false;
      U64 closedRef = shellRefs[s];
      if (sok && sh.type == "ORIENTED_CLOSED_SHELL") {
        std::vector<std::string> sa;
        splitArgs(sh.attrs, sa);
        if (!sa.empty()) {
          for (size_t k = 1; k < sa.size(); ++k) {
            const U64 rr = refOf(sa[k]);
            if (rr != 0) { closedRef = rr; break; }
          }
          orientedFlip = isFalseFlag(sa[sa.size() - 1]);
          fromOriented = true;
        }
      }
      bool cok = false;
      const Entity& cl = ent(closedRef, cok);
      if (!cok || cl.type != "CLOSED_SHELL") continue;

      std::vector<U64> faceRefs;
      collectRefs(cl.attrs, faceRefs);
      for (size_t fi = 0; fi < faceRefs.size(); ++fi) {
        SmBrep* fb = buildFace(faceRefs[fi], fromOriented && orientedFlip);
        if (fb == nullptr) {
          err = "STEP: face #" + std::to_string((unsigned long long)faceRefs[fi]) +
                " rebuild failed: " + (m_why.empty() ? std::string("unknown") : m_why);
          for (size_t k = 0; k < faceBreps.size(); ++k) delete faceBreps[k];
          return nullptr;
        }
        faceBreps.push_back(fb);
      }
    }
  }

  if (faceBreps.empty()) { err = "STEP: no faces rebuilt"; return nullptr; }

  SmBrep* merged = nullptr;
  if (faceBreps.size() == 1) {
    merged = faceBreps[0];
  } else {
    SmTArray<SmBrep*> arr;
    for (size_t i = 0; i < faceBreps.size(); ++i) arr.Add(faceBreps[i]);
    const SmApiStatus st = SmApiMergeBreps(arr, SM_BO_MERGE, merged);
    if (st != SM_SUCCESS || merged == nullptr) {
      for (size_t i = 0; i < faceBreps.size(); ++i) delete faceBreps[i];
      err = "STEP: merge failed";
      return nullptr;
    }
  }

  SmBoolean isSolid = FALSE;
  ULONG stitched = 0;
  double vgap = 0.0, egap = 0.0;
  if (SmApiStitchIntoSolid(merged, isSolid, stitched, vgap, egap) != SM_SUCCESS) {
    delete merged;
    err = "STEP: stitch failed";
    return nullptr;
  }
  SmApiHealBrep(merged);
  return merged;
}

// ── export writer ──────────────────────────────────────────────────────
class StepWriter {
 public:
  explicit StepWriter(SmContext* ctx) : m_ctx(ctx) {}

  std::string write(SmBrep* brep);

 private:
  U64 next() { return m_next++; }
  void emit(U64 id, const char* type, const std::string& attrs) {
    // attrs must be parenthes-balanced: emit supplies the entity's own enclosing
    // pair. Callers used to also append their own trailing ')' -- that produced
    // CARTESIAN_POINT('',(0.,0.,-1e1))) and EDGE_LOOP('',(#1,#2))), i.e. one ')'
    // too many on every entity. This reader tolerates that, so the round trip
    // passed, but a strict Part21 parser rejects the file outright. Balance here
    // instead of auditing 30-odd call sites, so new entities cannot reintroduce
    // it.
    std::string a = attrs;
    int depth = 0;
    for (size_t i = 0; i < a.size(); ++i) {
      if (a[i] == '(') ++depth;
      else if (a[i] == ')') --depth;
    }
    while (depth < 0 && !a.empty() && a[a.size() - 1] == ')') {
      a.erase(a.size() - 1);
      ++depth;
    }

    char buf[32];
    std::snprintf(buf, sizeof(buf), "#%llu = ", (unsigned long long)id);
    m_ents += buf;
    m_ents += type;
    m_ents += "(";
    m_ents += a;
    m_ents += ");\n";
  }
  // Emit a complete entity body verbatim (needed for complex entity records
  // such as ( LENGTH_UNIT() ... SI_UNIT(...) ) which have no single TYPE(...)).
  void emitRaw(U64 id, const std::string& body) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "#%llu = ", (unsigned long long)id);
    m_ents += buf;
    m_ents += body;
    m_ents += ";\n";
  }
  std::string fmt(double v) {
    if (std::fabs(v) < 1e-15) return "0.";
    char b[64];
    std::snprintf(b, sizeof(b), "%.15E", v);
    return std::string(b);
  }
  std::string key(double x, double y, double z) {
    char b[128];
    std::snprintf(b, sizeof(b), "%.9g|%.9g|%.9g", x, y, z);
    return std::string(b);
  }

  U64 point(const Vec3& p);
  U64 direction(const Vec3& d);
  U64 vector(const Vec3& d, double mag);
  U64 axis2(const Vec3& o, const Vec3& z, const Vec3& x);
  U64 vertex(const Vec3& p);
  U64 plane(const Vec3& o, const Vec3& z, const Vec3& x);
  U64 surface(SmSurface* s);
  U64 edgeCurve(SmEdge* e, bool reversed);

  std::string m_ents;
  U64 m_next = 100;
  std::unordered_map<std::string, U64> m_points;
  std::unordered_map<std::string, U64> m_dirs;
  std::unordered_map<std::string, U64> m_axes;
  std::unordered_map<std::string, U64> m_vertices;
  // Coplanar dedupe is tolerant (see plane()), so it cannot use a hash of the
  // raw components: keep the emitted planes and index them by axis bucket.
  struct PlaneEntry {
    Vec3 n;
    double d;
    U64 id;
  };
  std::vector<PlaneEntry> m_planes;
  std::vector<size_t> m_planeBuckets[6];
  std::unordered_map<unsigned long long, U64> m_edges;
  SmContext* m_ctx;
};

U64 StepWriter::point(const Vec3& p) {
  const std::string k = key(p.x, p.y, p.z);
  std::unordered_map<std::string, U64>::iterator it = m_points.find(k);
  if (it != m_points.end()) return it->second;
  const U64 id = next();
  emit(id, "CARTESIAN_POINT", "'',(" + fmt(p.x) + "," + fmt(p.y) + "," + fmt(p.z) + "))");
  m_points[k] = id;
  return id;
}

U64 StepWriter::direction(const Vec3& d) {
  const Vec3 u = unit(d);
  const std::string k = key(u.x, u.y, u.z);
  std::unordered_map<std::string, U64>::iterator it = m_dirs.find(k);
  if (it != m_dirs.end()) return it->second;
  const U64 id = next();
  emit(id, "DIRECTION", "'',(" + fmt(u.x) + "," + fmt(u.y) + "," + fmt(u.z) + "))");
  m_dirs[k] = id;
  return id;
}

U64 StepWriter::vector(const Vec3& d, double mag) {
  const U64 dir = direction(d);
  const U64 id = next();
  emit(id, "VECTOR", "'',#" + std::to_string((unsigned long long)dir) + "," + fmt(mag) + ")");
  return id;
}

U64 StepWriter::axis2(const Vec3& o, const Vec3& z, const Vec3& x) {
  const std::string k = key(o.x, o.y, o.z) + "|" + key(unit(z).x, unit(z).y, unit(z).z) + "|" +
                        key(unit(x).x, unit(x).y, unit(x).z);
  std::unordered_map<std::string, U64>::iterator it = m_axes.find(k);
  if (it != m_axes.end()) return it->second;
  const U64 p = point(o);
  const U64 zp = direction(z);
  const U64 xp = direction(x);
  const U64 id = next();
  emit(id, "AXIS2_PLACEMENT_3D",
       "'',#" + std::to_string((unsigned long long)p) + ",#" +
           std::to_string((unsigned long long)zp) + ",#" + std::to_string((unsigned long long)xp) + ")");
  m_axes[k] = id;
  return id;
}

// One VERTEX_POINT per distinct position (edges share vertices).
U64 StepWriter::vertex(const Vec3& p) {
  const std::string k = key(p.x, p.y, p.z);
  std::unordered_map<std::string, U64>::iterator it = m_vertices.find(k);
  if (it != m_vertices.end()) return it->second;
  const U64 cp = point(p);
  const U64 id = next();
  emit(id, "VERTEX_POINT", "'',#" + std::to_string((unsigned long long)cp) + ")");
  m_vertices[k] = id;
  return id;
}

// One PLANE per distinct plane, matched tolerantly.
//
// A geometric plane is a single geometric object, but its two observable
// numbers (unit normal + signed offset) arrive with noise: STL is float32, and
// trimmed-surface fitting hands back a slightly different canonical frame per
// face even when the faces are mathematically coplanar. An exact string key
// therefore splits one plane into many entities — measured on a box round-
// tripped through STL, 6 real planes came out as 10 PLANE entities.
//
// Tolerances: normals within 1e-9 of cos=1 (~4.5e-5 rad) and offsets within
// 1e-6 mm relative to their own magnitude — orders of magnitude below any
// modelling feature, yet far above the float32 / fitting noise.
U64 StepWriter::plane(const Vec3& o, const Vec3& z, const Vec3& x) {
  const Vec3 n = unit(z);
  const double d = dot(n, o);
  const double dtol = 1e-6 * (1.0 + std::fabs(d));
  const int bucket = axisBucket(n);
  const std::vector<size_t>& cand = m_planeBuckets[bucket];
  for (size_t i = 0; i < cand.size(); ++i) {
    const PlaneEntry& e = m_planes[cand[i]];
    if (std::fabs(1.0 - dot(e.n, n)) <= 1e-9 && std::fabs(e.d - d) <= dtol) return e.id;
  }
  const U64 ax = axis2(o, n, x);
  const U64 id = next();
  emit(id, "PLANE", "'',#" + std::to_string((unsigned long long)ax) + ")");
  PlaneEntry e;
  e.n = n;
  e.d = d;
  e.id = id;
  m_planes.push_back(e);
  m_planeBuckets[bucket].push_back(m_planes.size() - 1);
  return id;
}

U64 StepWriter::surface(SmSurface* s) {
  if (SmPlane* pl = dynamic_cast<SmPlane*>(s)) {
    const SmAxis2Placement& pos = pl->GetPosition();
    const SmPoint3d o = pos.GetOrigin();
    const SmVector3d z = pos.GetZAxis();
    const SmVector3d x = pos.GetXAxis();
    return plane(Vec3(o.x, o.y, o.z), Vec3(z.x, z.y, z.z), Vec3(x.x, x.y, x.z));
  }
  if (SmCylinder* cy = dynamic_cast<SmCylinder*>(s)) {
    SmAxis2Placement fr;
    double r = 0.0;
    if (cy->GetCanonical(fr, r) != SM_SUCCESS) return 0;
    const SmPoint3d o = fr.GetOrigin();
    const SmVector3d z = fr.GetZAxis();
    const SmVector3d x = fr.GetXAxis();
    const U64 ax = axis2(Vec3(o.x, o.y, o.z), Vec3(z.x, z.y, z.z), Vec3(x.x, x.y, x.z));
    const U64 id = next();
    emit(id, "CYLINDRICAL_SURFACE",
         "'',#" + std::to_string((unsigned long long)ax) + "," + fmt(r) + ")");
    return id;
  }
  if (SmCone* cn = dynamic_cast<SmCone*>(s)) {
    // smlib classifies an equal-radius cone (i.e. a cylinder) as SmCone with a
    // zero semi-angle, so emit CYLINDRICAL_SURFACE in that case.
    SmAxis2Placement fr;
    double r = 0.0, semiDeg = 0.0;
    if (cn->GetCanonical(fr, r, semiDeg) != SM_SUCCESS) return 0;
    const SmPoint3d o = fr.GetOrigin();
    const SmVector3d z = fr.GetZAxis();
    const SmVector3d x = fr.GetXAxis();
    const U64 ax = axis2(Vec3(o.x, o.y, o.z), Vec3(z.x, z.y, z.z), Vec3(x.x, x.y, x.z));
    const U64 id = next();
    if (std::fabs(semiDeg) < 1e-9) {
      emit(id, "CYLINDRICAL_SURFACE",
           "'',#" + std::to_string((unsigned long long)ax) + "," + fmt(r) + ")");
    } else {
      emit(id, "CONICAL_SURFACE",
           "'',#" + std::to_string((unsigned long long)ax) + "," + fmt(r) + "," +
               fmt(semiDeg * kPi / 180.0) + ")");
    }
    return id;
  }
  if (SmSphere* sp = dynamic_cast<SmSphere*>(s)) {
    SmAxis2Placement fr;
    double r = 0.0;
    if (sp->GetCanonical(fr, r) != SM_SUCCESS) return 0;
    const SmPoint3d o = fr.GetOrigin();
    const SmVector3d z = fr.GetZAxis();
    const SmVector3d x = fr.GetXAxis();
    const U64 ax = axis2(Vec3(o.x, o.y, o.z), Vec3(z.x, z.y, z.z), Vec3(x.x, x.y, x.z));
    const U64 id = next();
    emit(id, "SPHERICAL_SURFACE",
         "'',#" + std::to_string((unsigned long long)ax) + "," + fmt(r) + ")");
    return id;
  }
  if (SmTorus* to = dynamic_cast<SmTorus*>(s)) {
    SmAxis2Placement fr;
    double maj = 0.0, mnr = 0.0;
    if (to->GetCanonical(fr, maj, mnr) != SM_SUCCESS) return 0;
    const SmPoint3d o = fr.GetOrigin();
    const SmVector3d z = fr.GetZAxis();
    const SmVector3d x = fr.GetXAxis();
    const U64 ax = axis2(Vec3(o.x, o.y, o.z), Vec3(z.x, z.y, z.z), Vec3(x.x, x.y, x.z));
    const U64 id = next();
    emit(id, "TOROIDAL_SURFACE",
         "'',#" + std::to_string((unsigned long long)ax) + "," + fmt(maj) + "," + fmt(mnr) + ")");
    return id;
  }
  return 0;
}

U64 StepWriter::edgeCurve(SmEdge* edge, bool reversed) {
  (void)reversed;
  const unsigned long long ek = (unsigned long long)(uintptr_t)edge;
  std::unordered_map<unsigned long long, U64>::iterator eit = m_edges.find(ek);
  if (eit != m_edges.end()) return eit->second;
  SmCurve* curve = edge->GetCurve();
  if (!curve) return 0;
  SmVertex* v0 = edge->GetStartVertex();
  SmVertex* v1 = edge->GetEndVertex();
  if (!v0 || !v1) return 0;
  const SmPoint3d a = v0->GetPoint();
  const SmPoint3d b = v1->GetPoint();
  const U64 vp0 = vertex(Vec3(a.x, a.y, a.z));
  const U64 vp1 = vertex(Vec3(b.x, b.y, b.z));

  U64 curveId = 0;
  if (SmLine* ln = dynamic_cast<SmLine*>(curve)) {
    SmPoint3d s, e;
    ln->GetEnds(s, e);
    const Vec3 ps(s.x, s.y, s.z), pe(e.x, e.y, e.z);
    const Vec3 d = sub(pe, ps);
    const double mag = norm(d);
    const U64 vec = vector(d, mag);
    const U64 pnt = point(ps);
    curveId = next();
    emit(curveId, "LINE",
         "'',#" + std::to_string((unsigned long long)pnt) + ",#" +
             std::to_string((unsigned long long)vec) + ")");
  } else if (SmCircle* ci = dynamic_cast<SmCircle*>(curve)) {
    const SmAxis2Placement& pos = ci->GetPosition();
    const SmPoint3d o = pos.GetOrigin();
    const SmVector3d z = pos.GetZAxis();
    const SmVector3d x = pos.GetXAxis();
    const U64 ax = axis2(Vec3(o.x, o.y, o.z), Vec3(z.x, z.y, z.z), Vec3(x.x, x.y, x.z));
    curveId = next();
    emit(curveId, "CIRCLE",
         "'',#" + std::to_string((unsigned long long)ax) + "," + fmt(ci->GetRadius()) + ")");
  } else if (SmEllipse* el = dynamic_cast<SmEllipse*>(curve)) {
    const SmAxis2Placement& pos = el->GetPosition();
    const SmPoint3d o = pos.GetOrigin();
    const SmVector3d z = pos.GetZAxis();
    const SmVector3d x = pos.GetXAxis();
    const U64 ax = axis2(Vec3(o.x, o.y, o.z), Vec3(z.x, z.y, z.z), Vec3(x.x, x.y, x.z));
    curveId = next();
    emit(curveId, "ELLIPSE",
         "'',#" + std::to_string((unsigned long long)ax) + "," + fmt(el->GetXRadius()) + "," +
             fmt(el->GetYRadius()) + ")");
  } else {
    return 0;  // unsupported curve type -> caller falls back to a line
  }

  const U64 ec = next();
  emit(ec, "EDGE_CURVE",
       "'',#" + std::to_string((unsigned long long)vp0) + ",#" +
           std::to_string((unsigned long long)vp1) + ",#" +
           std::to_string((unsigned long long)curveId) + ",.T.)");
  m_edges[ek] = ec;
  return ec;
}

std::string StepWriter::write(SmBrep* brep) {
  if (!brep) return std::string();
  // Walk faceuses, not faces: an SmFace carries no orientation of its own, and a
  // face that points the other way must be written with same_sense = .F. plus a
  // matching bound orientation. Writing .T. unconditionally turns those faces
  // inside out for the reader, and the resulting solid has no volume.
  //
  // Take them from the solid regions only. A face can be used by more than one
  // shell — the infinite region keeps the shell the faces were first assembled
  // in — so walking every faceuse exports each face twice, once with each
  // orientation, and the reader then sees a shell with double the faces.
  SmTArray<SmFaceuse*> faceuses;
  SmRegion* infinite = brep->GetInfiniteRegion();
  SmTArray<SmRegion*> regions;
  brep->GetRegions(regions);
  for (ULONG ri = 0; ri < regions.GetSize(); ++ri) {
    SmRegion* region = regions[ri];
    if (!region || region == infinite) continue;
    SmTArray<SmShell*> shells;
    region->GetShells(shells);
    for (ULONG si = 0; si < shells.GetSize(); ++si) {
      if (!shells[si]) continue;
      SmTArray<SmFaceuse*> fus;
      shells[si]->GetFaceuses(fus);
      for (ULONG fi = 0; fi < fus.GetSize(); ++fi) {
        if (fus[fi]) faceuses.Add(fus[fi]);
      }
    }
  }
  if (faceuses.GetSize() == 0) {
    // No solid region (a bare trimmed surface): fall back to every shell.
    SmTArray<SmShell*> shells;
    brep->GetShells(shells);
    for (ULONG si = 0; si < shells.GetSize(); ++si) {
      if (!shells[si]) continue;
      SmTArray<SmFaceuse*> fus;
      shells[si]->GetFaceuses(fus);
      for (ULONG fi = 0; fi < fus.GetSize(); ++fi) {
        if (fus[fi]) faceuses.Add(fus[fi]);
      }
    }
  }
  if (faceuses.GetSize() == 0) return std::string();

  std::vector<U64> faceIds;
  for (ULONG i = 0; i < faceuses.GetSize(); ++i) {
    SmFaceuse* faceuse = faceuses[i];
    if (!faceuse) continue;
    const bool reversed = (faceuse->GetOrientation() != SM_OT_SAME);
    const std::string orient = reversed ? ".F.)" : ".T.)";
    SmFace* face = faceuse->GetFace();
    if (!face) continue;
    SmSurface* faceSurf = face->GetSurface();
    if (!faceSurf) continue;
    U64 surfId = 0;
    bool surfIsAxis2 = false;
    if (SmPlane* pl = dynamic_cast<SmPlane*>(faceSurf)) {
      const SmAxis2Placement& pos = pl->GetPosition();
      const SmPoint3d o = pos.GetOrigin();
      const SmVector3d z = pos.GetZAxis();
      const SmVector3d x = pos.GetXAxis();
      surfId = plane(Vec3(o.x, o.y, o.z), Vec3(z.x, z.y, z.z), Vec3(x.x, x.y, x.z));
    } else {
      surfId = surface(faceSurf);
      surfIsAxis2 = false;
    }
    (void)surfIsAxis2;
    if (surfId == 0) continue;

    SmTArray<SmLoop*> loops;
    face->GetLoops(loops);
    if (loops.GetSize() == 0) continue;

    std::vector<U64> boundIds;
    for (ULONG li = 0; li < loops.GetSize(); ++li) {
      SmLoop* loop = loops[li];
      if (!loop) continue;
      SmTArray<SmEdgeuse*> eus;
      loop->GetEdgeuses(eus);
      std::vector<U64> oeIds;
      for (ULONG ei = 0; ei < eus.GetSize(); ++ei) {
        SmEdgeuse* eu = eus[ei];
        if (!eu) continue;
        SmEdge* edge = eu->GetEdge();
        const bool rev = (eu->GetOrientation() != SM_OT_SAME);
        U64 ec = edgeCurve(edge, rev);
        if (ec == 0) continue;
        const U64 oe = next();
        // ORIENTED_EDGE(name, edge_start, edge_end, edge_element, orientation):
        // five attributes. edge_start/edge_end are '*', which lets the reader
        // derive them from the edge curve. Writing a single '*' produced a
        // four-attribute record that this reader accepted and a strict Part21
        // parser would not.
        emit(oe, "ORIENTED_EDGE",
             "'',*,*,#" + std::to_string((unsigned long long)ec) + (rev ? ",.F." : ",.T."));
        oeIds.push_back(oe);
      }
      if (oeIds.empty()) continue;
      std::string refs;
      for (size_t k = 0; k < oeIds.size(); ++k) {
        if (k) refs += ",";
        refs += "#" + std::to_string((unsigned long long)oeIds[k]);
      }
      const U64 loopId = next();
      emit(loopId, "EDGE_LOOP", "'',(" + refs + "))");
      const U64 boundId = next();
      emit(boundId, li == 0 ? "FACE_OUTER_BOUND" : "FACE_BOUND",
           "'',#" + std::to_string((unsigned long long)loopId) + "," + orient);
      boundIds.push_back(boundId);
    }
    if (boundIds.empty()) continue;
    std::string brefs;
    for (size_t k = 0; k < boundIds.size(); ++k) {
      if (k) brefs += ",";
      brefs += "#" + std::to_string((unsigned long long)boundIds[k]);
    }
    const U64 faceId = next();
    emit(faceId, "ADVANCED_FACE",
         "'',(" + brefs + "),#" + std::to_string((unsigned long long)surfId) + "," + orient);
    faceIds.push_back(faceId);
  }

  if (faceIds.empty()) return std::string();

  std::string frefs;
  for (size_t k = 0; k < faceIds.size(); ++k) {
    if (k) frefs += ",";
    frefs += "#" + std::to_string((unsigned long long)faceIds[k]);
  }
  const U64 shellId = next();
  emit(shellId, "CLOSED_SHELL", "'',(" + frefs + "))");
  const U64 solidId = next();
  emit(solidId, "MANIFOLD_SOLID_BREP",
       "'',#" + std::to_string((unsigned long long)shellId) + ")");

  // ── header + AP203 scaffolding ──
  const U64 appCtx = next();
  emit(appCtx, "APPLICATION_CONTEXT", "'automotive design'");
  const U64 appProto = next();
  emit(appProto, "APPLICATION_PROTOCOL_DEFINITION",
       "'international standard', 'config_control_design', 1994, #" +
           std::to_string((unsigned long long)appCtx) + ")");
  const U64 prodCtx = next();
  emit(prodCtx, "PRODUCT_CONTEXT", "'',#" + std::to_string((unsigned long long)appCtx) + ",'mechanical')");
  const U64 product = next();
  emit(product, "PRODUCT", "'faijs part','faijs part','',(#" +
                              std::to_string((unsigned long long)prodCtx) + "))");
  const U64 pdf = next();
  emit(pdf, "PRODUCT_DEFINITION_FORMATION", "'','',#" + std::to_string((unsigned long long)product) + ")");
  const U64 pdc = next();
  emit(pdc, "PRODUCT_DEFINITION_CONTEXT", "'part definition',#" +
                                              std::to_string((unsigned long long)appCtx) + ",'design')");
  const U64 pd = next();
  emit(pd, "PRODUCT_DEFINITION", "'design'," + std::string("'faijs part',#") +
                                     std::to_string((unsigned long long)pdf) + ",#" +
                                     std::to_string((unsigned long long)pdc) + ")");
  const U64 pds = next();
  emit(pds, "PRODUCT_DEFINITION_SHAPE", "'','',#" + std::to_string((unsigned long long)pd) + ")");

  const char* kMillimetre = "( LENGTH_UNIT() NAMED_UNIT(*) SI_UNIT(.MILLI.,.METRE.) )";
  const char* kRadian = "( NAMED_UNIT(*) PLANE_ANGLE_UNIT() SI_UNIT($,.RADIAN.) )";
  const U64 siLen = next();
  emitRaw(siLen, kMillimetre);
  const U64 angleUnit = next();
  emitRaw(angleUnit, kRadian);
  const U64 unc = next();
  emitRaw(unc, "UNCERTAINTY_MEASURE_WITH_UNIT(LENGTH_MEASURE(1.E-06),#" +
                   std::to_string((unsigned long long)siLen) +
                   ",'distance_accuracy_value','confusion accuracy')");
  const U64 geomCtx = next();
  emitRaw(geomCtx, "( GEOMETRIC_REPRESENTATION_CONTEXT(3) "
                   "GLOBAL_UNCERTAINTY_ASSIGNED_CONTEXT((#" +
                       std::to_string((unsigned long long)unc) +
                       ")) GLOBAL_UNIT_ASSIGNED_CONTEXT((#" +
                       std::to_string((unsigned long long)siLen) + ",#" +
                       std::to_string((unsigned long long)angleUnit) +
                       ")) REPRESENTATION_CONTEXT('Context3D','3D Context') )");
  const U64 absr = next();
  emit(absr, "ADVANCED_BREP_SHAPE_REPRESENTATION",
       "'',(#" + std::to_string((unsigned long long)solidId) + "),#" +
           std::to_string((unsigned long long)geomCtx) + ")");
  const U64 sdr = next();
  emit(sdr, "SHAPE_DEFINITION_REPRESENTATION",
       "#" + std::to_string((unsigned long long)pds) + ",#" +
           std::to_string((unsigned long long)absr) + ")");

  // ── assemble file ──
  std::string out;
  out += "ISO-10303-21;\n";
  out += "HEADER;\n";
  out += "FILE_DESCRIPTION(('faijs smlib STEP export'),'2;1');\n";
  out += "FILE_NAME('faijs.step','2026-01-01T00:00:00',(''),(''),'faijs','faijs','');\n";
  out += "FILE_SCHEMA(('CONFIG_CONTROL_DESIGN'));\n";
  out += "ENDSEC;\n";
  out += "DATA;\n";
  out += m_ents;
  out += "ENDSEC;\n";
  out += "END-ISO-10303-21;\n";
  return out;
}

}  // namespace

// ── exported bridges ───────────────────────────────────────────────────
SMAPI_EXPORT unsigned int SmApiImportStepEx(unsigned int pData, unsigned int nBytes, double dTol,
                                            unsigned int* pStatus) {
  if (pStatus == 0) return 0;
  *pStatus = (unsigned int)SM_ERR_INVALID_INPUT;
  if (pData == 0 || nBytes < 32) {
    stepError() = "STEP: empty or truncated payload";
    return 0;
  }
  (void)dTol;

  const std::string text(reinterpret_cast<const char*>(pData), (size_t)nBytes);
  if (text.find("ISO-10303-21") == std::string::npos) {
    stepError() = "STEP: not a Part21 file (missing ISO-10303-21)";
    return 0;
  }

  EntityMap ents;
  if (!parseEntities(text, ents)) {
    stepError() = "STEP: Part21 parse produced no entities (missing DATA; section?)";
    *pStatus = (unsigned int)SM_ERR;
    return 0;
  }

  SmContext* ctx = SmApiGetOrCreateContext();
  if (!ctx) {
    stepError() = "STEP: no SM context";
    *pStatus = (unsigned int)SM_ERR_OUT_OF_MEMORY;
    return 0;
  }

  StepImporter imp(ents, ctx);
  std::string err;
  SmBrep* brep = imp.build(err);
  if (!brep) {
    stepError() = err.empty() ? std::string("STEP: build failed") : err;
    *pStatus = (unsigned int)SM_ERR;
    return 0;
  }

  stepError().clear();
  *pStatus = (unsigned int)SM_SUCCESS;
  return (unsigned int)(uintptr_t)brep;
}

SMAPI_EXPORT const char* SmApiStepLastError() {
  return stepError().c_str();
}

SMAPI_EXPORT const char* SmApiStepDebugPhase() {
  return g_stepPhase;
}

SMAPI_EXPORT unsigned int SmApiExportStepEx(unsigned int pBrep, int iSchema, unsigned int* pnBytes,
                                            unsigned int* pStatus) {
  if (pnBytes == 0 || pStatus == 0) return 0;
  *pnBytes = 0;
  *pStatus = (unsigned int)SM_ERR_INVALID_INPUT;
  if (pBrep == 0) return 0;
  (void)iSchema;

  SmContext* ctx = SmApiGetOrCreateContext();
  if (!ctx) { *pStatus = (unsigned int)SM_ERR_OUT_OF_MEMORY; return 0; }

  StepWriter w(ctx);
  const std::string text = w.write(reinterpret_cast<SmBrep*>(pBrep));
  if (text.empty()) return 0;

  uint8_t* buf = (uint8_t*)::malloc(text.size());
  if (!buf) { *pStatus = (unsigned int)SM_ERR_OUT_OF_MEMORY; return 0; }
  ::memcpy(buf, text.data(), text.size());
  *pnBytes = (unsigned int)text.size();
  *pStatus = (unsigned int)SM_SUCCESS;
  return (unsigned int)(uintptr_t)buf;
}

}  // extern "C"
