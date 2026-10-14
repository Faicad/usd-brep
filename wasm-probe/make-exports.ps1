# Collect all defined function symbols from probe objects and rebuild the
# link response file with an explicit EXPORTED_FUNCTIONS list (DCE-proof).
$ErrorActionPreference = "Stop"
$nm = "C:\emsdk\upstream\bin\llvm-nm.exe"
$objDir = "C:\git\new\usd-brep\wasm-probe\obj"

$names = New-Object System.Collections.Generic.HashSet[string]
Get-ChildItem $objDir -Filter "*.o" | ForEach-Object {
    & $nm --defined-only $_.FullName 2>$null | ForEach-Object {
        # nm line: "<addr> <type> <name>" — keep text/data symbols of functions
        if ($_ -match "^[0-9a-fA-F]+\s+[TW]\s+(\S+)$") {
            [void]$names.Add($Matches[1])
        }
    }
}
Write-Host "defined function symbols: $($names.Count)"

# wasm object symbols have no leading underscore; emcc's EXPORTED_FUNCTIONS
# expects one (stripped when producing the export name). ZL* / _ZL* are
# internal-linkage symbols that --export cannot reference; they are excluded.
$exports = @($names) | Where-Object { $_ -notmatch "^_?ZL" } | ForEach-Object {
    if ($_.StartsWith("_")) { $_ } else { "_" + $_ }
}
$json = "[" + (($exports | ForEach-Object { '"' + $_ + '"' }) -join ",") + "]"
$json | Set-Content "C:\git\new\usd-brep\wasm-probe\exports.json" -Encoding UTF8
Write-Host "exports.json written"
