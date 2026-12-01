<#
.SYNOPSIS
    Verifies release package checksums, portable ZIP contents/slash layout, and live Setup/Upgrade/Uninstall E2E behavior.
#>
[CmdletBinding()]
param(
    [ValidateSet("auto", "x64", "arm64")]
    [string]$Arch = "auto",
    [switch]$IncludeInstallTests
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "TestHelpers.ps1")
$ctx = Resolve-Cr3TestContext -Arch $Arch

if (Test-Path $ctx.DistDir) {
    $zipPath = Join-Path $ctx.DistDir "CR3WICCodec-$($ctx.Arch)-portable.zip"
    $sumsPath = Join-Path $ctx.DistDir "SHA256SUMS.txt"
    if (Test-Path $sumsPath) {
        Get-Content -Path $sumsPath | ForEach-Object {
            if ($_ -match "^([0-9a-fA-F]{64})\s+\*?(.+)$") {
                $expected = $Matches[1].ToLowerInvariant()
                $targetFile = Join-Path $ctx.DistDir $Matches[2].Trim()
                if (-not (Test-Path $targetFile)) { throw "Missing asset from SHA256SUMS.txt: $targetFile" }
                $actual = (Get-FileHash -Path $targetFile -Algorithm SHA256).Hash.ToLowerInvariant()
                if ($actual -ne $expected) { throw "SHA256 mismatch for $($Matches[2]): expected $expected, got $actual" }
            }
        }
        Write-Host "   SHA256SUMS.txt verified." -ForegroundColor Green
    }
    if (Test-Path $zipPath) {
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        $zip = [System.IO.Compression.ZipFile]::OpenRead($zipPath)
        try {
            $entryNames = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::Ordinal)
            foreach ($e in $zip.Entries) {
                if ($e.FullName.Contains("\")) {
                    throw "Portable ZIP entry contains backslash instead of forward slash: $($e.FullName)"
                }
                if ($e.Length -le 0) {
                    throw "Portable ZIP entry is empty: $($e.FullName)"
                }
                $s = $e.Open()
                $s.Dispose()
                [void]$entryNames.Add($e.FullName)
            }
            foreach ($req in @("CR3WICCodec.dll", "libraw.dll", "Install.exe", "Uninstall.exe", "test_decoder.exe", "LICENSE", "THIRD_PARTY_NOTICES.md", "scripts/install.ps1", "scripts/uninstall.ps1", "scripts/update.ps1")) {
                if (-not $entryNames.Contains($req)) {
                    throw "Portable ZIP missing required entry: $req"
                }
            }
        } finally {
            $zip.Dispose()
        }
        Write-Host "   Portable ZIP entries & slash layout verified ($zipPath)." -ForegroundColor Green
    }
}

if (-not $IncludeInstallTests) {
    Write-Host "=== Live Install/Uninstall E2E skipped (pass -IncludeInstallTests on CI/VM) ===" -ForegroundColor Gray
    return
}

$setupExe = Join-Path $ctx.DistDir "CR3WICCodec-Setup-$($ctx.Arch)-v$($ctx.AppVersion).exe"
if (-not (Test-Path $setupExe)) {
    throw "Setup installer not found at $setupExe. Run scripts\build.ps1 -Package first."
}

$tmpE2eDir = Join-Path $env:TEMP "CR3E2E_$([Guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Force $tmpE2eDir | Out-Null

$userDir = Join-Path $env:LOCALAPPDATA "Programs\CR3WICCodec"
$userUninstall = Join-Path $userDir "Uninstall.exe"
$hkcuClsid = "HKCU:\SOFTWARE\Classes\CLSID\{D7E4A3B1-5C8F-4A9E-9B2D-6F1A8E3C4D50}"

try {
    # Per-User Setup install + Live WIC verification
    $p = Start-Process -FilePath $setupExe -ArgumentList "/CURRENTUSER /quiet" -Wait -PassThru
    if ($p.ExitCode -ne 0) { throw "Setup.exe /CURRENTUSER /quiet failed with $($p.ExitCode)" }
    Assert-RegisteredWicWorks "PerUser" "HKCU:" $userDir $ctx.TestExe $ctx.SampleCr3 $tmpE2eDir $false

    # Per-User HKCU Registry Tuning (OutputBps=16 + FastEmbeddedThumb=1) verification
    Invoke-WithHkcuCr3Tuning -Values @{ OutputBps = 16; FastEmbeddedThumb = 1 } -ScriptBlock {
        Assert-RegisteredWicWorks "PerUser-Tuning" "HKCU:" $userDir $ctx.TestExe $ctx.SampleCr3 $tmpE2eDir $true
    }

    # Legacy leftover cleanup + Lock-safe in-place upgrade while CR3WICCodec.dll is loaded
    foreach ($stale in @("unins000.exe", "unins000.dat", "obsolete_file.txt", "scripts\obsolete_script.ps1")) {
        New-Item -ItemType File -Path (Join-Path $userDir $stale) -Force | Out-Null
    }
    $dllToLock = Join-Path $userDir "CR3WICCodec.dll"
    $lockScript = "Add-Type -MemberDefinition '[DllImport(`"kernel32.dll`", CharSet=CharSet.Unicode)] public static extern IntPtr LoadLibraryW(string p);' -Name K32 -Namespace LockTest; [void][LockTest.K32]::LoadLibraryW('$($dllToLock.Replace("'", "''"))'); Start-Sleep -Seconds 8"
    $lockEnc = [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes($lockScript))
    $lockHolder = Start-Process -FilePath "powershell.exe" -ArgumentList "-NoProfile -EncodedCommand $lockEnc" -PassThru -WindowStyle Hidden
    Start-Sleep -Milliseconds 1000
    try {
        $pUp = Start-Process -FilePath $setupExe -ArgumentList "/CURRENTUSER /quiet" -Wait -PassThru
        if ($pUp.ExitCode -ne 0) { throw "Locked-DLL in-place Setup upgrade failed with $($pUp.ExitCode)" }
        foreach ($stale in @("unins000.exe", "unins000.dat", "obsolete_file.txt", "scripts\obsolete_script.ps1")) {
            if (Test-Path (Join-Path $userDir $stale)) { throw "Setup upgrade left obsolete file behind: $stale" }
        }
        New-Item -ItemType File -Path (Join-Path $userDir "obsolete_update.txt") -Force | Out-Null
        & (Join-Path $ctx.RepoRoot "scripts\update.ps1") -SourceDir $ctx.BuildBin -Force
        if ($LASTEXITCODE -ne 0) { throw "update.ps1 in-place per-user update failed" }
        if (Test-Path (Join-Path $userDir "obsolete_update.txt")) { throw "update.ps1 left obsolete file behind" }
    } finally {
        if ($lockHolder -and -not $lockHolder.HasExited) {
            $lockHolder.WaitForExit(10000) | Out-Null
        }
    }

    # Uninstall.exe /quiet verification
    if (-not (Test-Path $userUninstall)) { throw "Missing $userUninstall" }
    $pUn = Start-Process -FilePath $userUninstall -ArgumentList "/quiet --currentuser" -Wait -PassThru
    if ($pUn.ExitCode -ne 0) { throw "Per-user Uninstall.exe /quiet failed with $($pUn.ExitCode)" }
    if ((Test-Path $hkcuClsid) -or (Test-Path (Join-Path $userDir "CR3WICCodec.dll")) -or (Test-Path (Join-Path $userDir "libraw.dll"))) {
        throw "Per-user uninstall left codec artifacts behind (hkcu=$(Test-Path $hkcuClsid), dll=$(Test-Path (Join-Path $userDir 'CR3WICCodec.dll')))"
    }
    Write-Host "   Per-User Setup + WIC + Tuning + Lock-Safe Swap + Uninstall: OK" -ForegroundColor Green

    # Machine-Wide Setup install + shadowing HKCU cleanup (if elevated)
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    if ($principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        New-Item -Path "$hkcuClsid\InprocServer32" -Force | Out-Null
        Set-ItemProperty -Path "$hkcuClsid\InprocServer32" -Name "(default)" -Value "C:\NonExistent\OldCodec.dll"

        $pSys = Start-Process -FilePath $setupExe -ArgumentList "/ALLUSERS /quiet" -Wait -PassThru
        if ($pSys.ExitCode -ne 0) { throw "Setup.exe /ALLUSERS /quiet failed with $($pSys.ExitCode)" }
        if (Test-Path $hkcuClsid) {
            throw "System-wide Setup did not clean up shadowing HKCU CLSID registration!"
        }
        $sysDir = Join-Path $env:ProgramFiles "CR3WICCodec"
        Assert-RegisteredWicWorks "MachineWide" "HKLM:" $sysDir $ctx.TestExe $ctx.SampleCr3 $tmpE2eDir $false

        $sysUn = Join-Path $sysDir "Uninstall.exe"
        $pSysUn = Start-Process -FilePath $sysUn -ArgumentList "/quiet" -Wait -PassThru
        if ($pSysUn.ExitCode -ne 0) { throw "Machine-wide Uninstall.exe /quiet failed with $($pSysUn.ExitCode)" }
        $hklmClsid = "HKLM:\SOFTWARE\Classes\CLSID\{D7E4A3B1-5C8F-4A9E-9B2D-6F1A8E3C4D50}"
        if ((Test-Path $hklmClsid) -or (Test-Path (Join-Path $sysDir "CR3WICCodec.dll")) -or (Test-Path (Join-Path $sysDir "libraw.dll"))) {
            throw "Machine-wide uninstall left codec artifacts behind!"
        }
        Write-Host "   Machine-Wide Setup + HKCU-Override-Cleanup + Live WIC + Uninstall: OK" -ForegroundColor Green
    } else {
        Write-Host "   Machine-Wide E2E test skipped (not running elevated)." -ForegroundColor Gray
    }
} finally {
    Remove-Item -Path $tmpE2eDir -Recurse -Force -ErrorAction SilentlyContinue
}
