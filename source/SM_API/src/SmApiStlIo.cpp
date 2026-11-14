// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// SmApiStlIo.cpp — STL (stereolithography) import / export for smlib.
//
// Why here: the container format is engine-neutral data work, but turning
// triangles into a *real* B-rep solid needs kernel services (curve
// construction, planar-face construction, stitching, healing). Those only
// exist inside the kernel, so the import path is a kernel bridge. The export
// path reuses SmApiTessellate, whose output is already the triangle soup the
// host renders.
//
// Import algorithm mirrors brepkit `crates/io/src/stl/import.rs`:
//   1. parse STL (binary or ASCII) to raw positions + indices
//   2. weld vertices by quantized position
//   3. per triangle: build its 3 segment curves
//   4. build planar faces from all curves, stitch into a solid, heal
//
// Bridge convention (same as SmApiTessellateEx): one malloc'ed buffer per
// call, caller frees with the exported `free`; 0 return => *pStatus holds the
// SmApiStatus.

#include "StdAfx.h"

#include <SmApiStlIo.h>

#include <SmBrep.h>
#include <SmContext.h>
#include <SmCurve.h>
#include <SmLine.h>
#include <SmPoly.h>
#include <SmApiBrep.h>
#include <SmApiCurves.h>
#include <SmApiGeneral.h>
#include <SmApiHeal.h>
#include <SmApiTessellationParams.h>
#include <SmApiTrimmedSurfaces.h>
#include <SmApiTypes.h>
#include <SmCoreTypes.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

extern "C" {

namespace {

struct QuantKey {
  long long kx, ky, kz;
  bool operator==(const QuantKey& r) const {
    return kx == r.kx && ky == r.ky && kz == r.kz;
  }
};

struct QuantKeyHash {
  size_t operator()(const QuantKey& r) const {
    size_t h = 1469598103934665603ULL;
    const long long v[3] = {r.kx, r.ky, r.kz};
    for (int i = 0; i < 3; ++i) {
      unsigned long long x = (unsigned long long)v[i];
      for (int b = 0; b < 8; ++b) {
        h ^= (size_t)(x & 0xFFULL);
        h *= 1099511628211ULL;
        x >>= 8;
      }
    }
    return h;
  }
};

inline void quantize(double x, double y, double z, double tol,
                     long long& rKx, long long& rKy, long long& rKz) {
  const double q = (tol > 0.0) ? tol : 1e-6;
  rKx = (long long)std::llround(x / q);
  rKy = (long long)std::llround(y / q);
  rKz = (long long)std::llround(z / q);
}

/// Tessellate into independent-triangle vertex/normal arrays.
/// Returns false (with *pStatus written) on failure.
bool tessellateToTriangles(unsigned int pBrep,
                           std::vector<float>& rVerts,
                           std::vector<float>& rNormals,
                           unsigned int* pStatus) {
  rVerts.clear();
  rNormals.clear();

  SmTessellationParams params;
  SmPolyBrep* pPoly = nullptr;
  const SmApiStatus st = SmApiTessellate(
      reinterpret_cast<SmBrep*>(pBrep), pPoly, params,
      /*bAllowPartial=*/FALSE, /*pFailures=*/nullptr, /*pReport=*/nullptr);
  if (st != SM_SUCCESS || pPoly == nullptr) {
    *pStatus = (unsigned int)st;
    return false;
  }

  SmTArray<SmPolyFace*> sFaces;
  pPoly->GetPolyFaces(sFaces);
  const ULONG numFaces = sFaces.GetSize();

  for (ULONG ii = 0; ii < numFaces; ++ii) {
    SmPolyFace* pFace = sFaces[ii];
    if (pFace == nullptr) continue;
    SmPolyLoop* pOuter = pFace->GetOuterPolyLoop();
    if (pOuter == nullptr) continue;

    SmTArray<SmPolyEdge*> sEdges;
    sEdges.ReSet();
    pOuter->GetPolyEdges(sEdges);
    const ULONG n = sEdges.GetSize();
    if (n < 3) continue;                        // 退化环

    std::vector<SmPoint3d> pts;
    pts.reserve(n);
    for (ULONG jj = 0; jj < n; ++jj) {
      SmPolyEdge* pEdge = sEdges[jj];
      SmPolyVertex* pV = (pEdge != nullptr) ? pEdge->GetStartPolyVertex() : nullptr;
      pts.push_back((pV != nullptr) ? pV->GetPoint() : SmPoint3d(0.0, 0.0, 0.0));
    }

    const SmVector3d vNormal = pFace->GetNormal(TRUE, TRUE);

    // 扇形三角化：(0, j+1, j+2)；每个三角形独占 3 个顶点
    for (ULONG jj = 0; jj + 2 < n; ++jj) {
      const SmPoint3d corner[3] = {pts[0], pts[jj + 1], pts[jj + 2]};
      for (int kk = 0; kk < 3; ++kk) {
        rVerts.push_back((float)corner[kk].x);
        rVerts.push_back((float)corner[kk].y);
        rVerts.push_back((float)corner[kk].z);
        rNormals.push_back((float)vNormal.x);
        rNormals.push_back((float)vNormal.y);
        rNormals.push_back((float)vNormal.z);
      }
    }
  }

  delete pPoly;
  *pStatus = (unsigned int)SM_SUCCESS;
  return true;
}

void putU32(std::vector<uint8_t>& rBuf, uint32_t v) {
  rBuf.push_back((uint8_t)(v & 0xFFU));
  rBuf.push_back((uint8_t)((v >> 8) & 0xFFU));
  rBuf.push_back((uint8_t)((v >> 16) & 0xFFU));
  rBuf.push_back((uint8_t)((v >> 24) & 0xFFU));
}

/// Binary STL 每个三角形的尾部“属性字节计数”是 **2 字节 uint16**（不是 4 字节
/// uint32）。写错尺寸会让每三角变成 52 字节（应为 50），进而使整段字节数与
/// `84 + 50*N` 不自洽，导入端的 `looksBinary` 判定失败而误走 ASCII 分支。
void putU16(std::vector<uint8_t>& rBuf, uint16_t v) {
  rBuf.push_back((uint8_t)(v & 0xFFU));
  rBuf.push_back((uint8_t)((v >> 8) & 0xFFU));
}

void putF32(std::vector<uint8_t>& rBuf, double v) {
  const float f = (float)v;
  uint32_t bits = 0U;
  ::memcpy(&bits, &f, sizeof(bits));
  putU32(rBuf, bits);
}

} // namespace

/// Serialize one brep to STL bytes in a single malloc'ed buffer.
///
/// Binary layout: 80-byte header (zero padded), u32 triangle count, then
/// 50 bytes per triangle (f32[3] normal, f32[9] vertices, u16 attribute = 0).
/// ASCII layout: `solid ...` / `facet normal ...` / `vertex ...` / `endsolid`,
/// UTF-8 text, not NUL-terminated.
///
/// @param pBrep  [in ]: SmBrep* handle
/// @param iFormat [in ]: 0 = binary, 1 = ASCII
/// @param pnBytes [out]: byte length of the returned buffer
/// @param pStatus [out]: SmApiStatus
/// @return pointer to the malloc'ed buffer, or 0 on failure
SMAPI_EXPORT unsigned int SmApiExportStlEx(
    unsigned int pBrep,
    int iFormat,
    unsigned int* pnBytes,
    unsigned int* pStatus) {
  if (pnBytes == 0U || pStatus == 0U) return 0U;
  *pnBytes = 0U;
  *pStatus = (unsigned int)SM_ERR_INVALID_INPUT;
  if (pBrep == 0U) return 0U;

  std::vector<float> verts;
  std::vector<float> normals;
  if (!tessellateToTriangles(pBrep, verts, normals, pStatus)) return 0U;

  const size_t numVerts = verts.size() / 3U;
  const size_t numTris = numVerts / 3U;
  if (numTris == 0U) {
    *pStatus = (unsigned int)SM_ERR_INVALID_INPUT;
    return 0U;
  }

  std::vector<uint8_t> out;
  if (iFormat == SM_STL_ASCII) {
    char line[256];
    out.reserve(256U + numTris * 200U);
    const char* head = "solid faijs\n";
    out.insert(out.end(), head, head + std::strlen(head));
    for (size_t t = 0; t < numTris; ++t) {
      const size_t b = t * 9U;
      int len = std::snprintf(line, sizeof(line),
                              "  facet normal %.7g %.7g %.7g\n",
                              (double)normals[b], (double)normals[b + 1],
                              (double)normals[b + 2]);
      if (len > 0) out.insert(out.end(), line, line + (size_t)len);
      const char* loop = "    outer loop\n";
      out.insert(out.end(), loop, loop + std::strlen(loop));
      for (int k = 0; k < 3; ++k) {
        len = std::snprintf(line, sizeof(line), "      vertex %.7g %.7g %.7g\n",
                            (double)verts[b + k * 3],
                            (double)verts[b + k * 3 + 1],
                            (double)verts[b + k * 3 + 2]);
        if (len > 0) out.insert(out.end(), line, line + (size_t)len);
      }
      const char* tail = "    endloop\n  endfacet\n";
      out.insert(out.end(), tail, tail + std::strlen(tail));
    }
    const char* tail2 = "endsolid faijs\n";
    out.insert(out.end(), tail2, tail2 + std::strlen(tail2));
  } else {
    out.reserve(84U + numTris * 50U);
    uint8_t header[80];
    ::memset(header, 0, sizeof(header));
    const char* tag = "faijs smlib STL";
    ::memcpy(header, tag, std::strlen(tag));
    out.insert(out.end(), header, header + sizeof(header));
    putU32(out, (uint32_t)numTris);
    for (size_t t = 0; t < numTris; ++t) {
      const size_t b = t * 9U;
      putF32(out, (double)normals[b]);
      putF32(out, (double)normals[b + 1]);
      putF32(out, (double)normals[b + 2]);
      for (int k = 0; k < 3; ++k) {
        putF32(out, (double)verts[b + k * 3]);
        putF32(out, (double)verts[b + k * 3 + 1]);
        putF32(out, (double)verts[b + k * 3 + 2]);
      }
      putU16(out, 0U);      // attribute byte count (2 bytes, uint16)
    }
  }

  uint8_t* buf = (uint8_t*)::malloc(out.size());
  if (buf == nullptr) {
    *pStatus = (unsigned int)SM_ERR_OUT_OF_MEMORY;
    return 0U;
  }
  if (!out.empty()) ::memcpy(buf, out.data(), out.size());
  *pnBytes = (unsigned int)out.size();
  *pStatus = (unsigned int)SM_SUCCESS;
  return (unsigned int)(uintptr_t)buf;
}

// ── STL 导入 ────────────────────────────────────────────────────────────

namespace {

/// 解析 binary STL：84 字节头 + u32 三角数 + 50×N。
/// 产出**未焊接**的顶点数组（每三角 3 个独立顶点）与 0..3N-1 顺序索引。
bool parseBinaryStl(const uint8_t* pBytes, size_t nBytes,
                    std::vector<double>& rPos,
                    std::vector<uint32_t>& rIdx) {
  rPos.clear();
  rIdx.clear();
  if (nBytes < 84U) return false;

  uint32_t numTris = 0U;
  ::memcpy(&numTris, pBytes + 80, sizeof(numTris));
  if (numTris == 0U) return false;
  if ((size_t)84U + (size_t)numTris * 50U > nBytes) return false;

  rPos.reserve((size_t)numTris * 9U);
  rIdx.reserve((size_t)numTris * 3U);

  for (uint32_t t = 0; t < numTris; ++t) {
    const uint8_t* tri = pBytes + 84U + (size_t)t * 50U;
    const uint8_t* vp = tri + 12U;                 // 跳过 12 字节法向
    for (int k = 0; k < 3; ++k) {
      float f[3];
      ::memcpy(f, vp + (size_t)k * 12U, sizeof(f));
      rPos.push_back((double)f[0]);
      rPos.push_back((double)f[1]);
      rPos.push_back((double)f[2]);
    }
    const uint32_t base = t * 3U;
    rIdx.push_back(base);
    rIdx.push_back(base + 1U);
    rIdx.push_back(base + 2U);
  }
  return true;
}

/// 解析 ASCII STL：逐行扫 `facet normal` / `vertex`。
bool parseAsciiStl(const std::string& rText,
                   std::vector<double>& rPos,
                   std::vector<uint32_t>& rIdx) {
  rPos.clear();
  rIdx.clear();

  size_t pos = 0U;
  const size_t n = rText.size();
  double tri[9];
  int got = 0;

  auto trim = [](const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r");
    if (a == std::string::npos) return std::string();
    const size_t b = s.find_last_not_of(" \t\r");
    return s.substr(a, b - a + 1);
  };

  while (pos < n) {
    const size_t eol = rText.find('\n', pos);
    const size_t end = (eol == std::string::npos) ? n : eol;
    const std::string line = trim(rText.substr(pos, end - pos));
    pos = (eol == std::string::npos) ? n : eol + 1U;

    if (line.compare(0, 6, "vertex") == 0) {
      const char* p = line.c_str() + 6U;
      for (int i = 0; i < 3; ++i) {
        char* next = nullptr;
        const double v = std::strtod(p, &next);
        if (next == p) return false;
        tri[(size_t)got * 3U + (size_t)i] = v;
        p = next;
      }
      ++got;
      if (got == 3) {
        const uint32_t base = (uint32_t)(rPos.size() / 3U);
        for (int k = 0; k < 3; ++k) {
          rPos.push_back(tri[(size_t)k * 3U]);
        }
        rIdx.push_back(base);
        rIdx.push_back(base + 1U);
        rIdx.push_back(base + 2U);
        got = 0;
      }
    } else if (line.compare(0, 8, "endsolid") == 0) {
      break;
    }
  }

  if (got != 0) return false;                          // 三角形未闭合
  return !rIdx.empty();
}

} // namespace

/// Parse STL bytes and build a real B-rep solid.
///
/// Coincident vertices are welded within `dTol`, every surviving triangle
/// becomes a planar face, and the face set is stitched then healed.
///
/// @param pData   [in ]: pointer to STL bytes inside wasm linear memory
/// @param nBytes  [in ]: payload length
/// @param dTol    [in ]: welding tolerance in mm; <= 0 => 1e-6
/// @param pStatus [out]: SmApiStatus
/// @return new SmBrep* handle, or 0 on failure
SMAPI_EXPORT unsigned int SmApiImportStlEx(
    unsigned int pData,
    unsigned int nBytes,
    double dTol,
    unsigned int* pStatus) {
  if (pStatus == 0U) return 0U;
  *pStatus = (unsigned int)SM_ERR_INVALID_INPUT;
  if (pData == 0U || nBytes < 84U) return 0U;

  const uint8_t* pBytes = reinterpret_cast<const uint8_t*>(pData);

  // 格式自判：binary 的三角数必须自洽（84 + 50*N == nBytes），否则按 ASCII 解。
  uint32_t declared = 0U;
  ::memcpy(&declared, pBytes + 80, sizeof(declared));
  const bool looksBinary =
      declared != 0U &&
      ((size_t)84U + (size_t)declared * 50U == (size_t)nBytes);

  std::vector<double> rawPos;
  std::vector<uint32_t> rawIdx;
  if (looksBinary) {
    if (!parseBinaryStl(pBytes, nBytes, rawPos, rawIdx)) return 0U;
  } else {
    const std::string text(reinterpret_cast<const char*>(pBytes), (size_t)nBytes);
    if (text.compare(0, 5, "solid") != 0) return 0U;   // 不猜格式
    if (!parseAsciiStl(text, rawPos, rawIdx)) return 0U;
  }

  // ── 焊接：量化坐标 → 唯一顶点索引 ──
  const double tol = (dTol > 0.0) ? dTol : 1e-6;
  const size_t rawVerts = rawPos.size() / 3U;
  std::unordered_map<QuantKey, uint32_t, QuantKeyHash> weldMap;
  std::vector<double> welded;
  std::vector<uint32_t> idxOut;
  welded.reserve(rawPos.size());
  idxOut.reserve(rawIdx.size());

  for (size_t v = 0; v < rawVerts; ++v) {
    const double x = rawPos[v * 3U];
    const double y = rawPos[v * 3U + 1U];
    const double z = rawPos[v * 3U + 2U];
    long long kx = 0, ky = 0, kz = 0;
    quantize(x, y, z, tol, kx, ky, kz);
    const QuantKey key{kx, ky, kz};
    const auto it = weldMap.find(key);
    if (it != weldMap.end()) {
      idxOut.push_back(it->second);
    } else {
      const uint32_t newIdx = (uint32_t)(welded.size() / 3U);
      welded.push_back(x);
      welded.push_back(y);
      welded.push_back(z);
      weldMap.emplace(key, newIdx);
      idxOut.push_back(newIdx);
    }
  }

  if (welded.size() < 9U || idxOut.size() < 3U) {
    *pStatus = (unsigned int)SM_ERR_INVALID_INPUT;
    return 0U;
  }

  SmContext* pContext = SmApiGetOrCreateContext();
  if (pContext == nullptr) {
    *pStatus = (unsigned int)SM_ERR_OUT_OF_MEMORY;
    return 0U;
  }

  // 逐三角造一个闭合环(3 条相接线段) → 一张平面面 → 一个独立 brep。
  // 关键：CreatePlaneWith3DCurves 要求每条曲线端点“恰好与另一条曲线端点重合”，
  // 即曲线图必须是若干互不相交的闭合环。把整张网格的所有边摊平成一个数组会
  // 让焊接后的共享顶点度数 >> 2，破坏该不变式 → SM_ERR。故每三角单独建面，
  // 最后用 SmApiMergeBreps(SM_BO_MERGE) 把所有面并入同一 brep 再整体缝合。
  const size_t triCount = idxOut.size() / 3U;
  SmTArray<SmBrep*> triBreps;
  SmApiStatus st = SM_SUCCESS;

  for (size_t t = 0; t < triCount; ++t) {
    const uint32_t ia = idxOut[t * 3U];
    const uint32_t ib = idxOut[t * 3U + 1U];
    const uint32_t ic = idxOut[t * 3U + 2U];
    // 退化三角形（焊接后任两点重合）→ 跳过整片，否则建不出合法闭合环
    if (ia == ib || ib == ic || ia == ic) continue;

    const SmPoint3d pa(welded[ia * 3U], welded[ia * 3U + 1U], welded[ia * 3U + 2U]);
    const SmPoint3d pb(welded[ib * 3U], welded[ib * 3U + 1U], welded[ib * 3U + 2U]);
    const SmPoint3d pc(welded[ic * 3U], welded[ic * 3U + 1U], welded[ic * 3U + 2U]);

    SmLine* pL0 = nullptr;
    SmLine* pL1 = nullptr;
    SmLine* pL2 = nullptr;
    st = SmApiCreateLineSegment(pa, pb, pL0);
    if (st == SM_SUCCESS) st = SmApiCreateLineSegment(pb, pc, pL1);
    if (st == SM_SUCCESS) st = SmApiCreateLineSegment(pc, pa, pL2);
    if (st != SM_SUCCESS || pL0 == nullptr || pL1 == nullptr || pL2 == nullptr) {
      delete pL0; delete pL1; delete pL2;
      for (ULONG i = 0; i < triBreps.GetSize(); ++i) delete triBreps[i];
      *pStatus = (unsigned int)st;
      return 0U;
    }

    SmTArray<SmCurve*> triCurves;
    triCurves.Add(pL0);
    triCurves.Add(pL1);
    triCurves.Add(pL2);

    SmBrep* pTriBrep = nullptr;
    const SmApiStatus stFace = SmApiCreatePlanarFaces(triCurves, pTriBrep);
    // SmApiCreatePlanarFaces 成功时“消费”曲线（归新 brep 所有）；失败时仍需手动删除
    if (stFace != SM_SUCCESS || pTriBrep == nullptr) {
      delete pL0; delete pL1; delete pL2;
      for (ULONG i = 0; i < triBreps.GetSize(); ++i) delete triBreps[i];
      *pStatus = (unsigned int)stFace;
      return 0U;
    }
    triBreps.Add(pTriBrep);
  }

  if (triBreps.GetSize() == 0U) {
    *pStatus = (unsigned int)SM_ERR_INVALID_INPUT;
    return 0U;
  }

  SmBrep* pResult = nullptr;
  if (triBreps.GetSize() == 1U) {
    pResult = triBreps[0];                 // 单三角：无需合并
  } else {
    const SmApiStatus stMerge = SmApiMergeBreps(triBreps, SM_BO_MERGE, pResult);
    // SmApiMergeBreps 成功时消费输入 brep；失败时输入保持已分配，需清理
    if (stMerge != SM_SUCCESS || pResult == nullptr) {
      for (ULONG i = 0; i < triBreps.GetSize(); ++i) delete triBreps[i];
      *pStatus = (unsigned int)stMerge;
      return 0U;
    }
  }

  // 整体缝合：跨所有面的共享边/顶点缝成水密实体
  SmBoolean isSolid = FALSE;
  ULONG stitched = 0U;
  double vgap = 0.0;
  double egap = 0.0;
  const SmApiStatus stStitch = SmApiStitchIntoSolid(pResult, isSolid, stitched, vgap, egap);
  if (stStitch != SM_SUCCESS) {
    delete pResult;
    *pStatus = (unsigned int)stStitch;
    return 0U;
  }

  // 兜底修复（heal 可能假成功——调用方须自行复核流形性）
  SmApiHealBrep(pResult);

  *pStatus = (unsigned int)SM_SUCCESS;
  return (unsigned int)(uintptr_t)pResult;
}

} // extern "C"
