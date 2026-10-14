// Print the import section of a wasm file: module.name for each import.
const fs = require("fs");
const path = process.argv[2] || "C:/git/new/usd-brep/wasm-probe/out/smlib.wasm";
const b = fs.readFileSync(path);
let p = 8; // skip magic + version
function u32() {
  let r = 0, s = 0;
  for (;;) {
    const x = b[p++];
    r |= (x & 127) << s;
    if (!(x & 128)) return r >>> 0;
    s += 7;
  }
}
const kinds = ["func", "table", "memory", "global", "tag"];
while (p < b.length) {
  const id = b[p++];
  const size = u32();
  const end = p + size;
  if (id === 2) {
    const n = u32();
    console.log("imports:", n);
    const counts = {};
    for (let i = 0; i < n; i++) {
      const ml = u32();
      const mod = b.toString("utf8", p, p + ml); p += ml;
      const nl = u32();
      const name = b.toString("utf8", p, p + nl); p += nl;
      const kind = b[p++];
      let k = kinds[kind] || ("kind" + kind);
      if (kind === 0) { u32(); }              // type index
      else if (kind === 2) { p++; const fl = b[p++]; if (fl & 1) p++; if (fl & 4) u32(); }
      else if (kind === 1) { p++; const fl = b[p++]; if (fl & 1) p++; if (fl & 4) u32(); }
      else if (kind === 3) { p++; }
      else { p += 4; }
      counts[k] = (counts[k] || 0) + 1;
      console.log(" ", k.padEnd(6), mod + "." + name);
    }
    console.log("counts:", JSON.stringify(counts));
  }
  p = end;
}
