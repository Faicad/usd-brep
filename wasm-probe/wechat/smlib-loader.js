// wechat/smlib-loader.js
// 微信小程序端 SMLib wasm 加载器（示例）。
//
// 前置条件（官方文档 developers.weixin.qq.com → WXWebAssembly）：
//  - 基础库 >= 2.14.0（支持 .wasm.br）；Worker 内使用 >= 2.15.0，
//    且 wasm 必须放在 worker 目录之外（worker 目录只打包 .js 文件）。
//  - SIMD 需要微信 >= 8.0.25；本模块编译开了 -msimd128，
//    低版本客户端 instantiate 会直接失败，务必 catch 后降级提示。
//  - wasm 异常用的是 exnref 之前的传统 wasm EH 编码（emcc -fwasm-exceptions），
//    微信运行时是否支持需真机验证——这是整个方案唯一未验证的兼容点。
//
// 放置：把 smlib_standalone.wasm（或 .br）放在分包目录（如 packages/cad/），
// WXWebAssembly.instantiate 的 path 只接受代码包内路径，不支持网络 URL。

// SM_SUCCESS（SmMessages.h: #define SM_SUCCESS 1000L）
const SM_SUCCESS = 1000;
// 建模路径不碰文件系统；这些只需返回"成功/无事发生"。
const imports = {
  wasi_snapshot_preview1: {
    args_get: () => 0,
    environ_get: () => 0,
    environ_sizes_get: () => 0,
    clock_time_get: () => 0,
    proc_exit: () => { throw new Error("proc_exit"); },
    fd_close: () => 0,
    fd_seek: () => 0,
    fd_write: () => 0,   // stdout 重定向：如需内核日志，可读 iovec 后 console.log
    fd_read: () => 0,
  },
  env: {
    emscripten_notify_memory_growth: () => {},   // ALLOW_MEMORY_GROWTH 回调，可空
    __syscall_dup3: () => 0,
  },
};

// 冒烟测试确认的修饰名（clang Itanium mangling，wasm 导出名与之一致）
const MANGLED = {
  getOrCreateContext: "_Z23SmApiGetOrCreateContextv",
  createBox: "_Z14SmApiCreateBoxRK10SmVector3ddddRP6SmBrep",
  booleanUnion: "_Z17SmApiBooleanUnionP6SmBrepS0_RS0_",
  // 需要更多 API 时，从 wasm-probe/exports-api.json 里按名取。
};

// 内存里划一块私有草稿区做参数中转（数据段/栈之外）。生产实现建议改为
// 在 wasm 侧导出 malloc/free 或用 sbrk 式分配，别依赖固定偏移。
const SCRATCH = 64 * 1024 * 1024;

function loadSmlib(wasmPath) {
  return new Promise((resolve, reject) => {
    WXWebAssembly.instantiate(wasmPath, imports)
      .then((res) => {
        const ex = res.instance.exports;
        if (!ex.memory) {
          reject(new Error("wasm 未导出 memory"));
          return;
        }
        const find = (frag) => {
          const hit = Object.keys(ex).find((n) => n.includes(frag));
          if (!hit) throw new Error("导出缺失: " + frag);
          return ex[hit];
        };
        const api = {
          memory: ex.memory,
          _find: find,
          _ctx: null,

          ensureContext() {
            if (!this._ctx) {
              this._ctx = find(MANGLED.getOrCreateContext)();
              if (!this._ctx) throw new Error("SmApiGetOrCreateContext 返回 null");
            }
            return this._ctx;
          },

          // SmApiCreateBox(origin&, dx, dy, dz, SmBrep** out) -> SmStatus
          createBox(ox, oy, oz, dx, dy, dz) {
            this.ensureContext();
            const mem = new DataView(ex.memory.buffer);
            const out = SCRATCH;
            const origin = SCRATCH + 8;
            mem.setFloat64(origin, ox, true);
            mem.setFloat64(origin + 8, oy, true);
            mem.setFloat64(origin + 16, oz, true);
            mem.setUint32(out, 0, true);
            const st = find(MANGLED.createBox)(origin, dx, dy, dz, out);
            if (st !== SM_SUCCESS) throw new Error("SmApiCreateBox status=" + st);
            const brep = mem.getUint32(out, true);
            if (!brep) throw new Error("SmApiCreateBox 返回空 brep");
            return brep;
          },

          // SmApiBooleanUnion(a, b, result&) -> SmStatus（成功后 b 被内核接管）
          booleanUnion(brepA, brepB) {
            const mem = new DataView(ex.memory.buffer);
            const out = SCRATCH;
            mem.setUint32(out, 0, true);
            const st = find(MANGLED.booleanUnion)(brepA, brepB, out);
            if (st !== SM_SUCCESS) throw new Error("SmApiBooleanUnion status=" + st);
            const brep = mem.getUint32(out, true);
            if (!brep) throw new Error("SmApiBooleanUnion 返回空 brep");
            return brep;
          },
        };
        resolve(api);
      })
      .catch(reject);
  });
}

// ---- 用法（页面或 Worker 内）----
//
// const smlib = require("../../packages/cad/smlib-loader.js");
//
// async function demo() {
//   try {
//     const api = await smlib.loadSmlib("/packages/cad/smlib_standalone.wasm.br");
//     const box1 = api.createBox(0, 0, 0, 10, 20, 30);
//     const box2 = api.createBox(5, 5, 5, 5, 5, 5);
//     const fused = api.booleanUnion(box1, box2);
//     console.log("union brep: 0x" + fused.toString(16));
//   } catch (e) {
//     // 典型失败：基础库过低 / iOS 不支持 wasm EH / SIMD 不支持（微信 < 8.0.25）
//     wx.showModal({ title: "CAD 内核不可用", content: String(e && e.message) });
//   }
// }

module.exports = { loadSmlib, SM_SUCCESS };
