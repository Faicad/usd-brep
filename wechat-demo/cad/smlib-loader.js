// 微信小程序端 SMLib wasm 加载器（JS 异常模拟版）。
//
// 真机特性矩阵验证结论（iOS, WeChat 8.0.79, lib 3.17.4）：
//   plain PASS / simd PASS / wasm-EH FAIL（invalid wasm file）
// 因此本内核版本编译时未启用 -fwasm-exceptions，改用 emscripten 的
// JS 异常模拟（-sDISABLE_EXCEPTION_CATCHING=0）。该模式的代价是：
//  1) 所有可抛异常的跨界调用都经由 invoke_* 导入函数；
//  2) invoke_* 需要在 JS 侧实现 try/catch，失败时调 wasm 导出的 setThrew。
//
// 放置：smlib_standalone.wasm.br 放分包或主包目录（不要放 worker 目录，
// worker 目录只打包 .js 文件）。基础库 >= 2.14.0 支持 .wasm.br。

// SM_SUCCESS（SmMessages.h: #define SM_SUCCESS 1000L）
const SM_SUCCESS = 1000;

// invoke_* 导入名清单（由 wasm-imports.cjs 在链接后扫描生成，见下方
// 生成脚本说明；这里的列表与当前产物对应）。
const INVOKE_NAMES = ["invoke_iii","invoke_ii","invoke_iiii","invoke_vii","invoke_iiiii","invoke_viii","invoke_dd","invoke_iiiiii","invoke_iidi","invoke_di","invoke_viiiii","invoke_iiiiiii","invoke_iidiiii","invoke_viiii","invoke_iiiiiiii","invoke_vi","invoke_dii","invoke_iiiiiiiiiii","invoke_iiiiidiii","invoke_iiidi","invoke_viiiiii","invoke_iiiiiiiiiiii","invoke_iiiiiiiii","invoke_diiii","invoke_iiiiiiiiii","invoke_iiidii","invoke_iidiii","invoke_iiiiidiiiii","invoke_iiddi","invoke_iiiidi","invoke_iiiiidiiii","invoke_vidii","invoke_iiiidiii","invoke_iiidiiiiii","invoke_iid","invoke_iiiiidii","invoke_iiidiii","invoke_iiiiddiiii","invoke_iiid","invoke_iidiiiiiii","invoke_iiiiiidiii","invoke_iiiiiidiiiiii","invoke_iiidiiii","invoke_iiiidii","invoke_viidii","invoke_iiiiiiiiiiiiiii","invoke_iiiid","invoke_iiiiidiiiiiiii","invoke_iiiiiidiiii","invoke_iiiiiiiidii","invoke_i","invoke_iiiiid","invoke_v","invoke_iidiiiiii","invoke_iiiiddiiiiii","invoke_iiiiidi","invoke_iiiidiiii","invoke_vid","invoke_iiiiiidi","invoke_iiiidiiiii","invoke_iiiddii","invoke_iiddii","invoke_iidiiid","invoke_iiiiddii","invoke_iidii","invoke_diii","invoke_iiiidddii","invoke_iiiiiddii","invoke_iiiiiddi","invoke_iiiiiiiiiiiiii","invoke_viiiiiii","invoke_iiiiidddiiii","invoke_iiiiiiiiddiiiiii","invoke_iiiiiddidiiiii","invoke_iiiiiiidd","invoke_iiiidd","invoke_iiiiididiiii","invoke_iiidd","invoke_iiiiiiddii","invoke_viiiiiiiiidddiiiiiidiiiiiiiiiiii","invoke_iiididdii","invoke_iiiidiiiiiiii","invoke_iiidiiiiiii","invoke_iiiiidiiiiiii","invoke_iiiiidd","invoke_iiidddddiii","invoke_iiidddiii","invoke_iiiiiid","invoke_iiiiiiiiiddddi","invoke_iiiiiiidi","invoke_iidiidiiiid","invoke_iiidiiiii","invoke_viiid","invoke_iidddiii","invoke_iiiiiidiiddii","invoke_iiiiiiddiiii","invoke_viiiiiiiiii","invoke_vidi","invoke_iiiiiiiiidiii","invoke_iiiiiidiiiii","invoke_iiiiiiiiiidiiiii","invoke_iiiiiiiiiiiii","invoke_iiiiiiiidiiii","invoke_iiiddddii","invoke_iiiiiididdddid","invoke_viiiiiiiiiiiiiii","invoke_jiiii","invoke_viddi","invoke_viidddiii","invoke_idiiii","invoke_diidddd","invoke_viiiidiiiiiiii","invoke_viiiiiiiiiiiiiiiiii","invoke_iiiiiidiiidii","invoke_vdii","invoke_iidid","invoke_iddiiiiii","invoke_viiiiddiiiidii","invoke_iiiddi","invoke_iiddddiii","invoke_iiiddiiii","invoke_didi","invoke_iiiiddiiiiiiiiii","invoke_iiiidiiiiii","invoke_iiiddiiiii","invoke_iidddddi","invoke_iidddi","invoke_iiiddddi","invoke_iiiddiii","invoke_iiiiiiddi","invoke_iiiddiiiidii","invoke_iiiiddddddi","invoke_iidiiiiiiiiiiii","invoke_iiiidddi","invoke_iiiiiddddi","invoke_iiiiiiiiiiiiiiiiiii","invoke_didiiii","invoke_iidiiidiiii","invoke_viiiidddiidi","invoke_viidi","invoke_iiiiiiiiidiiiiii","invoke_iiiiiiidiiii","invoke_iiiiiiiiiiiiiiiii","invoke_iiddiiiiiiii","invoke_iiiiidiiiiii","invoke_iiididdiii","invoke_iidiiiii","invoke_iiiiiiiiid","invoke_iiididdiiii","invoke_iiddddi","invoke_iidd","invoke_iiididiii","invoke_iididiiiii","invoke_fiii","invoke_iiiddd","invoke_iiiiddiiiiiii","invoke_viiiiidiiii","invoke_ji","invoke_iiiiidddiiiii","invoke_iiiiiiiiiiiiiiiiii","invoke_iidiiiiiiii","invoke_iiiddddiii","invoke_iiidddddiiii","invoke_iiiddiiiiiiiiii","invoke_iiiddiiddiiiidiiiiiii","invoke_didii","invoke_vidiiiiiiii","invoke_iiiiiddddiiiiiii","invoke_iddiidddi","invoke_vidiii","invoke_iiiiidddiidd","invoke_iiiiiddiiidi","invoke_iiiiidddddiii","invoke_iiiiddiiidiii","invoke_iiiiiiiiddiii","invoke_viidiiii","invoke_iiddiiiiiii","invoke_iiddidii","invoke_iiiidddiii","invoke_iiiiiiiidi","invoke_iiiiiiiiiidii","invoke_iididiiii","invoke_iidiiiiiiiiiii","invoke_idddddddii","invoke_iididi","invoke_iiddiiiiiiiiiii","invoke_iiiiidddiidiiii","invoke_iiiiiiiiddddid","invoke_iiiiidddddiiiiii","invoke_iiiddiiiiiii","invoke_iiiiidddddd","invoke_iidiid","invoke_vidiiiiii","invoke_iiiiddidiiiiiii","invoke_iiiiiidddiiiii","invoke_iiiiiddiiiii","invoke_iiiidddddd","invoke_iiidddddd","invoke_iiiiiiiiiiiiiiiiiiiiii","invoke_idddii","invoke_iiiidddiiii","invoke_iiiiiiddiiiiiii","invoke_iidddiiii","invoke_viiiid","invoke_iiiiididdii","invoke_iiddiii","invoke_viiiiiiiii","invoke_iiidddddii","invoke_viiiiiiii","invoke_iiidiiiiiiiiiii","invoke_viiiiiiiiiii","invoke_iiidddddiiiiii","invoke_iiidddiiddiii","invoke_iiiddddddi","invoke_viiiidii","invoke_iiiidiiiiiii","invoke_iiiidddddiii","invoke_iiiiiiiiidiiii","invoke_diiiii","invoke_iiddidi","invoke_iiiiiddiii","invoke_iiiiiiidiidii","invoke_iidiiiidiidii","invoke_iiiiiiiiiiiiiiiiiiii","invoke_iiiiiiiiddddii","invoke_iidiiiddii","invoke_iiiidddddiiii","invoke_iddddiiiii","invoke_iiiidddiiidiiii","invoke_viid","invoke_viiiidi"];

// JS-EH 机器桩导入名清单（__cxa_* 等非 invoke 的 env 导入），同为链接后扫描生成
const ENV_STUB_NAMES = ["__cxa_find_matching_catch_2","__resumeException","__cxa_find_matching_catch_3","__cxa_throw","__cxa_begin_catch","__cxa_end_catch","__cxa_uncaught_exceptions","__cxa_rethrow"];

// 内存里划一块私有草稿区做参数中转（数据段/栈之外）。生产实现建议改为
// 在 wasm 侧导出 malloc/free 或用 sbrk 式分配，别依赖固定偏移。
const SCRATCH = 64 * 1024 * 1024;

function buildImports() {
  // invoke 桩需要在实例化后拿到 wasm 导出的 table 和 setThrew，
  // 用一个可变 state 间接引用（emscripten glue 同款做法）。
  const state = { table: null, setThrew: null };
  const wasi = {
    args_get: () => 0,
    environ_get: () => 0,
    environ_sizes_get: () => 0,
    clock_time_get: () => 0,
    proc_exit: () => { throw new Error("proc_exit"); },
    fd_close: () => 0,
    fd_seek: () => 0,
    fd_write: () => 0,
    fd_read: () => 0,
  };
  const env = {
    emscripten_notify_memory_growth: () => {},
    __syscall_dup3: () => 0,
  };
  // JS 异常模拟：invoke_<sig>(tableIndex, ...args) —— 调表内函数并兜住
  // 抛出的异常（emscripten 约定：异常被 JS 侧捕获后置 threw 标志）。
  for (const name of INVOKE_NAMES) {
    env[name] = function (index) {
      try {
        return state.table.get(index).apply(null, Array.prototype.slice.call(arguments, 1));
      } catch (e) {
        if (state.setThrew) state.setThrew(1, 0);
      }
    };
  }
  // 其余 JS-EH 机器桩（__cxa_* 等）：返回 0 的保守桩，语义与
  // emscripten glue 对这些探针的处理一致。
  for (const name of ENV_STUB_NAMES) {
    if (!env[name]) env[name] = function () { return 0; };
  }
  return { imports: { wasi_snapshot_preview1: wasi, env }, state };
}

function loadSmlib(wasmPath) {
  return new Promise((resolve, reject) => {
    const { imports, state } = buildImports();
    WXWebAssembly.instantiate(wasmPath, imports)
      .then((res) => {
        const ex = res.instance.exports;
        if (!ex.memory) {
          reject(new Error("wasm 未导出 memory"));
          return;
        }
        // 接通 invoke 桩依赖的导出
        state.table = ex.__indirect_function_table;
        state.setThrew = ex.setThrew || ex._setThrew;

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

// 修饰名清单（clang Itanium mangling，wasm 导出名与之一致）
const MANGLED = {
  getOrCreateContext: "_Z23SmApiGetOrCreateContextv",
  createBox: "_Z14SmApiCreateBoxRK10SmVector3ddddRP6SmBrep",
  booleanUnion: "_Z17SmApiBooleanUnionP6SmBrepS0_RS0_",
  // 需要更多 API 时，从 wasm-probe/exports-api.json 里按名取。
};

module.exports = { loadSmlib, SM_SUCCESS };
