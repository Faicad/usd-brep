// Brotli-compress the JS-EH standalone wasm into the WeChat demo package.
const zlib = require("zlib");
const fs = require("fs");
const src = "C:/git/new/usd-brep/wasm-probe/out/smlib_standalone.wasm";
const dst = "C:/git/new/usd-brep/wechat-demo/packages/cad/smlib_standalone.wasm.br";
const b = fs.readFileSync(src);
const br = zlib.brotliCompressSync(b, {
  params: {
    [zlib.constants.BROTLI_PARAM_QUALITY]: 11,
    [zlib.constants.BROTLI_PARAM_LGWIN]: 22,
  },
});
fs.writeFileSync(dst, br);
console.log("raw:", b.length, "br:", br.length);
