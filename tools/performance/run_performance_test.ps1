[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Adb,
    [Parameter(Mandatory)][ValidatePattern('^emulator-\d+$')][string]$Serial,
    [Parameter(Mandatory)][ValidatePattern('^\d+$')][string]$ReceiverPid,
    [Parameter(Mandatory)][Diagnostics.Process]$Sender,
    [Parameter(Mandatory)][string]$Profile,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [ValidatePattern('^\d+\.\d{3}$')][string]$StreamLogStart,
    [ValidateRange(5,600)][int]$DurationSeconds = 30,
    [ValidateRange(0,300)][int]$WarmupSeconds = 0,
    [switch]$BoundaryDiagnostics,
    [switch]$FramePacingTrace,
    [string]$SourceCommit,
    [switch]$ReadSenderClipboard,
    [string]$SenderDiagnosticsFile
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/local_test.ps1"
. "$PSScriptRoot/measurements.ps1"
. "$PSScriptRoot/pacing_trace.ps1"
$null = New-Item -ItemType Directory -Path $OutputDirectory -Force
$warmup = [Diagnostics.Stopwatch]::StartNew()
if ($WarmupSeconds) {
    Write-Host "Warming up for $WarmupSeconds seconds after the first Surface release."
    Start-Sleep -Seconds $WarmupSeconds
}
$warmup.Stop()

function Read-DiagnosticText {
    if ($SenderDiagnosticsFile) { Get-Content -LiteralPath $SenderDiagnosticsFile -Raw }
    elseif ($ReadSenderClipboard) { Get-Clipboard -Raw }
}

$androidStart = Get-AndroidLogStart $Adb $Serial
$pacingStart = $null
$pacingEnd = $null
if ($FramePacingTrace) {
    try { $pacingStart = Get-PacingBoundary $Adb $Serial }
    catch { Write-Verbose $_.Exception.Message }
}
$start = [DateTimeOffset]::UtcNow
$before = Get-SenderUsage $Sender
$timer = [Diagnostics.Stopwatch]::StartNew()
Write-Host "Measuring for $DurationSeconds seconds. Keep the moving pattern visible and leave mirroring active."
$issues = @()
$firstSnapshot = $null
$firstSession = $null
$lastSession = $null
$leadSeconds = [Math]::Min(10, [Math]::Floor($DurationSeconds / 2))
if ($BoundaryDiagnostics) {
    Write-Host 'Use Copy diagnostics for the start sample now.'
    Start-Sleep -Seconds 3
    try {
        $firstSnapshot = Convert-SenderDiagnostics -Text (Read-DiagnosticText) -Start $start -End ([DateTimeOffset]::UtcNow) -Profile $Profile -SessionIdentity ([ref]$firstSession)
        if (!$firstSnapshot) { $issues += 'The start diagnostic sample is unavailable.' }
    } catch { $issues += "Start diagnostics: $($_.Exception.Message)" }
    $leadSeconds = 3
}
$untilEndPromptMs = [Math]::Max(0, ($DurationSeconds - $leadSeconds) * 1000 - $timer.ElapsedMilliseconds)
Start-Sleep -Milliseconds $untilEndPromptMs
if ($ReadSenderClipboard -or $SenderDiagnosticsFile) {
    Write-Host 'Use Copy diagnostics in the Sender now. If using a file, save the copied text to that file.'
}
Start-Sleep -Milliseconds ([Math]::Max(0, $DurationSeconds * 1000 - $timer.ElapsedMilliseconds))
$after = Get-SenderUsage $Sender
$end = [DateTimeOffset]::UtcNow
$timer.Stop()
if ($FramePacingTrace) {
    try { $pacingEnd = Get-PacingBoundary $Adb $Serial }
    catch { Write-Verbose $_.Exception.Message }
}
$compositor = [ordered]@{status='unavailable'; reason='Compositor sample was not requested.'}
if ($FramePacingTrace) {
    try { $compositor = Get-VideoCompositorSample $Adb $Serial $OutputDirectory }
    catch { $compositor.reason = $_.Exception.Message }
}
$snapshot = $null
try {
    $lastSampleStart = if ($BoundaryDiagnostics) { $end.AddSeconds(-$leadSeconds - 1) } else { $start }
    $snapshot = Convert-SenderDiagnostics -Text (Read-DiagnosticText) -Start $lastSampleStart -End $end -Profile $Profile -SessionIdentity ([ref]$lastSession)
    if (!$snapshot) { $issues += 'No in-window Sender diagnostic snapshot confirmed the requested profile and streaming state.' }
} catch { $issues += "Sender diagnostics: $($_.Exception.Message)" }
$deltas = 'unavailable'
$sampleSeconds = 'unavailable'
if ($firstSnapshot -and $snapshot -and $firstSession -and $firstSession -ne 'unavailable' -and
    $firstSession -ceq $lastSession -and $firstSnapshot.appliedProfile -ceq $snapshot.appliedProfile) {
    $sampleSeconds = [Math]::Round(([DateTimeOffset]::Parse($snapshot.timestampUtc) -
        [DateTimeOffset]::Parse($firstSnapshot.timestampUtc)).TotalSeconds, 3)
    if ($sampleSeconds -gt 0) {
        $deltas = Compare-SessionCounters $firstSnapshot $snapshot
        $snapshot.metrics.effectiveEncodedVideoMbps = if ($deltas.encodedVideoBytes -is [long]) {
            [math]::Round(8 * $deltas.encodedVideoBytes / ($sampleSeconds * 1e6), 3)
        } else { 'unavailable' }
        $snapshot.metrics.effectiveTransportedVideoMbps = if ($deltas.transportedVideoBytes -is [long]) {
            [math]::Round(8 * $deltas.transportedVideoBytes / ($sampleSeconds * 1e6), 3)
        } else { 'unavailable' }
    }
} elseif ($BoundaryDiagnostics) { $issues += 'Counter deltas require two valid snapshots from the same session and applied profile.' }
$senderUsage = [ordered]@{ cpuPercentOneCore = 'unavailable'; workingSetBytes = 'unavailable' }
if ($after) { $senderUsage.workingSetBytes = $after.WorkingSetBytes }
if ($before -and $after) {
    $seconds = ($after.SampleUtc - $before.SampleUtc).TotalSeconds
    if ($seconds -gt 0 -and $after.CpuSeconds -ge $before.CpuSeconds) {
        $senderUsage.cpuPercentOneCore = [math]::Round(100 * ($after.CpuSeconds - $before.CpuSeconds) / $seconds, 2)
    }
}
$warningCount = 'unavailable'
$decoder = 'unavailable'
$androidEnd = $null
try {
    $androidEnd = Get-AndroidLogStart $Adb $Serial
    $log = Get-ReceiverLog $Adb $Serial $androidStart $ReceiverPid
    $warningLines = @($log.StdOut -split '\r?\n' | Where-Object {
        $_ -match '^\s*(\d+\.\d+)\s+\d+\s+\d+\s+[WEF]\s+(?:PC_TV_MIRROR|CCodec|ACodec|AndroidRuntime)\s*:' -and
        [decimal]::Parse($Matches[1], [Globalization.CultureInfo]::InvariantCulture) -le
        [decimal]::Parse($androidEnd, [Globalization.CultureInfo]::InvariantCulture)
    })
    $warningCount = $warningLines.Count
    $warningLines | Set-Content -LiteralPath (Join-Path $OutputDirectory 'measurement-warnings.log') -Encoding UTF8
    $streamLog = if ($StreamLogStart) { Get-ReceiverLog $Adb $Serial $StreamLogStart $ReceiverPid } else { $log }
    $decoders = @([regex]::Matches($streamLog.StdOut, '(?i)\b((?:c2|OMX)\.[\w.]+\.(?:avc|h264)\.decoder)\b') |
        ForEach-Object { $_.Groups[1].Value } | Select-Object -Unique)
    if ($decoders.Count -eq 1) { $decoder = $decoders[0] }
} catch { $issues += "Receiver diagnostics: $($_.Exception.Message)" }
$receiverUsage = Get-ReceiverUsage $Adb $Serial $ReceiverPid
$result = [ordered]@{
    sourceCommit = if ($SourceCommit) { $SourceCommit } else { 'unavailable' }
    startedUtc = $start.UtcDateTime.ToString('o')
    endedUtc = $end.UtcDateTime.ToString('o')
    warmupSeconds = [math]::Round($warmup.Elapsed.TotalSeconds, 3)
    elapsedSeconds = [math]::Round($timer.Elapsed.TotalSeconds, 3)
    androidWindowStartEpoch = $androidStart
    androidWindowEndEpoch = $androidEnd
    requestedProfile = $Profile
    appliedProfile = if ($snapshot) { $snapshot.appliedProfile } else { 'unavailable' }
    videoMetrics = if ($snapshot) { $snapshot.metrics } else { 'unavailable' }
    senderSnapshot = $snapshot
    senderStartSnapshot = $firstSnapshot
    counterDeltaElapsedSeconds = $sampleSeconds
    counterDeltas = $deltas
    pacingBoundaries = if ($FramePacingTrace) { [ordered]@{ start=$pacingStart; end=$pacingEnd } } else { $null }
    receiverVideoDecoder = $decoder
    senderUsage = $senderUsage
    receiverUsageAtEnd = $receiverUsage
    actualDisplayPresentationFps = 'unavailable'
    emulatorCompositorSample = $compositor
    receiverLogWarningOrErrorLines = $warningCount
    issues = $issues
}
Write-TestJson $result (Join-Path $OutputDirectory 'performance.json')
$summary = @(
    "Requested profile $Profile"
    "Applied profile $($result.appliedProfile)"
    "Measurement duration $($result.elapsedSeconds) seconds"
    "Warm-up duration $($result.warmupSeconds) seconds"
    "Source commit $($result.sourceCommit)"
    "Sender CPU % of one logical core $($senderUsage.cpuPercentOneCore)"
    "Sender working set bytes $($senderUsage.workingSetBytes)"
    "Receiver CPU % of one virtual core near end $($receiverUsage.cpuPercentOneCore)"
    "Receiver PSS KiB near end $($receiverUsage.pssKiB)"
    "Receiver video decoder $decoder"
    "Actual display presentation FPS $($result.actualDisplayPresentationFps)"
    "Receiver warning/error lines $($result.receiverLogWarningOrErrorLines)"
)
if ($snapshot) {
    $summary += 'Video rates are an in-window rolling snapshot from Copy diagnostics.'
    $summary += "Snapshot UTC $($snapshot.timestampUtc)"
    $summary += "Active encoder $($snapshot.encoder)"
    $summary += @($snapshot.metrics.GetEnumerator() | ForEach-Object { "$($_.Key) $($_.Value)" })
    $summary += @($snapshot.errors | ForEach-Object { "Sender error $_" })
} else { $summary += 'Video FPS, intervals, dropped frames and active encoder are unavailable.' }
if ($deltas -is [System.Collections.IDictionary]) {
    $summary += "Counter delta duration $sampleSeconds seconds"
    $summary += @($deltas.GetEnumerator() | ForEach-Object { "Delta $($_.Key) $($_.Value)" })
}
$summary + $issues | Set-Content -LiteralPath (Join-Path $OutputDirectory 'performance-summary.txt') -Encoding UTF8
[pscustomobject]$result
