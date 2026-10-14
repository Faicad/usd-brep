# Build the modeling-API-only export list: SmApi* symbols from SM_API objects,
# excluding SmApiImportExport (file IO) — USD lives in SM_API_USD which is not
# part of this link at all.
$ErrorActionPreference = "Stop"
$nm = "C:\emsdk\upstream\bin\llvm-nm.exe"
$objDir = "C:\git\new\usd-brep\wasm-probe\obj"

$apiObjects = Get-ChildItem $objDir -Filter "SmApi*.o" |
    Where-Object { $_.Name -ne "SmApiImportExport.o" }

$names = New-Object System.Collections.Generic.HashSet[string]
foreach ($o in $apiObjects) {
    & $nm --defined-only $o.FullName 2>$null | ForEach-Object {
        # line: "<addr> T <mangled>" — global text symbols only
        if ($_ -match "^([0-9a-fA-F]+)\s+T\s+(\S+)$") {
            $sym = $Matches[2]
            # skip internal-linkage (_ZL* / ZL*) symbols — --export can't reference them
            if ($sym -match "SmApi" -and $sym -notmatch "^_?ZL") { [void]$names.Add($sym) }
        }
    }
}
Write-Host "modeling API symbols: $($names.Count)"

# wasm object symbols carry no leading underscore; emcc's EXPORTED_FUNCTIONS
# expects one (stripped when producing the export name).
$exports = @($names) | ForEach-Object { "_" + $_ }
# JS-exception emulation needs setThrew exported (called by the invoke stubs
# in the WeChat loader when a caught exception crosses a call boundary).
$exports += "_setThrew", "_malloc", "_free"
$json = "[" + (($exports | ForEach-Object { '"' + $_ + '"' }) -join ",") + "]"
$json | Set-Content "C:\git\new\usd-brep\wasm-probe\exports-api.json" -Encoding UTF8
Write-Host "exports-api.json written"
