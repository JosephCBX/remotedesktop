param(
    [Parameter(Mandatory)][string]$Payload,
    [string]$BuildDir = 'build',
    [string]$OutputDir = 'out',
    [string]$Compiler
)

$ErrorActionPreference = 'Stop'
$payloadPath = (Resolve-Path -LiteralPath $Payload).ProviderPath
$versionPath = Join-Path $BuildDir 'lantern-windows-version.txt'
$version = (Get-Content -LiteralPath $versionPath -Raw).Trim()
if ($version -notmatch '^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$') {
    throw 'Build Lantern with CMake to generate a valid Windows release version.'
}
foreach ($file in @('lantern.exe', 'lantern-ui.exe', 'manifest.json', 'lib/gstreamer-1.0')) {
    if (!(Test-Path -LiteralPath (Join-Path $payloadPath $file))) {
        throw 'Build the runtime bundle with tools/package_windows.py before compiling the installer.'
    }
}
if (!$Compiler) {
    $found = Get-Command ISCC.exe -ErrorAction SilentlyContinue
    if ($found) {
        $Compiler = $found.Source
    } else {
        $Compiler = Join-Path ${env:ProgramFiles(x86)} 'Inno Setup 6/ISCC.exe'
    }
}
if (!(Test-Path -LiteralPath $Compiler -PathType Leaf)) {
    throw 'Install Inno Setup and pass the path to ISCC.exe using -Compiler.'
}
$outputPath = (New-Item -ItemType Directory -Path $OutputDir -Force).FullName
$script = Join-Path $PSScriptRoot 'lantern_windows.iss'
& $Compiler "/DLanternVersion=$version" "/DLanternPayload=$payloadPath" "/O$outputPath" $script
if ($LASTEXITCODE -ne 0) {
    throw 'Inno Setup could not build the Lantern installer.'
}
Copy-Item -LiteralPath $versionPath -Destination (Join-Path $outputPath 'lantern-windows-version.txt')
