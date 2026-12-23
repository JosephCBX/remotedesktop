param([string]$GStreamerRoot, [string]$BuildDir='build', [switch]$CoreOnly)
$ErrorActionPreference='Stop'
$repoRoot=Split-Path -Parent $PSScriptRoot
Push-Location $repoRoot
try {
  $llvmBin=Join-Path $repoRoot '.tools/llvm-mingw-20260616-ucrt-x86_64/bin'
  $cmake=Get-Command cmake -ErrorAction SilentlyContinue
  if (!$cmake) { $cmake=Join-Path $repoRoot '.tools/python/cmake/data/bin/cmake.exe' } else { $cmake=$cmake.Source }
  if (!$GStreamerRoot) {
    foreach ($candidate in @((Join-Path $repoRoot '.tools/gstreamer'),$env:GSTREAMER_1_0_ROOT_MSVC_X86_64,$env:GSTREAMER_1_0_ROOT_MINGW_X86_64)) {
      if ($candidate -and (Test-Path (Join-Path $candidate 'bin/pkg-config.exe'))) { $GStreamerRoot=$candidate; break }
    }
  }
  $options=@('-S','.', '-B',$BuildDir, '-DCMAKE_BUILD_TYPE=Release')
  if (Test-Path "$llvmBin/clang++.exe") {
    $env:PATH="$llvmBin;$env:PATH"
    $ninja=Get-Command ninja -ErrorAction SilentlyContinue
    if ($ninja) { $ninjaPath=$ninja.Source } else { $ninjaPath=Join-Path $repoRoot '.tools/python/bin/ninja.exe' }
    $options+=@('-G','Ninja',"-DCMAKE_MAKE_PROGRAM=$ninjaPath","-DCMAKE_CXX_COMPILER=$llvmBin/clang++.exe")
  }
  if ($CoreOnly) { $options+='-DLANTERN_APP=OFF' }
  else {
    if (!$GStreamerRoot) { throw 'Install the GStreamer runtime + development SDK and pass -GStreamerRoot PATH. See README.md.' }
    $GStreamerRoot=(Resolve-Path $GStreamerRoot).Path
    $env:PATH="$GStreamerRoot/bin;$env:PATH"
    $env:PKG_CONFIG_PATH="$GStreamerRoot/lib/pkgconfig"
    $options+=@("-DPKG_CONFIG_EXECUTABLE=$GStreamerRoot/bin/pkg-config.exe","-DOPENSSL_ROOT_DIR=$GStreamerRoot")
  }
  & $cmake @options
  if ($LASTEXITCODE) { throw 'CMake configuration failed' }
  & $cmake --build $BuildDir --config Release
  if ($LASTEXITCODE) { throw 'Build failed' }
  $ctest=Join-Path (Split-Path $cmake) 'ctest.exe'
  & $ctest --test-dir $BuildDir -C Release --output-on-failure
  if ($LASTEXITCODE) { throw 'Tests failed (local network access is required by the TLS self-test)' }
} finally { Pop-Location }
