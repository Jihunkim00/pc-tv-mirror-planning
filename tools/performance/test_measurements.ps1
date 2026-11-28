$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/measurements.ps1"

$start = [DateTimeOffset]::Parse('2026-01-01T00:00:00Z')
$end = $start.AddSeconds(30)
$fixture = @'
=== SESSION ===
timestampUtc: 2026-01-01T00:00:20Z
state: streaming
profileRequestedApplied: cinema1080p24 -> compatibility720p30
captureFpsRecent: 58.5
captureIntervalFromSourceP50/P95/maxMs: 16.7 / 17.5 / 35.0
input/outputFps: 24.0 / 23.9
sentVideoFps: 23.8
received/decoderInput/decoderOutputFps: 23.7 / 23.6 / 23.5
codecRenderedFpsRecent: 0
receiverPresentedFpsRecent: 23.2
droppedFrames: 0
encoder: Example Encoder
sessionId: ignored
'@

$sample = Convert-SenderDiagnostics $fixture $start $end 'Cinema1080p24'
if ($sample.appliedProfile -ne 'compatibility720p30') { throw 'The applied profile must preserve fallback.' }
if ($sample.metrics.captureCallbackFps -ne 58.5 -or $sample.metrics.captureIntervalP95Ms -ne 17.5 -or
    $sample.metrics.encodeOutputFps -ne 23.9 -or $sample.metrics.decodeOutputFps -ne 23.5) {
    throw 'Capture, encode and receive/decode measurements were parsed incorrectly.'
}
if ($sample.metrics.renderCallbackFps -ne 'unavailable' -or $sample.metrics.senderDroppedFramesTotal -ne 0) {
    throw 'An unavailable callback rate must stay unavailable, while a measured zero drop count must stay zero.'
}
$malformed = $fixture.Replace('23.7 / 23.6 / 23.5','23.7')
$partial = Convert-SenderDiagnostics $malformed $start $end 'Cinema1080p24'
if ($partial.metrics.decodeOutputFps -ne 'unavailable') { throw 'A missing decode value must stay unavailable.' }
if ((Convert-SenderDiagnostics $fixture $start $start.AddSeconds(10) 'Cinema1080p24') -or
    (Convert-SenderDiagnostics $fixture $start $end '1080p60') -or
    (Convert-SenderDiagnostics ($fixture.Replace('state: streaming','state: failed')) $start $end 'Cinema1080p24')) {
    throw 'An out-of-window, wrong-profile, or failed snapshot must be rejected.'
}
if (($sample | ConvertTo-Json) -match 'sessionId') { throw 'Session identifiers must stay out of results.' }
Write-Output 'Measurement parser tests passed.'
