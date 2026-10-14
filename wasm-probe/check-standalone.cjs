// Verify the standalone wasm is the JS-EH build: file mtime, import list,
// and emit the invoke_* import name list for the loader.
const fs = require("fs");
const path = process.argv[2] || "C:/git/new/usd-brep/wasm-probe/out/smlib_standalone.wasm";
const b = fs.readFileSync(path);
const st = fs.statSync(path);
console.log("mtime:", st.mtime.toISOString(), "size:", b.length);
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
let count = 0;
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
      else if (kind === 2) { p++; }
      else if (kind === 1) { p++; const fl = b[p++]; if (fl & 1) u32(); u32(); }
      else if (kind === 3) { p += 2; }
      else { p++; u32(); }
      count++;
      if (name.startsWith("invoke")) invokes.push(name);
    }
    console.log("imports:", count);
    console.log("invoke imports:", JSON.stringify(invokes, null, 0));
  }
  p = end;
}
