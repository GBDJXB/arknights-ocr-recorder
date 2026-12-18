[CmdletBinding()]
param(
    [ValidateSet('report', 'check', 'watch', 'accept')]
    [string]$Mode = 'report',
    [string]$HookEvent = 'SessionStart',
    [int]$PollSeconds = 60,
    [string]$Commit
)

# Reports Stronghold-Protocol-Next commits that touch files AOR depends on.
# Changes are read from SPN git objects at a shared ref with repo-relative
# paths, so SPN worktree locations never matter.
#   report  print pending changes (manual use)
#   check   hook mode: print hook JSON with the report as additionalContext
#   watch   async hook mode: poll the ref and exit 2 with the report on stderr
#   accept  move the reviewed baseline in spn-watch.json to -Commit

$utf8 = New-Object System.Text.UTF8Encoding $false
[Console]::OutputEncoding = $utf8
$OutputEncoding = $utf8

$repo = Split-Path -Parent $PSScriptRoot
$configPath = Join-Path $PSScriptRoot 'spn-watch.json'
$config = Get-Content -LiteralPath $configPath -Raw -Encoding UTF8 | ConvertFrom-Json
$paths = @($config.paths.PSObject.Properties.Name)
# Keep hook context small; the report prints the command for the full diff.
$maxDiffChars = 6000
$maxCommits = 30

function Invoke-Git {
    & git.exe -c core.quotepath=off @args 2>$null
}

function Find-SpnGitDir {
    $candidates = @()
    if ($env:AOR_SPN_REPO) { $candidates += $env:AOR_SPN_REPO }
    # The AOR common git dir lives in the primary checkout even when this
    # session runs in a linked worktree elsewhere.
    $common = Invoke-Git -C $repo rev-parse --path-format=absolute --git-common-dir
    if ($LASTEXITCODE -eq 0 -and $common) {
        $candidates += Join-Path (Split-Path -Parent (Split-Path -Parent $common)) $config.sibling
    }
    foreach ($candidate in $candidates) {
        if (-not (Test-Path -LiteralPath $candidate)) { continue }
        $url = Invoke-Git -C $candidate remote get-url origin
        if ($LASTEXITCODE -ne 0 -or "$url" -notlike "*$($config.remote)*") { continue }
        $gitDir = Invoke-Git -C $candidate rev-parse --path-format=absolute --git-common-dir
        if ($LASTEXITCODE -eq 0 -and $gitDir) { return "$gitDir" }
    }
    return $null
}

function Get-Tip([string]$gitDir) {
    $tip = Invoke-Git --git-dir $gitDir rev-parse --verify -q "$($config.ref)^{commit}"
    if ($LASTEXITCODE -ne 0) { return $null }
    return "$tip"
}

function Get-ChangedFiles([string]$gitDir, [string]$base, [string]$tip) {
    if ($base -eq $tip) { return @() }
    $listed = Invoke-Git --git-dir $gitDir diff --name-only $base $tip '--' @paths
    $found = Invoke-Git --git-dir $gitDir diff --name-only "-G$($config.pickaxe)" $base $tip '--' @($config.pickaxeScope)
    return @(@($listed) + @($found) | Where-Object { $_ } | Sort-Object -Unique)
}

function Format-Report([string]$gitDir, [string]$base, [string]$tip, [string[]]$files) {
    $lines = New-Object System.Collections.Generic.List[string]
    $lines.Add("Stronghold-Protocol-Next $($config.ref) moved $($base.Substring(0, 12)) -> $($tip.Substring(0, 12)); $($files.Count) file(s) that arknights-ocr-recorder (AOR) depends on changed.")
    $lines.Add("SPN git dir: $gitDir")
    Invoke-Git --git-dir $gitDir merge-base --is-ancestor $base $tip
    if ($LASTEXITCODE -ne 0) { $lines.Add('WARNING: the baseline is not an ancestor of the tip (SPN history was rewritten); the diff compares the two trees directly.') }
    $lines.Add('')
    $lines.Add('Why AOR watches each file:')
    foreach ($file in $files) {
        $reason = $config.paths.$file
        if (-not $reason) { $reason = "not in the watch list; its diff matches /$($config.pickaxe)/. Consider adding it to scripts/spn-watch.json." }
        $lines.Add("- ${file}: $reason")
    }
    $lines.Add('')
    $lines.Add('Commits:')
    $commits = @(Invoke-Git --git-dir $gitDir log --format='%h %ad %s' --date=short "$base..$tip" '--' @files)
    foreach ($line in ($commits | Select-Object -First $maxCommits)) { $lines.Add("  $line") }
    if ($commits.Count -gt $maxCommits) { $lines.Add("  ... $($commits.Count - $maxCommits) older commit(s) omitted") }
    $lines.Add('')
    $lines.Add('Name status:')
    foreach ($line in @(Invoke-Git --git-dir $gitDir diff --name-status -M $base $tip '--' @files)) { $lines.Add("  $line") }
    $lines.Add('')
    $diff = @(Invoke-Git --git-dir $gitDir diff -M $base $tip '--' @files)
    $lines.Add("Diff ($($diff.Count) lines):")
    $budget = $maxDiffChars
    foreach ($line in $diff) {
        $budget -= $line.Length + 1
        if ($budget -lt 0) {
            $lines.Add("... diff truncated; full diff: git --git-dir `"$gitDir`" diff -M $base $tip -- $($files -join ' ')")
            break
        }
        $lines.Add($line)
    }
    $lines.Add('')
    $lines.Add('Task for Claude: read docs/design.md, then judge for each change point whether AOR must change (package format, frame or manifest fields, window rules, capture behavior, player-setting guidance in the GUI and README), needs no change, or needs a follow-up in SPN instead. Report the change points, your verdict for each, and the exact AOR edits you propose. Do not edit AOR files until the user approves.')
    $lines.Add("After the user decides, record the review with: powershell -NoProfile -ExecutionPolicy Bypass -File scripts/spn-watch.ps1 -Mode accept -Commit $tip . Commit scripts/spn-watch.json together with the AOR change it led to, or on its own when no change was needed.")
    return ($lines -join "`n")
}

function Get-NotifiedPath {
    $path = Invoke-Git -C $repo rev-parse --path-format=absolute --git-path spn-watch-notified
    return "$path"
}

function Read-Notified {
    $path = Get-NotifiedPath
    if (Test-Path -LiteralPath $path) { return (Get-Content -LiteralPath $path -Raw).Trim() }
    return ''
}

function Write-Notified([string]$tip) {
    [System.IO.File]::WriteAllText((Get-NotifiedPath), $tip, $utf8)
}

function Write-HookJson([string]$message, [string]$context) {
    @{
        systemMessage = $message
        hookSpecificOutput = @{ hookEventName = $HookEvent; additionalContext = $context }
    } | ConvertTo-Json -Compress -Depth 4
}

if ($Mode -eq 'accept') {
    if ($Commit -notmatch '^[0-9a-f]{40}$') { throw '-Commit must be the full 40-character SPN commit printed in the report.' }
    $gitDir = Find-SpnGitDir
    if (-not $gitDir) { throw 'Stronghold-Protocol-Next was not found. Set AOR_SPN_REPO to any of its checkouts.' }
    Invoke-Git --git-dir $gitDir cat-file -e "$Commit^{commit}"
    if ($LASTEXITCODE -ne 0) { throw "Commit $Commit does not exist in $gitDir." }
    $text = [System.IO.File]::ReadAllText($configPath, $utf8)
    $updated = [regex]::Replace($text, '("baseline":\s*")[0-9a-f]{40}(")', "`${1}$Commit`${2}")
    [System.IO.File]::WriteAllText($configPath, $updated, $utf8)
    Write-Output "Baseline set to $Commit."
    exit 0
}

$gitDir = Find-SpnGitDir
if (-not $gitDir) {
    if ($Mode -eq 'check' -and $HookEvent -eq 'SessionStart') {
        Write-HookJson 'spn-watch: Stronghold-Protocol-Next not found; upstream changes are not being watched.' "spn-watch could not find a Stronghold-Protocol-Next checkout whose origin matches $($config.remote) (looked at AOR_SPN_REPO and the sibling '$($config.sibling)' of the AOR primary checkout). Tell the user upstream watching is off until AOR_SPN_REPO points at any SPN checkout."
    } elseif ($Mode -eq 'report') {
        Write-Output 'Stronghold-Protocol-Next was not found. Set AOR_SPN_REPO to any of its checkouts.'
    }
    exit 0
}

$base = $config.baseline
Invoke-Git --git-dir $gitDir cat-file -e "$base^{commit}"
if ($LASTEXITCODE -ne 0) {
    $text = "spn-watch: baseline $base is missing from $gitDir. Fetch SPN or pick a new baseline with -Mode accept after reviewing."
    if ($Mode -eq 'check') { Write-HookJson 'spn-watch: baseline commit missing in SPN.' $text } elseif ($Mode -eq 'report') { Write-Output $text }
    exit 0
}

if ($Mode -eq 'watch') {
    $seen = Get-Tip $gitDir
    while ($true) {
        Start-Sleep -Seconds $PollSeconds
        $tip = Get-Tip $gitDir
        if (-not $tip -or $tip -eq $seen) { continue }
        $seen = $tip
        if ($tip -eq (Read-Notified)) { continue }
        $files = Get-ChangedFiles $gitDir $base $tip
        if ($files.Count -eq 0) { continue }
        Write-Notified $tip
        [Console]::Error.WriteLine((Format-Report $gitDir $base $tip $files))
        exit 2
    }
}

$tip = Get-Tip $gitDir
if (-not $tip) {
    if ($Mode -eq 'report') { Write-Output "$($config.ref) does not exist in $gitDir." }
    exit 0
}
$files = Get-ChangedFiles $gitDir $base $tip
if ($files.Count -eq 0) {
    if ($Mode -eq 'report') { Write-Output "No watched changes: $($config.ref) is at $tip, baseline $base." }
    exit 0
}
$report = Format-Report $gitDir $base $tip $files
if ($Mode -eq 'report') {
    Write-Output $report
    exit 0
}
if ($HookEvent -ne 'SessionStart' -and $tip -eq (Read-Notified)) { exit 0 }
Write-Notified $tip
Write-HookJson "spn-watch: $($files.Count) Stronghold-Protocol-Next file(s) AOR depends on changed; Claude will assess and ask before editing." $report
