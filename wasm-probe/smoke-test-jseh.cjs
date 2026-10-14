// Smoke test: instantiate the JS-exception-emulation standalone wasm in Node
// and run the modeling chain (context -> two boxes -> boolean union).
// The invoke_* imports are the JS-side half of emscripten's exception
// emulation: call through the wasm function table, catch, setThrew.
const fs = require("fs");

// Extract the invoke_* import list straight from the binary (same as loader).
const b = fs.readFileSync("C:/git/new/usd-brep/wasm-probe/out/smlib_standalone.wasm");
let p = 8;
function u32() {
  let r = 0, s = 0;
  for (;;) {
    const x = b[p++];
    r |= (x & 127) << s;
    if (!(x & 128)) return r >>> 0;
    s += 7;
  }
}
const invokes = [];
while (p < b.length) {
  const id = b[p++];
  const size = u32();
  const end = p + size;
  if (id === 2) {
    const n = u32();
    for (let i = 0; i < n; i++) {
      const ml = u32();
      const mod = b.toString("utf8", p, p + ml); p += ml;
      const nl = u32();
      const name = b.toString("utf8", p, p + nl); p += nl;
      const kind = b[p++];
      if (kind === 0) u32();
      else if (kind === 2) p++;
      else if (kind === 1) { p++; const fl = b[p++]; if (fl & 1) u32(); u32(); }
      else if (kind === 3) p += 2;
      else { p++; u32(); }
      if (name.startsWith("invoke")) invokes.push(name);
    }
  }
  p = end;
}

const state = { table: null, setThrew: null };
const imports = {
  wasi_snapshot_preview1: {
    args_get: () => 0, environ_get: () => 0, environ_sizes_get: () => 0,
    clock_time_get: () => 0, proc_exit: () => { throw new Error("proc_exit"); },
    fd_close: () => 0, fd_seek: () => 0, fd_write: () => 0, fd_read: () => 0,
  },
  env: {},
};
// scan needed later; first collect all env import names too
const envImports = [];
{
  let q = 8;
  function u32() {
    let r = 0, s = 0;
    for (;;) {
      const x = b[q++];
      r |= (x & 127) << s;
      if (!(x & 128)) return r >>> 0;
      s += 7;
    }
  }
  while (q < b.length) {
    const id = b[q++];
    const size = u32();
    const end = q + size;
    if (id === 2) {
      const n = u32();
      for (let i = 0; i < n; i++) {
        const ml = u32();
        const mod = b.toString("utf8", q, q + ml); q += ml;
        const nl = u32();
        const name = b.toString("utf8", q, q + nl); q += nl;
        const kind = b[q++];
        if (kind === 0) u32();
        else if (kind === 2) q++;
        else if (kind === 1) { q++; const fl = b[q++]; if (fl & 1) u32(); u32(); }
        else if (kind === 3) q += 2;
        else { q++; u32(); }
        if (mod === "env") envImports.push(name);
      }
    }
    q = end;
  }
}
for (const name of envImports) {
  if (name.startsWith("invoke")) {
    imports.env[name] = function (index) {
      try {
        return state.table.get(index).apply(null, Array.prototype.slice.call(arguments, 1));
      } catch (e) {
        if (state.setThrew) state.setThrew(1, 0);
      }
    };
  } else if (name === "emscripten_notify_memory_growth") {
    imports.env[name] = () => {};
  } else if (name === "__syscall_dup3") {
    imports.env[name] = () => 0;
  } else {
    // remaining JS-EH machinery stubs (__cxa_*, etc.) — modeled on emscripten
    // glue semantics: unknown probes return 0/-1 safely
    imports.env[name] = function () { return 0; };
  }
}

const scratch = 64 * 1024 * 1024;

(async () => {
  const { instance } = await WebAssembly.instantiate(b, imports);
  const ex = instance.exports;
  state.table = ex.__indirect_function_table;
  state.setThrew = ex.setThrew || ex._setThrew;
  const find = (frag) => {
    const hit = Object.keys(ex).find((n) => n.includes(frag));
    if (!hit) throw new Error("export not found: " + frag);
    return ex[hit];
  };
  const mem = new DataView(ex.memory.buffer);

  const ctx = find("SmApiGetOrCreateContext")();
  if (!ctx) throw new Error("null context");
  console.log("context: 0x" + ctx.toString(16));

  const createBox = find("_Z14SmApiCreateBoxRK10SmVector3ddddRP6SmBrep");
  const origin = scratch + 64;
  mem.setFloat64(origin, 0, true);
  mem.setFloat64(origin + 8, 0, true);
  mem.setFloat64(origin + 16, 0, true);
  const out1 = scratch, out2 = scratch + 8, out3 = scratch + 16;
  mem.setUint32(out1, 0, true);
  mem.setUint32(out2, 0, true);
  let st = createBox(origin, 10, 20, 30, out1);
  const box1 = mem.getUint32(out1, true);
  console.log("createBox#1:", st, "brep 0x" + box1.toString(16));
  if (st !== 1000 || !box1) throw new Error("createBox #1 failed");
  st = createBox(origin, 5, 5, 5, out2);
  const box2 = mem.getUint32(out2, true);
  console.log("createBox#2:", st, "brep 0x" + box2.toString(16));
  if (st !== 1000 || !box2) throw new Error("createBox #2 failed");

  const union = find("SmApiBooleanUnion");
  st = union(box1, box2, out3);
  const fused = mem.getUint32(out3, true);
  console.log("booleanUnion:", st, "brep 0x" + fused.toString(16));
  if (st !== 1000 || !fused) throw new Error("booleanUnion failed");

  console.log("SMOKE TEST PASS (JS-EH build)");
})().catch((e) => { console.error("SMOKE TEST FAIL:", e.message); process.exit(1); });
