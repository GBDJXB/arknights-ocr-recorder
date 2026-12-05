[CmdletBinding()]
param([switch]$SkipBuild)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
if (-not $SkipBuild) { & (Join-Path $PSScriptRoot 'build.ps1') -Test }

$header = Get-Content -LiteralPath (Join-Path $repo 'include\version.h') -Raw
if ($header -notmatch '(?m)^#define ARKOCR_VERSION "([0-9]+\.[0-9]+\.[0-9]+)"') {
    throw 'Cannot read ARKOCR_VERSION from include\version.h.'
}
$version = $Matches[1]
$exe = Join-Path $repo 'build\x64\Release\ArknightsOcrRecorder.exe'
if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { throw "Missing release EXE: $exe" }
if ([Diagnostics.FileVersionInfo]::GetVersionInfo($exe).ProductVersion -ne $version) {
    throw 'The EXE product version differs from ARKOCR_VERSION.'
}

$target = Join-Path $repo 'ArknightsOcrRecorder.exe'
$staging = Join-Path $repo ([Guid]::NewGuid().ToString('N') + '.tmp')
try {
    Copy-Item -LiteralPath $exe -Destination $staging
    if ([IO.File]::Exists($target)) {
        [IO.File]::Replace($staging, $target, [System.Management.Automation.Language.NullString]::Value)
    } else {
        [IO.File]::Move($staging, $target)
    }
} finally {
    if ([IO.File]::Exists($staging)) { Remove-Item -LiteralPath $staging }
}
Write-Host "Root EXE: $target"
