
[CmdletBinding()]
param([switch]$Test)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path -LiteralPath $vswhere -PathType Leaf)) {
    throw "Visual Studio Installer vswhere.exe was not found: $vswhere"
}
$installation = & $vswhere -latest -products '*' `-requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if ($LASTEXITCODE -ne 0 -or -not $installation) {
    throw 'Visual Studio with the C++ x64 tools and MSVC v143 is required.'
}
$msbuild = Join-Path $installation 'MSBuild\Current\Bin\MSBuild.exe'
# Use the installed, pinned SDK directly so MSBuild does not probe user SDK directories.
$sdk = (Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Microsoft SDKs\Windows\v10.0' -Name InstallationFolder).InstallationFolder
$sdkVersion = '10.0.26100.0'
if (-not (Test-Path -LiteralPath (Join-Path $sdk "Include\$sdkVersion\um\Windows.h"))) {
    throw "Windows SDK $sdkVersion is required."
}
foreach ($project in 'arknights-ocr-recorder.vcxproj', 'arknights-ocr-recorder-tests.vcxproj') {
    & $msbuild (Join-Path $repo $project) /m /v:minimal /p:Configuration=Release /p:Platform=x64 "/p:_LatestWindowsTargetPlatformVersion=$sdkVersion" "/p:TargetPlatformSdkPath=$($sdk.TrimEnd('\') + '/')" "/p:TargetPlatformDisplayName=Windows SDK $sdkVersion"
    if ($LASTEXITCODE -ne 0) { throw "$project failed with exit code $LASTEXITCODE." }
}
if ($Test) {
    & (Join-Path $PSScriptRoot 'test.ps1')
}
