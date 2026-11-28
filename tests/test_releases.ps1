<#
.SYNOPSIS
    Verifies RELEASES.md section extraction and Release Downloads Template substitution
    using the exact logic of .github/workflows/build-release.yml.
#>
[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
$ReleasesPath = Join-Path $RepoRoot "RELEASES.md"
$CmakePath = Join-Path $RepoRoot "CMakeLists.txt"

function Get-ChangelogSection {
    param([string[]]$AllLines, [string]$HeaderPattern)
    $inSec = $false
    $secLevel = 0
    $buf = [System.Collections.Generic.List[string]]::new()
    foreach ($line in $AllLines) {
        if (-not $inSec) {
            if ($line -match $HeaderPattern) {
                $inSec = $true
                $secLevel = $Matches[1].Length
            }
            continue
        }
        if ($line -match "^(#{1,2})\s+" -and $Matches[1].Length -le $secLevel) {
            break
        }
        $buf.Add($line)
    }
    return ($buf -join "`n").Trim()
}

$lines = Get-Content -Path $ReleasesPath -Encoding UTF8
$templateRaw = Get-ChangelogSection -AllLines $lines -HeaderPattern "^(#{1,2})\s+Release Downloads Template(?:\s|$)"
if ([string]::IsNullOrWhiteSpace($templateRaw)) {
    throw "Missing '## Release Downloads Template' section in RELEASES.md"
}

$cmakeTxt = Get-Content -Path $CmakePath -Raw
$currentVersion = $null
if ($cmakeTxt -match "project\s*\(\s*CR3WICCodec\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)") {
    $currentVersion = "v$($Matches[1])"
}

$tags = [System.Collections.Generic.List[string]]::new()
foreach ($line in $lines) {
    if ($line -match "^##\s+(v[0-9]+\.[0-9]+\.[0-9]+)(?:\s|$)") {
        $tags.Add($Matches[1])
    }
}
if ($tags.Count -eq 0) {
    throw "No release sections found in RELEASES.md"
}
if ($currentVersion -and -not ($tags -contains $currentVersion)) {
    throw "Current CMakeLists.txt version '$currentVersion' has no section in RELEASES.md"
}

foreach ($tag in $tags) {
    $version = $tag.TrimStart('v', 'V')
    $escapedTag = [regex]::Escape($tag)
    $body = Get-ChangelogSection -AllLines $lines -HeaderPattern "^(#{1,2})\s+\[?$escapedTag\]?(?:\s|$)"
    if ([string]::IsNullOrWhiteSpace($body)) {
        throw "Empty section for $tag in RELEASES.md"
    }
    $template = $templateRaw.Replace("{{TAG}}", $tag).Replace("{{VERSION}}", $version)
    $fullNotes = "$body`n`n---`n`n$template".Replace("{{TAG}}", $tag).Replace("{{VERSION}}", $version)
    if ($fullNotes.Contains("{{")) {
        throw "Unresolved template placeholder in $tag"
    }
}

Write-Host "   RELEASES.md verified ($($tags.Count) versions incl. $currentVersion)." -ForegroundColor Green
