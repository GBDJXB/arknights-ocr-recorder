[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$currentVersion = [regex]::Match((Get-Content -LiteralPath (Join-Path $repo 'include\version.h') -Raw), '(?m)^#define ARKOCR_VERSION "([^"]+)"').Groups[1].Value
if (-not $currentVersion) { throw 'Cannot read ARKOCR_VERSION from include\version.h.' }
$fixtures = Join-Path $repo ('build\test-output\' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $fixtures | Out-Null
& (Join-Path $repo 'build\x64\Release\ArknightsOcrRecorderTests.exe') $fixtures
if ($LASTEXITCODE -ne 0) { throw "Native tests failed with exit code $LASTEXITCODE." }

Add-Type -AssemblyName System.IO.Compression.FileSystem
Add-Type -AssemblyName System.Drawing
$tar = (Get-Command tar.exe -ErrorAction Stop).Source

function Require([bool]$Condition, [string]$Message) {
    if (-not $Condition) { throw $Message }
}

function Check-Gaps($Actual, [int[]]$Expected, [string]$Context) {
    $fields = 'duplicate', 'no_new_frame', 'window_unavailable', 'window_changed', 'stream_restarts'
    Require ($null -ne $Actual -and @($Actual.PSObject.Properties).Count -eq $fields.Count) "Invalid gap object for $Context."
    for ($j = 0; $j -lt $fields.Count; ++$j) {
        $field = $fields[$j]
        $value = $Actual.$field
        Require (($value -is [int] -or $value -is [long]) -and $value -eq $Expected[$j]) "Unexpected $field for $Context."
    }
}

function Check-Fixture([string]$Name, [int]$Frames, [bool]$Recovered, [int]$IntervalMs, [int]$SchemaVersion = 3) {
    $Legacy = $SchemaVersion -eq 1
    $extension = if ($Legacy) { 'png' } else { 'jpg' }
    $schema = "arkocr-package/$SchemaVersion"
    $format = if ($Legacy) { 'PNG RGB8' } else { 'jpeg_q95_444' }
    $tolerance = if ($Legacy) { 0 } else { 8 }
    $dir = Join-Path $fixtures $Name
    $zips = @(Get-ChildItem -LiteralPath $dir -Filter '*.zip')
    Require ($zips.Count -eq 1) "Expected one ZIP for $Name."
    Require (@(Get-ChildItem -LiteralPath $dir -Filter '*.partial').Count -eq 0) "Partial ZIP left for $Name."
    $path = $zips[0].FullName
    $id = $zips[0].BaseName
    $expected = @("$id/manifest.json")
    for ($i = 1; $i -le $Frames; ++$i) {
        $base = "$id/frames/{0:000000}" -f $i
        $expected += "$base.$extension", "$base.json"
    }

    $raw = [IO.File]::ReadAllBytes($path)
    $eocd = $raw.Length - 22
    $locator = $eocd - 20
    Require ([BitConverter]::ToUInt32($raw, $eocd) -eq 0x06054b50) "Missing EOCD for $Name."
    Require ([BitConverter]::ToUInt16($raw, $eocd + 10) -eq 65535) "Missing EOCD ZIP64 sentinel for $Name."
    Require ([BitConverter]::ToUInt32($raw, $locator) -eq 0x07064b50) "Missing ZIP64 locator for $Name."
    $zip64 = [int][BitConverter]::ToUInt64($raw, $locator + 8)
    Require ([BitConverter]::ToUInt32($raw, $zip64) -eq 0x06064b50) "Missing ZIP64 EOCD for $Name."
    $central = [int][BitConverter]::ToUInt64($raw, $zip64 + 48)
    Require ([BitConverter]::ToUInt32($raw, $central) -eq 0x02014b50) "Missing central directory for $Name."
    Require ([BitConverter]::ToUInt16($raw, $central + 8) -eq 2048) "Missing ZIP UTF-8 name flag for $Name."
    Require ([BitConverter]::ToUInt16($raw, $central + 10) -eq 0) "ZIP entries are not STORE for $Name."
    Require ([BitConverter]::ToUInt16($raw, 6) -eq 2048) "Unexpected local ZIP flags for $Name."

    $listed = @(& $tar -tf $path)
    if ($LASTEXITCODE -ne 0) { throw "tar.exe -tf failed for $Name." }
    Require (@(Compare-Object ($expected | Sort-Object) ($listed | Sort-Object) -CaseSensitive).Count -eq 0) "tar.exe names differ for $Name."
    $extract = Join-Path $dir 'tar-extracted'
    New-Item -ItemType Directory -Path $extract | Out-Null
    & $tar -xf $path -C $extract
    if ($LASTEXITCODE -ne 0) { throw "tar.exe -xf failed for $Name." }

    $zip = [IO.Compression.ZipFile]::OpenRead($path)
    $metadata = @{}
    $raw = @{}
    try {
        $names = @($zip.Entries | ForEach-Object FullName)
        Require (@(Compare-Object ($expected | Sort-Object) ($names | Sort-Object) -CaseSensitive).Count -eq 0) ".NET ZIP names differ for $Name."
        foreach ($entry in $zip.Entries) {
            $extracted = Join-Path $extract $entry.FullName
            $length = (Get-Item -LiteralPath $extracted).Length
            Require ($entry.Length -gt 0 -and $entry.Length -eq $entry.CompressedLength -and $entry.Length -eq $length) "Entry sizes differ for $($entry.FullName)."
            $stream = $entry.Open()
            try {
                if ($entry.Name.EndsWith('.json')) {
                    $reader = New-Object IO.StreamReader($stream, [Text.UTF8Encoding]::new($false, $true))
                    try { $text = $reader.ReadToEnd() } finally { $reader.Dispose() }
                    Require ($text -ceq [IO.File]::ReadAllText($extracted, [Text.Encoding]::UTF8)) "JSON content differs for $($entry.FullName)."
                    $metadata[$entry.Name] = ConvertFrom-Json -InputObject $text
                    $raw[$entry.Name] = $text
                } else {
                    $memory = New-Object IO.MemoryStream
                    try {
                        $stream.CopyTo($memory)
                        $bytes = $memory.ToArray()
                        Require ([Convert]::ToBase64String($bytes) -ceq [Convert]::ToBase64String([IO.File]::ReadAllBytes($extracted))) "Image content differs for $($entry.FullName)."
                        if ($Legacy) {
                            Require ($bytes[24] -eq 8 -and $bytes[25] -eq 2) 'Expected RGB8 PNG.'
                        } else {
                            Require ($bytes[0] -eq 255 -and $bytes[1] -eq 216) 'Expected JPEG SOI.'
                        }
                        $memory.Position = 0
                        $image = [Drawing.Bitmap]::new($memory)
                        try {
                            $index = [int][IO.Path]::GetFileNameWithoutExtension($entry.Name)
                            $width = if ($index -eq 4) { 4 } else { 3 }
                            $color = if ($index -eq 2) { 'Blue' } elseif ($index -eq 4) { 'Black' } else { 'Red' }
                            $expectedColor = [Drawing.Color]::FromName($color)
                            Require ($image.Width -eq $width -and $image.Height -eq 2) 'Unexpected image dimensions.'
                            for ($y = 0; $y -lt $image.Height; ++$y) {
                                for ($x = 0; $x -lt $image.Width; ++$x) {
                                    $pixel = $image.GetPixel($x, $y)
                                    Require (([Math]::Abs([int]$pixel.R - $expectedColor.R) -le $tolerance) -and
                                             ([Math]::Abs([int]$pixel.G - $expectedColor.G) -le $tolerance) -and
                                             ([Math]::Abs([int]$pixel.B - $expectedColor.B) -le $tolerance)) 'Unexpected RGB values.'
                                }
                            }
                        } finally { $image.Dispose() }
                    } finally { $memory.Dispose() }
                }
            } finally { $stream.Dispose() }
        }
    } finally { $zip.Dispose() }

    $manifest = $metadata['manifest.json']
    Require ($manifest.schema -ceq $schema -and $manifest.package_id -ceq $id) "Invalid manifest identity for $Name."
    Require ($manifest.recovered -eq $Recovered -and $manifest.frame_count -eq $Frames) "Invalid manifest result for $Name."
    $version = switch ($Name) {
        'legacy' { '0.1.0' }
        'legacy-jpeg' { '0.2.1' }
        'missing-settings' { '0.3.0' }
        default { $currentVersion }
    }
    Require ($manifest.recorder_version -ceq $version) "Unexpected recorder version for $Name."
    Require ($manifest.capture.interval_ms -eq $IntervalMs -and $manifest.capture.format -ceq $format -and
             $manifest.capture.dedupe -ceq 'exact' -and $manifest.capture.region -ceq 'client' -and
             $manifest.capture.cursor -eq $false) "Unexpected capture settings for $Name."
    # Match raw text: PowerShell 7 ConvertFrom-Json turns ISO-8601 strings into DateTime.
    Require ($raw['manifest.json'] -match ('"{0}"\s*:\s*"\d{{4}}-\d\d-\d\dT[^"]*Z"' -f 'started_at_utc') -and $raw['manifest.json'] -match ('"{0}"\s*:\s*"\d{{4}}-\d\d-\d\dT[^"]*Z"' -f 'finished_at_utc')) 'Expected UTC manifest timestamps.'
    $manifestText = $raw['manifest.json']
    if ($Name -in 'normal', 'recovered', 'empty-normal') {
        $player = $manifest.player_settings
        $scale = if ($Name -eq 'recovered') { 90 } else { 100 }
        $skin = if ($Name -eq 'recovered') { 'other' } else { 'default' }
        $confirmation = if ($Name -eq 'recovered') { '2026-12-04T10:14:57.456Z' } else { '2026-12-04T10:14:58.123Z' }
        Require (($player.ui_scale -is [int] -or $player.ui_scale -is [long]) -and $player.ui_scale -eq $scale -and $player.hud_skin -ceq $skin) "Player settings differ for $Name."
        Require ($manifestText -cmatch ('"confirmed_at_utc"\s*:\s*"' + [regex]::Escape($confirmation) + '"')) "Player confirmation timestamp differs for $Name."
    } else {
        Require ($null -eq $manifest.player_settings -and $manifestText -cmatch '"player_settings"\s*:\s*null') "Expected null player settings for $Name."
    }

    $totals = switch ($Name) {
        'normal' { 2, 3, 3, 1, 2 }
        'recovered' { 1, 1, 1, 1, 1 }
        'missing-settings' { 0, 0, 2, 0, 0 }
        'empty-normal' { 0, 0, 1, 0, 0 }
        default { 0, 0, 0, 0, 0 }
    }
    Check-Gaps $manifest.gap_totals $totals "$Name gap_totals"
    if ($Recovered) {
        Require ($null -eq $manifest.after_last_frame -and $manifestText -cmatch '"after_last_frame"\s*:\s*null') "Expected unknown trailing gap for $Name."
    } else {
        $trailing = if ($Name -eq 'normal') { 1, 0, 1, 0, 1 } else { 0, 0, 1, 0, 0 }
        Check-Gaps $manifest.after_last_frame $trailing "$Name after_last_frame"
    }

    Require (@($manifest.client_sizes).Count -eq $(if ($Frames -eq 4) { 2 } elseif ($Frames) { 1 } else { 0 })) "Unexpected size groups for $Name."
    if ($Frames) {
        Require ($manifest.game.exe_name -ceq 'Arknights.exe' -and $manifest.game.class_name -ceq 'UnityWndClass' -and $manifest.game.title -ceq ([string][char]0x660e + [char]0x65e5 + [char]0x65b9 + [char]0x821f)) "Game identity differs for $Name."
        Require ($manifest.client_sizes[0].width -eq 3 -and $manifest.client_sizes[0].height -eq 2 -and $manifest.client_sizes[0].frames -eq [Math]::Min($Frames, 3)) "Invalid first size summary for $Name."
        if ($Frames -eq 4) {
            Require ($manifest.client_sizes[1].width -eq 4 -and $manifest.client_sizes[1].height -eq 2 -and $manifest.client_sizes[1].frames -eq 1) 'Invalid resized group.'
        }
    }
    for ($i = 1; $i -le $Frames; ++$i) {
        $frame = $metadata[('{0:000000}.json' -f $i)]
        if ($SchemaVersion -eq 3) {
            $gaps = switch ("$Name/$i") {
                'normal/1' { 0, 1, 2, 0, 0 }
                'normal/2' { 1, 2, 0, 1, 1 }
                'recovered/1' { 0, 0, 1, 0, 0 }
                'recovered/2' { 1, 1, 0, 1, 1 }
                'missing-settings/1' { 0, 0, 2, 0, 0 }
                default { 0, 0, 0, 0, 0 }
            }
            Check-Gaps $frame.since_previous $gaps "$Name frame $i"
        } else {
            Require ($null -eq $frame.PSObject.Properties['since_previous']) "Legacy frame was modified for $Name."
        }
        $width = if ($i -eq 4) { 4 } else { 3 }
        Require ($frame.index -eq $i -and $frame.source_time_100ns -is [string] -and $frame.source_time_100ns -match '^\d+$') "Invalid frame index or source timestamp for $Name."
        Require ($frame.client.width -eq $width -and $frame.client.height -eq 2 -and $frame.window.width -eq ($width + 16) -and $frame.window.height -eq 41 -and $frame.dpi -eq 144) "Invalid frame geometry for $Name."
        Require ($raw[('{0:000000}.json' -f $i)] -match ('"{0}"\s*:\s*"\d{{4}}-\d\d-\d\dT[^"]*Z"' -f 'captured_at_utc')) 'Expected UTC frame timestamp.'
    }
    Write-Host "PASS $Name ZIP64 via .NET ZipFile and tar.exe ($Frames frames)"
}

Check-Fixture 'normal' 4 $false 4000
Check-Fixture 'recovered' 2 $true 7000
Check-Fixture 'empty' 0 $true 3000 2
Check-Fixture 'empty-normal' 0 $false 3000
Check-Fixture 'legacy' 1 $true 1000 1
Check-Fixture 'legacy-jpeg' 1 $true 6000 2
Check-Fixture 'missing-settings' 1 $true 6000
Write-Host "All offline tests passed. Fixtures: $fixtures"
