# Translates the game's PowerPC code to C++ (builds\ppc_local) from your own extracted\default.xex.
# Finds the jump tables, refreshes the functions list in torchlight_local.toml, then runs XenonRecomp.
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot\..\..").Path
$xex = "$root\extracted\default.xex"
if (!(Test-Path $xex)) { throw "extracted\default.xex not found. Unpack your own copy of the game first (see BUILDING.md)." }
New-Item -ItemType Directory "$root\work", "$root\builds\ppc_local" -Force | Out-Null
Copy-Item $xex "$root\work\default.xex" -Force

& "$root\builds\xexinfo\xexinfo.exe" "$root\work\default.xex" "$root\work\default_image.bin"
if ($LASTEXITCODE) { throw 'xexinfo failed' }
python -I "$root\src\tools\jumptables\find_jump_tables.py" "$root\work\default_image.bin" "$root\src\config\jump_tables.toml" --no-pause
if ($LASTEXITCODE) { throw 'find_jump_tables.py failed' }

$cfg = "$root\src\config\torchlight_local.toml"
$txt = Get-Content $cfg -Raw
$cut = $txt.IndexOf('functions = [')
if ($cut -ge 0) { $txt = $txt.Substring(0, $cut) }
$funcs = (Get-Content "$root\src\config\jump_tables_functions.txt" | Where-Object { $_ -notmatch '^#' }) -join "`r`n"
Set-Content $cfg ($txt + $funcs + "`r`n") -Encoding ascii -NoNewline

$log = "$root\builds\xenonrecomp_local.log"
cmd /c "`"$root\tools\XenonRecomp\build\XenonRecomp\XenonRecomp.exe`" `"$cfg`" `"$root\tools\XenonRecomp\XenonUtils\ppc_context.h`" > `"$log`" 2>&1"
"XenonRecomp exit code $LASTEXITCODE (log: builds\xenonrecomp_local.log)"
exit $LASTEXITCODE
