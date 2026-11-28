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
    [switch]$ReadSenderClipboard,
    [string]$SenderDiagnosticsFile
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/local_test.ps1"
. "$PSScriptRoot/measurements.ps1"
$null = New-Item -ItemType Directory -Path $OutputDirectory -Force
$androidStart = Get-AndroidLogStart $Adb $Serial
$start = [DateTimeOffset]::UtcNow
$before = Get-SenderUsage $Sender
$timer = [Diagnostics.Stopwatch]::StartNew()
Write-Host "Measuring for $DurationSeconds seconds. Keep the moving pattern visible and leave mirroring active."
$leadSeconds = [Math]::Min(10, [Math]::Floor($DurationSeconds / 2))
Start-Sleep -Seconds ($DurationSeconds - $leadSeconds)
if ($ReadSenderClipboard -or $SenderDiagnosticsFile) {
    Write-Host 'Use Copy diagnostics in the Sender now. If using a file, save the copied text to that file.'
}
Start-Sleep -Seconds $leadSeconds
$after = Get-SenderUsage $Sender
$end = [DateTimeOffset]::UtcNow
$timer.Stop()
$issues = @()
$snapshot = $null
try {
    $text = if ($SenderDiagnosticsFile) {
        Get-Content -LiteralPath $SenderDiagnosticsFile -Raw
    } elseif ($ReadSenderClipboard) { Get-Clipboard -Raw }
    $snapshot = Convert-SenderDiagnostics -Text $text -Start $start -End $end -Profile $Profile
    if (!$snapshot) { $issues += 'No in-window Sender diagnostic snapshot confirmed the requested profile and streaming state.' }
} catch { $issues += "Sender diagnostics: $($_.Exception.Message)" }
$senderUsage = [ordered]@{ cpuPercentOneCore = 'unavailable'; workingSetBytes = 'unavailable' }
if ($after) { $senderUsage.workingSetBytes = $after.WorkingSetBytes }
if ($before -and $after) {
    $seconds = ($after.SampleUtc - $before.SampleUtc).TotalSeconds
    if ($seconds -gt 0 -and $after.CpuSeconds -ge $before.CpuSeconds) {
        $senderUsage.cpuPercentOneCore = [math]::Round(100 * ($after.CpuSeconds - $before.CpuSeconds) / $seconds, 2)
    }
}
$receiverUsage = Get-ReceiverUsage $Adb $Serial $ReceiverPid
$warningCount = 'unavailable'
$decoder = 'unavailable'
try {
    $log = Get-ReceiverLog $Adb $Serial $androidStart $ReceiverPid
    $warningLines = @($log.StdOut -split '\r?\n' | Where-Object { $_ -match '\s[WEF]\s+(?:PC_TV_MIRROR|CCodec|ACodec|AndroidRuntime)\s*:' })
    $warningCount = $warningLines.Count
    $warningLines | Set-Content -LiteralPath (Join-Path $OutputDirectory 'measurement-warnings.log') -Encoding UTF8
    $streamLog = if ($StreamLogStart) { Get-ReceiverLog $Adb $Serial $StreamLogStart $ReceiverPid } else { $log }
    $decoders = @([regex]::Matches($streamLog.StdOut, '(?i)\b((?:c2|OMX)\.[\w.]+\.(?:avc|h264)\.decoder)\b') |
        ForEach-Object { $_.Groups[1].Value } | Select-Object -Unique)
    if ($decoders.Count -eq 1) { $decoder = $decoders[0] }
} catch { $issues += "Receiver diagnostics: $($_.Exception.Message)" }
$result = [ordered]@{
    startedUtc = $start.UtcDateTime.ToString('o')
    endedUtc = $end.UtcDateTime.ToString('o')
    elapsedSeconds = [math]::Round($timer.Elapsed.TotalSeconds, 3)
    requestedProfile = $Profile
    appliedProfile = if ($snapshot) { $snapshot.appliedProfile } else { 'unavailable' }
    videoMetrics = if ($snapshot) { $snapshot.metrics } else { 'unavailable' }
    senderSnapshot = $snapshot
    receiverVideoDecoder = $decoder
    senderUsage = $senderUsage
    receiverUsageAtEnd = $receiverUsage
    actualDisplayPresentationFps = 'unavailable'
    receiverLogWarningOrErrorLines = $warningCount
    issues = $issues
}
Write-TestJson $result (Join-Path $OutputDirectory 'performance.json')
$summary = @(
    "Requested profile $Profile"
    "Applied profile $($result.appliedProfile)"
    "Measurement duration $($result.elapsedSeconds) seconds"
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
$summary + $issues | Set-Content -LiteralPath (Join-Path $OutputDirectory 'performance-summary.txt') -Encoding UTF8
[pscustomobject]$result
