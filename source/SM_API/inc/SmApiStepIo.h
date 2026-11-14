// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#ifndef __SmApiStepIo_H__
#define __SmApiStepIo_H__

#ifndef __SmApiTypes_H__
#include <SmApiTypes.h>
#endif

class SmBrep;

// wasm-facing bridges: keep C linkage so exported names stay unmangled and are
// callable from the TS loader by exact symbol name (same convention as
// SmApiStlIo.h / SmApiTessellateEx).
#ifdef __cplusplus
extern "C" {
#endif

/// STEP output schema selector. Only AP203 (CONFIG_CONTROL_DESIGN) is emitted.
enum SmStepSchema
{
    SM_STEP_AP203 = 0
};

/// Serialize one brep to a STEP AP203 (ISO-10303-21) text buffer.
///
/// The buffer holds UTF-8 Part21 text (not NUL-terminated). Returns the
/// malloc'ed buffer pointer (caller frees with the exported `free`), or 0 on
/// failure with *pStatus holding the SmApiStatus.
SMAPI_EXPORT unsigned int SmApiExportStepEx
(
    unsigned int   pBrep,          ///< [in ]: SmBrep* handle
    int            iSchema,        ///< [in ]: 0 = AP203
    unsigned int * pnBytes,        ///< [out]: byte length of the buffer
    unsigned int * pStatus         ///< [out]: SmApiStatus
);

/// Parse a STEP AP203 text payload and build a real B-rep.
///
/// Implements the Part21 entity parser plus topology rebuild inside the
/// kernel (ported from brepkit `crates/io/src/step/reader.rs`): analytic
/// surfaces (plane/cylinder/cone/sphere/torus), NURBS surfaces and curves,
/// edge trimming, oriented loops/bounds, shells and solids.
///
/// @param pData   [in ]: pointer to STEP bytes in wasm linear memory
/// @param nBytes  [in ]: payload length
/// @param dTol    [in ]: stitching/trimming tolerance (mm); <= 0 => 1e-4
/// @param pStatus [out]: SmApiStatus
/// @return new SmBrep* handle, or 0 on failure
SMAPI_EXPORT unsigned int SmApiImportStepEx
(
    unsigned int   pData,
    unsigned int   nBytes,
    double         dTol,
    unsigned int * pStatus
);

/// Description of the last SmApiImportStepEx failure (diagnostics).
///
/// Returns a NUL-terminated UTF-8 string owned by the kernel and valid until
/// the next import call ('' when the last import succeeded). A bare status code
/// cannot distinguish "not a Part21 file" from "face #57 uses an unsupported
/// surface", which is exactly what a host needs to report.
SMAPI_EXPORT const char * SmApiStepLastError(void);

#ifdef __cplusplus
} // extern "C"
#endif

#endif
