// Smoke test: instantiate the STANDALONE wasm in Node with stub imports and
// call the modeling API (context -> two boxes -> boolean union).
const fs = require("fs");
const wasm = fs.readFileSync("C:/git/new/usd-brep/wasm-probe/out/smlib_standalone.wasm");

// WASI/env stubs —建模路径不碰文件系统，这些只需不崩
const wasi = {
  args_get: () => 0, environ_get: () => 0, environ_sizes_get: () => 0,
  clock_time_get: () => 0, proc_exit: () => { throw new Error("proc_exit"); },
  fd_close: () => 0, fd_seek: () => 0, fd_write: () => 0, fd_read: () => 0,
};
const imports = {
  wasi_snapshot_preview1: wasi,
  env: {
    emscripten_notify_memory_growth: () => {},
    __syscall_dup3: () => 0,
  },
};

const scratch = 64 * 1024 * 1024; // 64 MB — 数据段/栈之外的空旷区

(async () => {
  const { instance } = await WebAssembly.instantiate(wasm, imports);
  const ex = instance.exports;
  const find = (frag) => {
    const hit = Object.keys(ex).find((n) => n.includes(frag));
    if (!hit) throw new Error("export not found: " + frag);
    return ex[hit];
  };
  const mem = new DataView(ex.memory.buffer);

  // 1) context
  const getCtx = find("SmApiGetOrCreateContext");
  const ctx = getCtx();
  if (!ctx) throw new Error("SmApiGetOrCreateContext returned null");
  console.log("context: 0x" + ctx.toString(16));

  // 2) SmApiCreateBox(origin&, dx, dy, dz, SmBrep** out)
  const createBox = find("_Z14SmApiCreateBoxRK10SmVector3ddddRP6SmBrep");
  const out1 = scratch, out2 = scratch + 8;
  const origin = scratch + 64;
  mem.setBigUint64(origin, 0n); // zero out
  mem.setFloat64(origin, 0.0, true);
  mem.setFloat64(origin + 8, 0.0, true);
  mem.setFloat64(origin + 16, 0.0, true);
  mem.setUint32(out1, 0, true);
  mem.setUint32(out2, 0, true);
  let st = createBox(origin, 10, 20, 30, out1);
  const box1 = mem.getUint32(out1, true);
  console.log("createBox#1 status:", st, "brep: 0x" + box1.toString(16));
  if (st !== 1000 || !box1) throw new Error("createBox #1 failed");
  st = createBox(origin, 5, 5, 5, out2);
  const box2 = mem.getUint32(out2, true);
  console.log("createBox#2 status:", st, "brep: 0x" + box2.toString(16));
  if (st !== 1000 || !box2) throw new Error("createBox #2 failed");

  // 3) SmApiBooleanUnion(box1, box2, result&)
  const union = find("SmApiBooleanUnion");
  const out3 = scratch + 16;
  mem.setUint32(out3, 0, true);
  st = union(box1, box2, out3);
  const fused = mem.getUint32(out3, true);
  console.log("booleanUnion status:", st, "brep: 0x" + fused.toString(16));
  if (st !== 1000 || !fused) throw new Error("booleanUnion failed");

  console.log("SMOKE TEST PASS");
})().catch((e) => { console.error("SMOKE TEST FAIL:", e.message); process.exit(1); });
