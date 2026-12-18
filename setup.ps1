# usage: .\setup.ps1 [-Game 1] [-Rom <path to your dump>] [-Build]
# Extracts your own game dump into extracted\<N> (needs the .cxi/.3ds next to this script), optionally builds it.
# Nothing produced here may be shared: it contains the game.
param([int]$Game = 1, [string]$Rom = '', [switch]$Build)
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
$names = @{ 1 = 'The Denpa Men.cxi'; 2 = 'The Denpa Men 2 .cxi'; 3 = 'The Denpa Men 3 .cxi'; 4 = 'z042 - Denpa Ningen no RPG FREE!.3ds' }
$rom = if ($Rom) { $Rom } else { $names[$Game] }
if (-not $rom -or -not (Test-Path -LiteralPath $rom)) { Write-Host "Put your decrypted dump here, named exactly: $($names[$Game]) (or pass -Rom <path>)"; exit 1 }
$out = "extracted\$Game"
function Run($cmd) { Write-Host "> python $cmd"; & python -I @($cmd -split ' (?=(?:[^"]*"[^"]*")*[^"]*$)' | ForEach-Object { $_.Trim('"') }); if ($LASTEXITCODE) { throw "failed: $cmd" } }
Run "tools\ncch.py `"$rom`" $out"
Run "tools\blz.py $out\exefs_code $out\code.bin"
Run "tools\romfs.py `"$rom`" $out\romfs"
if ($Game -eq 1) {
    # game 1 only: the launcher reads its Denpa Man pictures from these
    Run "tools\unpack1.py $out\romfs $out\unpacked"
    Run "tools\scan1.py $out\romfs $out\scan"
}
if ($Build) { & "$PSScriptRoot\build.ps1" -Game $Game }
else { Write-Host "Extracted. Now run: .\build.ps1 -Game $Game" }
