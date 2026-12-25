# Check that the packaged binaries start and need nothing but Windows itself
# and the DLLs in the package.
param(
    [Parameter(Mandatory)] [string] $PackageDir,
    [string] $Dumpbin
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$PSNativeCommandUseErrorActionPreference = $false

if (-not $Dumpbin) {
    $vswhere = "${env:ProgramFiles(x86)}/Microsoft Visual Studio/Installer/vswhere.exe"
    $Dumpbin = & $vswhere -latest -products '*' `
        -find 'VC/Tools/MSVC/**/bin/Hostx64/x64/dumpbin.exe' | Select-Object -Last 1
}
if (-not $Dumpbin) { throw 'dumpbin.exe not found' }

$failed = $false
$binaries = Get-ChildItem $PackageDir -Recurse -File |
    Where-Object { $_.Extension -in '.exe', '.dll' }
$bundled = $binaries.Name

foreach ($b in $binaries) {
    $out = & $Dumpbin /nologo /dependents $b.FullName
    if ($LASTEXITCODE -ne 0) { throw "dumpbin failed for $($b.Name)" }
    $deps = @($out | ForEach-Object { if ($_ -match '^\s+(\S+\.dll)\s*$') { $Matches[1] } })
    if ($deps.Count -eq 0) { throw "No dependencies found for $($b.Name)" }
    Write-Host "$($b.Name): $($deps -join ' ')"
    $runtime = @($deps | Where-Object {
        $_ -match '^(vcruntime|msvcp|msvcr|concrt|ucrtbase|api-ms-win-crt-)' -and $_ -notin $bundled
    })
    if ($runtime.Count -gt 0) {
        Write-Host "::error::$($b.Name) needs the Visual C++ runtime: $($runtime -join ' ')"
        $failed = $true
    }
}

# Without arguments every program prints its usage or an error and exits with a
# small code (mkpfi returns -1).  A missing DLL (0xC0000135) or a crash gives an
# NTSTATUS value instead, which is a large negative number.
foreach ($exe in $binaries | Where-Object Extension -eq '.exe') {
    & $exe.FullName *> $null
    $code = $LASTEXITCODE
    Write-Host "$($exe.Name): exit code $code"
    if ($code -lt -0xFFFF) {
        Write-Host "::error::$($exe.Name) did not start (exit code $code)"
        $failed = $true
    }
}
if ($failed) { exit 1 }
# Otherwise the step would end with the exit code of the last program above.
exit 0
