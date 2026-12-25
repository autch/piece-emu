# Collect the Windows binaries into <OutDir>/package and zip them.
# Writes the path of the zip file to the output.
param(
    [Parameter(Mandatory)] [string] $BuildDir,
    [Parameter(Mandatory)] [string] $VcpkgInstalledDir,
    [Parameter(Mandatory)] [string] $Version,
    [Parameter(Mandatory)] [string] $OutDir,
    [string] $Config = 'Release'
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

# The version may come from a tag name and ends up in a file name.
if ($Version -notmatch '^[0-9A-Za-z][0-9A-Za-z._-]*$') {
    throw "Invalid version: '$Version'"
}
$name = 'piece-emu-system_' + ($Version -replace '^v(?=[0-9])', '')

$root = Resolve-Path (Join-Path $PSScriptRoot '../..')
$package = Join-Path $OutDir 'package'
if (Test-Path $package) { throw "$package already exists" }
New-Item -ItemType Directory -Force `
    $package, (Join-Path $package 'libretro'), (Join-Path $package 'licenses') | Out-Null

$files = [ordered]@{
    "$BuildDir/$Config/piece-emu.exe"                = 'piece-emu.exe'
    "$BuildDir/$Config/piece-emu-system.exe"         = 'piece-emu-system.exe'
    "$BuildDir/tools/$Config/mkpfi.exe"              = 'mkpfi.exe'
    "$BuildDir/tools/$Config/pfar.exe"               = 'pfar.exe'
    "$BuildDir/tools/$Config/ripper.exe"             = 'ripper.exe'
    "$BuildDir/libretro/$Config/piece_libretro.dll"  = 'libretro/piece_libretro.dll'
    "$VcpkgInstalledDir/bin/SDL3.dll"                = 'SDL3.dll'
    "$VcpkgInstalledDir/bin/libusb-1.0.dll"          = 'libusb-1.0.dll'
    "$VcpkgInstalledDir/share/sdl3/copyright"        = 'licenses/SDL3.txt'
    "$VcpkgInstalledDir/share/libusb/copyright"      = 'licenses/libusb.txt'
    "$VcpkgInstalledDir/share/cli11/copyright"       = 'licenses/CLI11.txt'
    "$root/src/libretro/piece_libretro.info"         = 'libretro/piece_libretro.info'
    "$root/src/libretro/README.md"                   = 'libretro/README.md'
    "$root/README.md"                                = 'README.md'
    "$root/LICENSE"                                  = 'LICENSE'
}
foreach ($f in $files.GetEnumerator()) {
    Copy-Item -LiteralPath $f.Key -Destination (Join-Path $package $f.Value)
}

$zip = Join-Path $OutDir "$name.zip"
Compress-Archive -Path (Join-Path $package '*') -DestinationPath $zip
$zip
