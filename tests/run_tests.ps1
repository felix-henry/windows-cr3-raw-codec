<#
.SYNOPSIS
    Main test runner for CR3 WIC Codec. Dispatches modular verification suites under tests\.
.PARAMETER Arch
    Target architecture (auto, x64, arm64).
.PARAMETER IncludeInstallTests
    Runs destructive live install/upgrade/lock-swap/uninstall E2E tests against HKCU and (if Admin) HKLM.
    Use on CI runners or dedicated test VMs—avoid on machines where you want to keep an existing install untouched.
.PARAMETER Suite
    Select a single suite (Releases, Stack, Decoder, Packaging) or All.
#>
[CmdletBinding()]
param(
    [ValidateSet("auto", "x64", "arm64")]
    [string]$Arch = "auto",
    [switch]$IncludeInstallTests,
    [ValidateSet("All", "Releases", "Stack", "Decoder", "Packaging")]
    [string]$Suite = "All"
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "TestHelpers.ps1")
$ctx = Resolve-Cr3TestContext -Arch $Arch

function Test-PowerShellAst {
    foreach ($dir in @((Join-Path $ctx.RepoRoot "scripts"), $PSScriptRoot)) {
        if (-not (Test-Path $dir)) { continue }
        Get-ChildItem -Path $dir -Filter "*.ps1" | Sort-Object Name | ForEach-Object {
            $tokens = $null; $errs = $null
            [void][System.Management.Automation.Language.Parser]::ParseFile($_.FullName, [ref]$tokens, [ref]$errs)
            if ($errs -and $errs.Count -gt 0) {
                throw "Syntax error in $($_.Name): $($errs[0].Message)"
            }
            Write-Host "   OK: $($_.Name)" -ForegroundColor Green
        }
    }
}

if ($Suite -in @("All", "Releases")) {
    Write-Host "=== [1/4] PowerShell script AST & RELEASES.md checks ===" -ForegroundColor Cyan
    Test-PowerShellAst
    & (Join-Path $PSScriptRoot "test_releases.ps1")
}

if ($Suite -in @("All", "Stack")) {
    Write-Host "=== [2/4] Stack-frame & binary version audit ===" -ForegroundColor Cyan
    & (Join-Path $PSScriptRoot "test_stack_audit.ps1") -Arch $ctx.Arch
}

if ($Suite -in @("All", "Decoder")) {
    Write-Host "=== [3/4] Low-stack, concurrency, contract & full decode checks ===" -ForegroundColor Cyan
    & (Join-Path $PSScriptRoot "test_decoder.ps1") -Arch $ctx.Arch
}

if ($Suite -in @("All", "Packaging")) {
    Write-Host "=== [4/4] Package integrity & install/uninstall E2E ===" -ForegroundColor Cyan
    & (Join-Path $PSScriptRoot "test_packaging_e2e.ps1") -Arch $ctx.Arch -IncludeInstallTests:$IncludeInstallTests
}

Write-Host "`nAll requested test checks passed!" -ForegroundColor Green
