// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#ifndef __SmApiStlIo_H__
#define __SmApiStlIo_H__

#ifndef __SmApiTypes_H__
#include <SmApiTypes.h>
#endif

class SmBrep;

// These are wasm-facing bridges: they must keep C linkage so the exported
// names stay unmangled and callable from the TS loader by exact symbol name.
#ifdef __cplusplus
extern "C" {
#endif

// ───────────────────────────────────────────────────────────────────────────
// STL (stereolithography) import / export.
//
// Design note (why this lives in SM_API and not in a host layer):
// the STL container format itself is engine-neutral data work, but building
// a *real* B-rep solid out of triangles requires kernel geometry services
// (curve construction, planar-face construction, stitching + healing). Those
// are only reachable from inside the kernel, so the import path is a kernel
// bridge. The export path re-uses `SmApiTessellate`, which already yields the
// exact triangle soup the kernel would render.
//
// Import algorithm mirrors brepkit `crates/io/src/stl/import.rs``:
//   1. weld vertices by quantized position (tolerance)
//   2. per triangle: build its 3 segment curves
//   3. build planar faces from the curve set
//   4. stitch into a solid, then heal
//
// All bridges follow the established SmApiTessellateEx convention:
//   - one malloc'ed buffer per call, caller frees with the exported `free`
//   - return value 0 => failure, with the SmApiStatus written to *pStatus
// ───────────────────────────────────────────────────────────────────────────

/// Supported STL output encodings.
enum SmStlFormat
{
    SM_STL_BINARY = 0,
    SM_STL_ASCII  = 1
};

/// Serialize one brep to STL into a single malloc'ed buffer.
///
/// The buffer is raw STL bytes (binary: 84 + 50*T; ascii: UTF-8 text, not
/// NUL-terminated). Returns the buffer pointer, or 0 on failure with
/// *pStatus holding the SmApiStatus.
SMAPI_EXPORT unsigned int SmApiExportStlEx
(
    unsigned int   pBrep,          ///< [in ]: SmBrep* handle
    int            iFormat,        ///< [in ]: 0 = binary, 1 = ascii
    unsigned int * pnBytes,        ///< [out]: byte length of the buffer
    unsigned int * pStatus         ///< [out]: SmApiStatus
);

/// Parse STL bytes and build a real B-rep solid.
///
/// Vertices coincident within dTol are welded into shared vertices, then each
/// triangle becomes a planar face, and the face set is stitched into a solid.
/// Returns the new SmBrep* handle, or 0 on failure (*pStatus = SmApiStatus).
SMAPI_EXPORT unsigned int SmApiImportStlEx
(
    unsigned int   pData,          ///< [in ]: pointer to STL bytes in wasm memory
    unsigned int   nBytes,         ///< [in ]: byte length of the STL payload
    double         dTol,           ///< [in ]: vertex welding tolerance (mm); <=0 => 1e-6
    unsigned int * pStatus         ///< [out]: SmApiStatus
);

#ifdef __cplusplus
} // extern "C"
#endif

#endif
