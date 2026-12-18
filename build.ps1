# usage: .\build.ps1 [-Game 1] [-Regen]   Builds build\denpa<N>.exe (contains game code: never share).
param([int]$Game = 1, [switch]$Regen, [switch]$Fast)
Set-Location $PSScriptRoot
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath
$vc = "$vs\VC\Auxiliary\Build\vcvars64.bat"
$obj = if ($Fast) { "build\obj$Game-fast" } else { "build\obj$Game" }
$gen = "build\gen$Game"
New-Item -ItemType Directory -Force $obj | Out-Null
$opt = if ($Fast) { "/Od /Ob0" } else { "/O1" }
$cl = "cl /nologo /c $opt /std:c++17 /EHsc /Iruntime /Fo$obj\"
if ($Regen -or -not (Test-Path "$gen\dispatch.cpp")) {
    python -I translator\lift.py $Game $gen
    if ($LASTEXITCODE) { exit 1 }
}
$stale = @()
Get-ChildItem "$gen\chunk_*.cpp" | ForEach-Object {
    $objFile = Join-Path $obj ($_.BaseName + ".obj")
    if (-not (Test-Path $objFile) -or $_.LastWriteTimeUtc -gt (Get-Item $objFile).LastWriteTimeUtc) {
        $stale += $_.FullName
    }
}
for ($i = 0; $i -lt $stale.Count; $i += 64) {
    $last = [Math]::Min($i + 63, $stale.Count - 1)
    $batch = ($stale[$i..$last] -replace '/', '\') -join ' '
    cmd /c "`"$vc`" >nul 2>&1 && $cl /MP $batch"
    if ($LASTEXITCODE) { exit 1 }
}
$exe = if ($Fast) { "build\denpa$Game-fast.exe" } else { "build\denpa$Game.exe" }
# The hand-written runtime is small and hot: optimise for speed and keep symbols (for DENPA_SAMPLE profiling).
$rtopt = if ($Fast) { "/Od /Ob0" } else { "/O2" }
# Developer-only warp menu: compiled only when runtime\warp.cpp exists (it is not in the repository or the releases).
$warpsrc = ""; $warpdef = ""
if (Test-Path runtime\warp.cpp) { $warpsrc = "runtime\warp.cpp"; $warpdef = "/DDENPA_DEV_WARP" }
# Gradual decompilation (kept out of the repository): decomp\game<N>\*.cpp replace translated functions with hand-written C++.
$decompsrc = ""
if (Test-Path "decomp\oracle\game$Game") { $decompsrc = (@(Get-ChildItem "decomp\oracle\game$Game\*.cpp") + @(Get-ChildItem "decomp\src\game$Game\*.cpp" -ErrorAction SilentlyContinue) | ForEach-Object { $_.FullName }) -join " " }
$clrt = "cl /nologo /c /DDENPA_ORACLE /Idecomp\src $warpdef $rtopt /Zi /std:c++17 /EHsc /Iruntime /Fo$obj\ /Fd$obj\rt.pdb"
cmd /c "`"$vc`" >nul 2>&1 && $cl $gen\dispatch.cpp && $clrt runtime\main.cpp runtime\pica_gl.cpp runtime\options.cpp runtime\cheats.cpp runtime\denpa_import.cpp runtime\override.cpp $warpsrc $decompsrc && link /nologo /DEBUG /out:$exe $obj\*.obj user32.lib gdi32.lib winmm.lib opengl32.lib dbghelp.lib comctl32.lib shell32.lib"
exit $LASTEXITCODE
