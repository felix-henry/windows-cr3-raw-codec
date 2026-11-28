<#
.SYNOPSIS
    Runs automated verification for CR3 WIC Codec: PowerShell syntax check, binary stack-frame audit,
    contract/corrupt-stream/concurrency/low-stack decoder tests, package checksums, and optional
    live installer/uninstaller/updater E2E tests (for GitHub Actions CI).
.PARAMETER Arch
    Target architecture (auto, x64, arm64).
.PARAMETER IncludeInstallTests
    Runs destructive live install/upgrade/lock-swap/uninstall E2E tests against HKCU and (if Admin) HKLM.
    Use on CI runners or dedicated test VMs—avoid on machines where you want to keep an existing install untouched.
#>
[CmdletBinding()]
param(
    [ValidateSet("auto", "x64", "arm64")]
    [string]$Arch = "auto",
    [switch]$IncludeInstallTests
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
$BuildBin = Join-Path $RepoRoot "build\bin"
$DistDir = Join-Path $RepoRoot "dist"
$SampleCr3 = Join-Path $RepoRoot "docs\images\canon-eos-r6-mark-iii-sample.CR3"
$TestExe = Join-Path $BuildBin "test_decoder.exe"
$CodecDll = Join-Path $BuildBin "CR3WICCodec.dll"

if ($Arch -eq "auto") {
    $Arch = "x64"
    try {
        if ([System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString().ToLowerInvariant() -eq "arm64") {
            $Arch = "arm64"
        }
    } catch {
        if ($env:PROCESSOR_ARCHITECTURE -ieq "ARM64") { $Arch = "arm64" }
    }
}

$appVersion = "0.0.0"
$cmakeTxt = Get-Content -Path (Join-Path $RepoRoot "CMakeLists.txt") -Raw
if ($cmakeTxt -match "project\s*\(\s*CR3WICCodec\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)") {
    $appVersion = $Matches[1]
}

Write-Host "=== [1/4] PowerShell script AST & RELEASES.md checks ===" -ForegroundColor Cyan
foreach ($dir in @((Join-Path $RepoRoot "scripts"), (Join-Path $RepoRoot "tests"))) {
    Get-ChildItem -Path $dir -Filter "*.ps1" | ForEach-Object {
        $tokens = $null; $errs = $null
        [void][System.Management.Automation.Language.Parser]::ParseFile($_.FullName, [ref]$tokens, [ref]$errs)
        if ($errs -and $errs.Count -gt 0) {
            throw "Syntax error in $($_.Name): $($errs[0].Message)"
        }
        Write-Host "   OK: $($_.Name)" -ForegroundColor Green
    }
}
& (Join-Path $PSScriptRoot "test_releases.ps1")

Write-Host "=== [2/4] Stack-frame & binary version audit ===" -ForegroundColor Cyan
if (-not (Test-Path $CodecDll) -or -not (Test-Path $TestExe)) {
    throw "Build outputs missing under $BuildBin. Run scripts\build.ps1 first."
}
$dllVer = (Get-Item $CodecDll).VersionInfo.FileVersion.Split(' ')[0]
if (-not $dllVer.StartsWith("$appVersion.")) {
    throw "CR3WICCodec.dll FileVersion mismatch: expected $appVersion.*, got $dllVer"
}
Write-Host "   CR3WICCodec.dll FileVersion: $dllVer" -ForegroundColor Green

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path $vswhere) {
    $vsPath = & $vswhere -latest -products * -property installationPath | Select-Object -First 1
    $vsDev = if ($vsPath) { Join-Path $vsPath "Common7\Tools\VsDevCmd.bat" } else { $null }
    if ($vsDev -and (Test-Path $vsDev)) {
        $vcArch = if ($Arch -eq "arm64") { "arm64" } else { "amd64" }
        $vcHost = if ([Environment]::Is64BitOperatingSystem) {
            try {
                if ([System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture.ToString().ToLowerInvariant() -eq "arm64") { "arm64" } else { "amd64" }
            } catch { "amd64" }
        } else { "amd64" }
        $dis = cmd /c "`"$vsDev`" -no_logo -arch=$vcArch -host_arch=$vcHost >nul && dumpbin /disasm `"$CodecDll`""
        if ($LASTEXITCODE -eq 0 -and $dis) {
            $oversized = [System.Collections.Generic.List[string]]::new()
            foreach ($line in $dis) {
                if ($Arch -eq "x64" -and $line -match "sub\s+rsp,([0-9A-Fa-f]+)h?") {
                    $sz = [Convert]::ToInt32($Matches[1], 16)
                    if ($sz -ge 4096) { $oversized.Add("$sz bytes: $($line.Trim())") }
                } elseif ($Arch -eq "arm64" -and $line -match "sub\s+sp,sp,#(0x[0-9A-Fa-f]+|[0-9]+)") {
                    $rawImm = $Matches[1]
                    $sz = if ($rawImm.StartsWith("0x")) { [Convert]::ToInt32($rawImm.Substring(2), 16) } else { [int]$rawImm }
                    if ($sz -ge 4096) { $oversized.Add("$sz bytes: $($line.Trim())") }
                }
            }
            $chkCalls = $dis | Select-String "__chkstk"
            if ($oversized.Count -gt 0 -or $chkCalls) {
                throw "Oversized stack frame (>= 4096 bytes) detected in CR3WICCodec.dll: $($oversized -join '; ')"
            }
            Write-Host "   Stack-frame audit OK: 0 frames >= 4096 bytes." -ForegroundColor Green
        }
    }
}

Write-Host "=== [3/4] Low-stack, concurrency, contract & full decode checks ===" -ForegroundColor Cyan
$tmpTestDir = Join-Path $env:TEMP "CR3WICCodecTest_$([Guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Force $tmpTestDir | Out-Null
try {
    $outPng = Join-Path $tmpTestDir "direct_smoke.png"
    & $TestExe $SampleCr3 $outPng --thumb --meta --preview --transform --low-stack --dll $CodecDll
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    if (-not (Test-Path $outPng) -or -not (Test-Path (Join-Path $tmpTestDir "direct_smoke_thumb.png"))) {
        throw "Smoke test did not produce expected PNG outputs."
    }

    if (Test-Path $DistDir) {
        $zipPath = Join-Path $DistDir "CR3WICCodec-$Arch-portable.zip"
        $setupPath = Join-Path $DistDir "CR3WICCodec-Setup-$Arch-v$appVersion.exe"
        $sumsPath = Join-Path $DistDir "SHA256SUMS.txt"
        if (Test-Path $sumsPath) {
            Get-Content -Path $sumsPath | ForEach-Object {
                if ($_ -match "^([0-9a-fA-F]{64})\s+\*?(.+)$") {
                    $expected = $Matches[1].ToLowerInvariant()
                    $targetFile = Join-Path $DistDir $Matches[2].Trim()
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
            Write-Host "   Portable ZIP entries & slash layout verified ($($zipPath))." -ForegroundColor Green
        }
    }

    if ($IncludeInstallTests) {
        Write-Host "=== [4/4] End-to-End Setup / WIC / Lock-Safe Upgrade / Uninstall tests ===" -ForegroundColor Cyan
        $setupExe = Join-Path $DistDir "CR3WICCodec-Setup-$Arch-v$appVersion.exe"
        if (-not (Test-Path $setupExe)) {
            throw "Setup installer not found at $setupExe. Run build.ps1 -Package first."
        }

        function Assert-RegisteredWicWorks([string]$ScopeLabel, [bool]$Verify16Bit) {
            $wicOut = Join-Path $tmpTestDir "wic_$($ScopeLabel).png"
            $args = @($SampleCr3, $wicOut, "--thumb", "--meta", "--low-stack")
            if ($Verify16Bit) { $args += "--verify-16bit" }
            $output = & $TestExe @args 2>&1
            $ec = $LASTEXITCODE
            $output | ForEach-Object { Write-Host "   [$ScopeLabel] $_" }
            if ($ec -ne 0) { throw "Live WIC test ($ScopeLabel) failed with exit code $ec" }
            $joined = ($output -join "`n")
            if (-not $joined.Contains("CR3WICCodec MATCH")) {
                throw "Live WIC test ($ScopeLabel) did not resolve to CR3WICCodec!"
            }
        }

        $userDir = Join-Path $env:LOCALAPPDATA "Programs\CR3WICCodec"
        $userUninstall = Join-Path $userDir "Uninstall.exe"
        $hkcuClsid = "HKCU:\SOFTWARE\Classes\CLSID\{D7E4A3B1-5C8F-4A9E-9B2D-6F1A8E3C4D50}"
        $hkcuTuning = "HKCU:\SOFTWARE\CR3WICCodec"

        # 4A. Per-User Setup install + Live WIC verification
        $p = Start-Process -FilePath $setupExe -ArgumentList "/CURRENTUSER /quiet" -Wait -PassThru
        if ($p.ExitCode -ne 0) { throw "Setup.exe /CURRENTUSER /quiet failed with $($p.ExitCode)" }
        Assert-RegisteredWicWorks "PerUser" $false

        # 4B. Per-User HKCU Registry Tuning (OutputBps=16 + FastEmbeddedThumb=1) verification
        New-Item -Path $hkcuTuning -Force | Out-Null
        try {
            New-ItemProperty -Path $hkcuTuning -Name "OutputBps" -PropertyType DWord -Value 16 -Force | Out-Null
            New-ItemProperty -Path $hkcuTuning -Name "FastEmbeddedThumb" -PropertyType DWord -Value 1 -Force | Out-Null
            Assert-RegisteredWicWorks "PerUser-Tuning" $true
        } finally {
            Remove-Item -Path $hkcuTuning -Recurse -Force -ErrorAction SilentlyContinue
        }

        # 4C. Legacy leftover cleanup + Lock-safe in-place upgrade while CR3WICCodec.dll is loaded
        foreach ($stale in @("unins000.exe", "unins000.dat", "obsolete_file.txt", "scripts\obsolete_script.ps1")) {
            $sp = Join-Path $userDir $stale
            New-Item -ItemType File -Path $sp -Force | Out-Null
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
            & (Join-Path $RepoRoot "scripts\update.ps1") -SourceDir $BuildBin -Force
            if ($LASTEXITCODE -ne 0) { throw "update.ps1 in-place per-user update failed" }
            if (Test-Path (Join-Path $userDir "obsolete_update.txt")) { throw "update.ps1 left obsolete file behind" }
        } finally {
            if ($lockHolder -and -not $lockHolder.HasExited) {
                $lockHolder.WaitForExit(10000) | Out-Null
            }
        }

        # 4D. Uninstall.exe /quiet verification
        if (-not (Test-Path $userUninstall)) { throw "Missing $userUninstall" }
        $pUn = Start-Process -FilePath $userUninstall -ArgumentList "/quiet" -Wait -PassThru
        if ($pUn.ExitCode -ne 0) { throw "Per-user Uninstall.exe /quiet failed with $($pUn.ExitCode)" }
        if ((Test-Path $hkcuClsid) -or (Test-Path (Join-Path $userDir "CR3WICCodec.dll")) -or (Test-Path (Join-Path $userDir "libraw.dll"))) {
            throw "Per-user uninstall left codec artifacts behind (hkcu=$(Test-Path $hkcuClsid), dll=$(Test-Path (Join-Path $userDir 'CR3WICCodec.dll')))"
        }
        Write-Host "   Per-User Setup + WIC + Tuning + Lock-Safe Swap + Uninstall: OK" -ForegroundColor Green

        # 4E. Machine-Wide Setup install + shadowing HKCU cleanup (if elevated)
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
            Assert-RegisteredWicWorks "MachineWide" $false

            $sysDir = Join-Path $env:ProgramFiles "CR3WICCodec"
            $sysUn = Join-Path $sysDir "Uninstall.exe"
            $pSysUn = Start-Process -FilePath $sysUn -ArgumentList "/quiet" -Wait -PassThru
            if ($pSysUn.ExitCode -ne 0) { throw "Machine-wide Uninstall.exe /quiet failed with $($pSysUn.ExitCode)" }
            $hklmClsid = "HKLM:\SOFTWARE\Classes\CLSID\{D7E4A3B1-5C8F-4A9E-9B2D-6F1A8E3C4D50}"
            if ((Test-Path $hklmClsid) -or (Test-Path (Join-Path $sysDir "CR3WICCodec.dll")) -or (Test-Path (Join-Path $sysDir "libraw.dll"))) {
                throw "Machine-wide uninstall left codec artifacts behind!"
            }
            Write-Host "   Machine-Wide Setup + HKCU-Override-Cleanup + Live WIC + Uninstall: OK" -ForegroundColor Green
        }
    } else {
        Write-Host "=== [4/4] Live Install/Uninstall E2E skipped (pass -IncludeInstallTests on CI/VM) ===" -ForegroundColor Gray
    }
} finally {
    Remove-Item -Path $tmpTestDir -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host "`nAll requested test checks passed!" -ForegroundColor Green
