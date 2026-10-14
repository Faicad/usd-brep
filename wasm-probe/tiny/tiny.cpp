// Tiny feature-probe modules compiled with different wasm feature sets.
// Each build must ACTUALLY contain the feature being tested, otherwise the
// runtime would accept a trivially empty module and the matrix is meaningless.
#include <emscripten/emscripten.h>
#if defined(FEAT_SIMD)
#include <wasm_simd128.h>
#endif

extern "C" __attribute__((export_name("add"))) int add(int a, int b) {
    int r = a + b;
#if defined(FEAT_SIMD)
    // real v128 ops so the binary requires SIMD
    v128_t v = wasm_i32x4_splat(r);
    v128_t w = wasm_i32x4_splat(1);
    v = wasm_i32x4_add(v, w);
    r = wasm_i32x4_extract_lane(v, 0);
#endif
#if defined(FEAT_EH)
    // real try/throw so the binary requires wasm exception handling
    try {
        if (r == 0) throw 7;   // C++ throw compiled to wasm throw
    } catch (...) {
        r = -1;
    }
#endif
    return r;
}
