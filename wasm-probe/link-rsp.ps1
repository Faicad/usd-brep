# Build an emcc response file with all probe objects, then link via it.
$ErrorActionPreference = "Stop"
$env:EMSDK_QUIET = "1"
. C:\emsdk\emsdk_env.ps1
$root = "C:\git\new\usd-brep"
$outDir = "$root\wasm-probe\out"
New-Item -ItemType Directory -Force $outDir | Out-Null

$objs = Get-ChildItem "$root\wasm-probe\obj" -Filter "*.o" | Sort-Object Name | ForEach-Object { $_.FullName.Replace("\", "/") }
Write-Host "linking $($objs.Count) objects via response file..."

$rsp = "$root\wasm-probe\link.rsp"
$exportsArg = "-sEXPORTED_FUNCTIONS=@" + ($root -replace "\\", "/") + "/wasm-probe/exports-api.json"
@(
    $objs
    "-o", (($outDir + "/smlib_standalone.js") -replace '\\','/')
    "-msimd128", "-mtail-call", "-O3"
    "-sSTANDALONE_WASM=1"
    "-sDISABLE_EXCEPTION_CATCHING=0"
    "-Wl,--export-table"
    "-sINITIAL_MEMORY=134217728", "-sMAXIMUM_MEMORY=4294967296"
    "-sALLOW_MEMORY_GROWTH=1", "-sSTACK_SIZE=5242880"
    "--no-entry",
    $exportsArg
) | Set-Content $rsp

& emcc.bat "@$rsp" 2>&1 | Select-Object -Last 12
if ($LASTEXITCODE -ne 0) { throw "link failed" }
Write-Host "linked:"
Get-ChildItem $outDir | ForEach-Object { "{0,12:N0}  {1}" -f $_.Length, $_.Name }
