// Brotli-compress the four tiny probe wasm modules into the demo package.
const zlib = require("zlib");
const fs = require("fs");
const path = require("path");
const srcDir = "C:/git/new/usd-brep/wasm-probe/tiny";
const dstDir = "C:/git/new/usd-brep/wechat-demo/packages/cad";
for (const name of ["tiny_plain", "tiny_simd", "tiny_eh", "tiny_full"]) {
  const b = fs.readFileSync(path.join(srcDir, name + ".wasm"));
  const br = zlib.brotliCompressSync(b, {
    params: {
      [zlib.constants.BROTLI_PARAM_QUALITY]: 11,
      [zlib.constants.BROTLI_PARAM_LGWIN]: 22,
    },
  });
  fs.writeFileSync(path.join(dstDir, name + ".wasm.br"), br);
  console.log(name, "raw:", b.length, "br:", br.length);
}
