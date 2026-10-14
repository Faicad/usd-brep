// Extract invoke_* import names from the standalone wasm and patch the
// WeChat loader's INVOKE_NAMES placeholder.
const fs = require("fs");
const wasmPath = "C:/git/new/usd-brep/wasm-probe/out/smlib_standalone.wasm";
const loaderPath = "C:/git/new/usd-brep/wechat-demo/cad/smlib-loader.js";
const b = fs.readFileSync(wasmPath);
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
const envStubs = [];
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
      else if (mod === "env" && name !== "emscripten_notify_memory_growth" && name !== "__syscall_dup3")
        envStubs.push(name);
    }
  }
  p = end;
}
const loader = fs.readFileSync(loaderPath, "utf8");
if (!loader.includes("__ENV_STUB_NAMES__")) {
  console.error("placeholder not found in loader");
  process.exit(1);
}
const patched = loader
  .replace(
    "const INVOKE_NAMES = \"__INVOKE_NAMES__\";",
    "const INVOKE_NAMES = " + JSON.stringify(invokes) + ";"
  )
  .replace(
    "const ENV_STUB_NAMES = \"__ENV_STUB_NAMES__\";",
    "const ENV_STUB_NAMES = " + JSON.stringify(envStubs) + ";"
  );
fs.writeFileSync(loaderPath, patched);
console.log("invoke imports patched:", invokes.length, "| env stubs:", envStubs.length);
