// Brotli-compress the modeling-API probe wasm and report sizes.
const zlib = require("zlib");
const fs = require("fs");
const src = "C:/git/new/usd-brep/wasm-probe/out/smlib_api_opt.wasm";
const b = fs.readFileSync(src);
const br = zlib.brotliCompressSync(b, {
  params: {
    [zlib.constants.BROTLI_PARAM_QUALITY]: 11,
    [zlib.constants.BROTLI_PARAM_LGWIN]: 22,
  },
});
fs.writeFileSync("C:/git/new/usd-brep/wasm-probe/out/smlib_api_opt.wasm.br", br);
console.log("raw:", b.length, "brotli:", br.length, "ratio:", ((br.length / b.length) * 100).toFixed(1) + "%");
