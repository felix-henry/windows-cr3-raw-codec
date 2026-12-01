<#
.SYNOPSIS
    Runs low-stack (256 KB), parallel worker stress, COM/stream contract, metadata, preview, transform, and full decode checks.
#>
[CmdletBinding()]
param(
    [ValidateSet("auto", "x64", "arm64")]
    [string]$Arch = "auto"
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "TestHelpers.ps1")
$ctx = Resolve-Cr3TestContext -Arch $Arch

if (-not (Test-Path $ctx.CodecDll) -or -not (Test-Path $ctx.TestExe)) {
    throw "Build outputs missing under $($ctx.BuildBin). Run scripts\build.ps1 first."
}
if (-not (Test-Path $ctx.SampleCr3)) {
    throw "Sample CR3 test file missing: $($ctx.SampleCr3)"
}

$tmpDir = Join-Path $env:TEMP "CR3DecoderTest_$([Guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Force $tmpDir | Out-Null
try {
    $outPng = Join-Path $tmpDir "direct_smoke.png"
    & $ctx.TestExe $ctx.SampleCr3 $outPng --thumb --meta --preview --transform --low-stack --dll $ctx.CodecDll
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    if (-not (Test-Path $outPng) -or -not (Test-Path (Join-Path $tmpDir "direct_smoke_thumb.png"))) {
        throw "Smoke test did not produce expected PNG outputs."
    }
} finally {
    Remove-Item -Path $tmpDir -Recurse -Force -ErrorAction SilentlyContinue
}
