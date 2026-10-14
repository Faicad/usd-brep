# Compile the four tiny feature-probe wasm modules and brotli them into the
# WeChat demo package.
#   tiny_plain  : no SIMD, no EH            -> tests basic WXWebAssembly + .br
#   tiny_simd   : SIMD only                 -> tests SIMD support
#   tiny_eh     : wasm EH only              -> tests exception-handling support
#   tiny_full   : SIMD + EH (kernel flags)  -> tests what the SMLib build needs
$ErrorActionPreference = "Stop"
$env:EMSDK_QUIET = "1"
. C:\emsdk\emsdk_env.ps1

$root = "C:\git\new\usd-brep"
$src = "$root\wasm-probe\tiny\tiny.cpp"
$outDir = "$root\wechat-demo\packages\cad"
New-Item -ItemType Directory -Force $outDir | Out-Null

$variants = @(
    @{ name = "tiny_plain"; flags = @() },
    @{ name = "tiny_simd";  flags = @("-msimd128", "-DFEAT_SIMD") },
    @{ name = "tiny_eh";    flags = @("-fwasm-exceptions", "-DFEAT_EH") },
    @{ name = "tiny_full";  flags = @("-msimd128", "-DFEAT_SIMD", "-fwasm-exceptions", "-DFEAT_EH") }
)

foreach ($v in $variants) {
    $wasm = "$root\wasm-probe\tiny\$($v.name).wasm"
    & emcc.bat $src -o $wasm `
        -std=c++17 -O2 -sSTANDALONE_WASM=1 --no-entry `
        @($v.flags)
    if ($LASTEXITCODE -ne 0) { throw "compile failed: $($v.name)" }
    Write-Host ("{0,-12} {1,8:N0} bytes" -f $v.name, (Get-Item $wasm).Length)
}
