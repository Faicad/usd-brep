// Print export kinds summary of a wasm file, and whether malloc/memory exist.
const fs = require("fs");
const path = process.argv[2] || "C:/git/new/usd-brep/wasm-probe/out/smlib_standalone.wasm";
const b = fs.readFileSync(path);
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
while (p < b.length) {
  const id = b[p++];
  const size = u32();
  const end = p + size;
  if (id === 7) {
    const n = u32();
    const counts = {};
    let hasMalloc = false, hasMemory = false;
    const funcs = [];
    for (let i = 0; i < n; i++) {
      const nl = u32();
      const name = b.toString("utf8", p, p + nl); p += nl;
      const kind = b[p++];
      const k = ["func", "table", "memory", "global", "tag"][kind];
      if (kind === 0) { u32(); }                 // func: type index
      else if (kind === 1) { p++; const fl = b[p++]; u32(); if (fl & 1) u32(); } // table
      else if (kind === 2) { const fl = b[p++]; u32(); if (fl & 1) u32(); }      // memory
      else if (kind === 3) { p++; p++; }         // global: valtype + mutability
      else { p++; u32(); }                       // tag: attribute + type index
      counts[k] = (counts[k] || 0) + 1;
      if (k === "memory") hasMemory = true;
      if (k === "func") {
        funcs.push(name);
        if (name === "malloc" || name === "_malloc") hasMalloc = true;
      }
    }
    console.log("exports:", n, JSON.stringify(counts), "memory:", hasMemory, "malloc:", hasMalloc);
    console.log("first 10 func exports:", funcs.slice(0, 10).join(", "));
  }
  p = end;
}
