param([Parameter(ValueFromRemainingArguments=$true)][string[]]$LanternArgs)
$ErrorActionPreference='Stop'
$repoRoot=Split-Path -Parent $PSScriptRoot
$paths=@("$repoRoot/.tools/gstreamer/bin","$repoRoot/.tools/llvm-mingw-20260616-ucrt-x86_64/bin")
foreach($p in $paths) { if(Test-Path $p){$env:PATH="$p;$env:PATH"} }
$exe=Join-Path $repoRoot 'build/lantern.exe'
if(!(Test-Path $exe)){$exe=Join-Path $repoRoot 'build/Release/lantern.exe'}
& $exe @LanternArgs
exit $LASTEXITCODE
