<#
.SYNOPSIS
    Shared helper functions for modular CR3 WIC Codec test scripts.
#>

function Resolve-Cr3TestContext {
    param(
        [string]$Arch = "auto"
    )
    $repoRoot = Split-Path -Parent $PSScriptRoot
    $resolvedArch = $Arch
    if ([string]::IsNullOrWhiteSpace($resolvedArch) -or $resolvedArch -eq "auto") {
        $resolvedArch = "x64"
        try {
            if ([System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString().ToLowerInvariant() -eq "arm64") {
                $resolvedArch = "arm64"
            }
        } catch {
            if ($env:PROCESSOR_ARCHITECTURE -ieq "ARM64") { $resolvedArch = "arm64" }
        }
    }

    $cmakePath = Join-Path $repoRoot "CMakeLists.txt"
    $appVersion = "0.0.0"
    if (Test-Path $cmakePath) {
        $cmakeTxt = Get-Content -Path $cmakePath -Raw
        if ($cmakeTxt -match "project\s*\(\s*CR3WICCodec\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)") {
            $appVersion = $Matches[1]
        }
    }

    return [pscustomobject]@{
        RepoRoot   = $repoRoot
        BuildBin   = Join-Path $repoRoot "build\bin"
        DistDir    = Join-Path $repoRoot "dist"
        CmakePath  = $cmakePath
        SampleCr3  = Join-Path $repoRoot "docs\images\canon-eos-r6-mark-iii-sample.CR3"
        TestExe    = Join-Path $repoRoot "build\bin\test_decoder.exe"
        CodecDll   = Join-Path $repoRoot "build\bin\CR3WICCodec.dll"
        Arch       = $resolvedArch
        AppVersion = $appVersion
    }
}

function Invoke-WithHkcuCr3Tuning {
    param(
        [hashtable]$Values,
        [scriptblock]$ScriptBlock
    )
    $hkcuKey = "HKCU:\SOFTWARE\CR3WICCodec"
    $hadKey = Test-Path $hkcuKey
    $prevProps = @{}
    if ($hadKey) {
        $item = Get-ItemProperty -Path $hkcuKey -ErrorAction SilentlyContinue
        if ($item) {
            foreach ($p in $item.PSObject.Properties) {
                if ($p.Name -notin @("PSPath", "PSParentPath", "PSChildName", "PSDrive", "PSProvider")) {
                    $prevProps[$p.Name] = $p.Value
                }
            }
        }
    }

    try {
        if ($null -eq $Values -or $Values.Count -eq 0) {
            Remove-Item -Path $hkcuKey -Recurse -Force -ErrorAction SilentlyContinue
        } else {
            New-Item -Path $hkcuKey -Force | Out-Null
            foreach ($k in $Values.Keys) {
                New-ItemProperty -Path $hkcuKey -Name $k -PropertyType DWord -Value ([int]$Values[$k]) -Force | Out-Null
            }
        }
        & $ScriptBlock
    } finally {
        Remove-Item -Path $hkcuKey -Recurse -Force -ErrorAction SilentlyContinue
        if ($hadKey) {
            New-Item -Path $hkcuKey -Force | Out-Null
            foreach ($k in $prevProps.Keys) {
                New-ItemProperty -Path $hkcuKey -Name $k -PropertyType DWord -Value ([int]$prevProps[$k]) -Force | Out-Null
            }
        }
    }
}

function Assert-RegisteredWicWorks {
    param(
        [string]$ScopeLabel,
        [string]$HivePrefix,
        [string]$ExpectedDir,
        [string]$TestExe,
        [string]$SampleCr3,
        [string]$TempOutDir,
        [bool]$Verify16Bit = $false
    )
    $clsidGuid = "{D7E4A3B1-5C8F-4A9E-9B2D-6F1A8E3C4D50}"
    $inproc = "$HivePrefix\SOFTWARE\Classes\CLSID\$clsidGuid\InprocServer32"
    $uninst = "$HivePrefix\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\CR3WICCodec"
    foreach ($rk in @($inproc, $uninst)) {
        if (-not (Test-Path $rk)) {
            throw "[$ScopeLabel] Missing expected registry key: $rk"
        }
    }

    $regDll = (Get-ItemProperty -Path $inproc -ErrorAction Stop)."(default)"
    $expectedDll = Join-Path $ExpectedDir "CR3WICCodec.dll"
    if ([System.IO.Path]::GetFullPath($regDll) -ine [System.IO.Path]::GetFullPath($expectedDll)) {
        throw "[$ScopeLabel] InprocServer32 mismatch: expected $expectedDll, got $regDll"
    }

    $wicOut = Join-Path $TempOutDir "wic_$($ScopeLabel).png"
    $args = @($SampleCr3, $wicOut, "--thumb", "--meta", "--low-stack")
    if ($Verify16Bit) { $args += "--verify-16bit" }
    $output = & $TestExe @args 2>&1
    $ec = $LASTEXITCODE
    $output | ForEach-Object { Write-Host "   [$ScopeLabel] $_" }
    if ($ec -ne 0) { throw "Live WIC test ($ScopeLabel) failed with exit code $ec" }
    if (-not ($output -join "`n").Contains("CR3WICCodec MATCH")) {
        throw "Live WIC test ($ScopeLabel) did not resolve to CR3WICCodec!"
    }
}
