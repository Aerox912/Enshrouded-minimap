# Build an installable ShroudForge ZIP without reading an installed game profile.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$ShroudForge,
    [string]$ShroudForgeBuild,
    [string]$OutputDirectory = (Join-Path $PSScriptRoot 'build')
)

$ErrorActionPreference = 'Stop'
$source = Join-Path $PSScriptRoot 'shroudforge'
$manifest = Get-Content -Raw -LiteralPath (Join-Path $source 'package/mod.json') | ConvertFrom-Json
$output = (New-Item -ItemType Directory -Force -Path $OutputDirectory).FullName
$name = "Enshrouded-Minimap-$($manifest.version)-ShroudForge.zip"
$archive = Join-Path $output $name
if (Test-Path -LiteralPath $archive) {
    throw "File already exists. Choose another -OutputDirectory to keep it: $archive"
}

$options = @("-DSF=$((Resolve-Path -LiteralPath $ShroudForge).Path)")
if ($ShroudForgeBuild) {
    $options += '-DBUILD_TESTING=ON', "-DSF_BUILD=$((Resolve-Path -LiteralPath $ShroudForgeBuild).Path)"
}

# Isolate each build so stale DLLs and local settings cannot enter the archive.
$stage = (New-Item -ItemType Directory -Path (Join-Path $output ([guid]::NewGuid().ToString()))).FullName
try {
    cmake -S $source -B $stage -G 'Visual Studio 17 2022' -A x64 @options
    if ($LASTEXITCODE) { throw 'CMake configuration failed' }
    cmake --build $stage --config Release --parallel
    if ($LASTEXITCODE) { throw 'Release build failed' }

    if ($ShroudForgeBuild) {
        ctest --test-dir $stage -C Release --output-on-failure --no-tests=error
        if ($LASTEXITCODE) { throw 'Offline tests failed' }
    }

    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = Join-Path $stage $name
    [IO.Compression.ZipFile]::CreateFromDirectory(
        (Join-Path $stage 'mods'), $zip, [IO.Compression.CompressionLevel]::Optimal, $true)
    [IO.File]::Move($zip, $archive)
    Get-FileHash -LiteralPath $archive -Algorithm SHA256
} finally {
    Remove-Item -LiteralPath $stage -Recurse -Force
}
