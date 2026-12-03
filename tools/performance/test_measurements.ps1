$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/measurements.ps1"
. "$PSScriptRoot/pacing_trace.ps1"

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
cadenceSkippedFrames: 0
replacedFrames: 9
decoderOutputReleased total/immediate/scheduled: 4 / 4 / 0
encoder: Example Encoder
requestedEncoderMode: auto
effectiveEncoderMode: hardware
requestedEncoderInputMode: gpu_required
effectiveEncoderInputMode: gpu
gpuBackedSamples: true
dxgiInputsAccepted: 24
uncompressedReadbacks: 0
cpuColorConversions: 0
gpuPoolPeak: 4
gpuFenceWaitAverageMs: 0.235
bitrateKbps: 8000
keyframeIntervalFrames/lastIntervalFramesMs: 24 / 24 / 1000
encoded/transported AU bytes: 393795 / 393795
encoderAdapter: Example Adapter
encoderClsid: {01234567-89AB-CDEF-0123-456789ABCDEF}
encoderVerifiedOptions: requested GOP, CBR
encoderFallbackReason: unavailable
hardwareActive: true
hardwarePendingFrames: 0
hardwareEncodeP50/P95/P99Ms: 2.0 / 3.0 / 5.0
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
if ($sample.requestedEncoderMode -ne 'auto' -or $sample.effectiveEncoderMode -ne 'hardware' -or
    $sample.encoderAdapter -ne 'Example Adapter' -or $sample.hardwareEncoderActive -ne $true -or
    $sample.counters.hardwarePendingFrames -ne 0 -or $sample.metrics.encodeInputFps -ne 24.0 -or
    $sample.metrics.hardwareEncodeP50Ms -ne 2.0 -or $sample.metrics.hardwareEncodeP95Ms -ne 3.0 -or
    $sample.metrics.hardwareEncodeP99Ms -ne 5.0) {
    throw 'Encoder mode, hardware identity, queue depth, or latency was parsed incorrectly.'
}
if ($sample.requestedEncoderInputMode -ne 'gpu_required' -or
    $sample.effectiveEncoderInputMode -ne 'gpu' -or $sample.gpuBackedSamples -ne $true -or
    $sample.counters.dxgiInputsAccepted -ne 24 -or $sample.counters.uncompressedReadbacks -ne 0 -or
    $sample.counters.cpuColorConversions -ne 0 -or $sample.metrics.gpuPoolPeak -ne 4 -or
    $sample.metrics.gpuFenceWaitAverageMs -ne 0.235 -or
    $sample.metrics.targetBitrateKbps -ne 8000 -or $sample.metrics.keyframeIntervalFrames -ne 24 -or
    $sample.counters.encodedVideoBytes -ne 393795 -or $sample.counters.transportedVideoBytes -ne 393795) {
    throw 'GPU pipeline mode, counters or latency were parsed incorrectly.'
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
$session = $null
$first = Convert-SenderDiagnostics $fixture $start $end 'Cinema1080p24' ([ref]$session)
$second = Convert-SenderDiagnostics ($fixture.Replace('droppedFrames: 0','droppedFrames: 40').Replace('cadenceSkippedFrames: 0','cadenceSkippedFrames: 32').Replace('replacedFrames: 9','replacedFrames: 2')) $start $end 'Cinema1080p24'
$delta = Compare-SessionCounters $first $second
if ($session -ne 'ignored' -or $delta.senderDroppedFramesTotal -ne 40 -or $delta.cadenceSkipped -ne 32 -or
    $delta.captureReplaced -ne 'unavailable' -or $delta.encoderBackpressure -ne 'unavailable' -or
    $delta.surfaceReleasedScheduled -ne 0) { throw 'Counter deltas must preserve zeros and reject missing or reset counters.' }

$trace = @'
stage,atUs,ptsUs,queueDepth,value
traceStart,100000,-1,-1,-1
capture,199999,17,-1,-1
capture,200000,0,-1,-1
capture,240000,40000,-1,-1
capture,310000,40000,-1,-1
capture,403000,30000,-1,-1
capture,500000,29000,-1,-1
send,222500,0,-1,2000
sendQueue,220500,-1,2,-1
sendQueueOverflow,220500,-1,-1,3
cadenceSkip,310000,-1,-1,-1
traceEnd,510000,-1,-1,0
'@
$file = New-TemporaryFile
try {
    Set-Content -LiteralPath $file.FullName -Value $trace
    $pacing = Measure-PacingTrace $file.FullName 200000 500000 (1000 / 24) Sender
    $capture = $pacing.stages.capture
    if ($pacing.status -ne 'available' -or $capture.frameCount -ne 4 -or $capture.fps -ne 13.333 -or
        $capture.intervals.p50Ms -ne 70 -or $capture.intervals.p95Ms -ne 93 -or $capture.intervals.p99Ms -ne 93 -or
        $capture.intervals.stddevMs -ne 21.7 -or $capture.gapsOver1_5x -ne 2 -or $capture.gapsOver2x -ne 1 -or
        $capture.duplicatePts -ne 1 -or $capture.regressingPts -ne 1) {
        throw 'The pacing window, interval distributions, gap counts or PTS counters are incorrect.'
    }
    if ($pacing.countDeltas.cadenceSkip -ne 1 -or $pacing.countDeltas.sendQueueOverflow -ne 3 -or
        $pacing.countDeltas.encoderDrop -ne 0 -or $pacing.maxQueueDepthAtEnqueue.sendQueue -ne 2 -or
        $pacing.localLatency.encodeCompletionToVideoSendStart.p50Ms -ne 2 -or
        $pacing.stages.encodeOutput.frameCount -ne 0 -or $pacing.stages.encodeOutput.intervals -ne 'unavailable') {
        throw 'Queue, loss, latency, and missing observations must be distinguished.'
    }
    if ((Measure-PacingTrace $file.FullName 1 500000 41.67 Sender).status -ne 'unavailable') {
        throw 'A trace from a session that covers only part of the window cannot supply synchronized counts.'
    }
    Set-Content -LiteralPath $file.FullName -Value ($trace.Replace('510000,-1,-1,0','510000,-1,-1,1'))
    if ((Measure-PacingTrace $file.FullName 200000 500000 41.67 Sender).status -ne 'unavailable') {
        throw 'A full trace buffer must be reported as unavailable.'
    }
    $receiverTrace = @'
stage,atUs,ptsUs,queueDepth,value
traceStart,100000,-1,-1,-1
codecCallbackRegistered,190000,-1,-1,-1
surfaceRelease,220000,10000,-1,7500
surfaceRelease,260000,50000,-1,8200
renderCallback,509000,10000,-1,300000
traceEnd,520000,-1,-1,0
'@
    Set-Content -LiteralPath $file.FullName -Value $receiverTrace
    $receiver = Measure-PacingTrace $file.FullName 200000 500000 41.67 Receiver
    if ($receiver.stages.renderCallback.frameCount -ne 0 -or
        $receiver.surfaceReleaseCallbackCorrelation.matchingCallbackByTraceEnd -ne 1 -or
        $receiver.surfaceReleaseCallbackCorrelation.missingMatchingCallbackByTraceEnd -ne 1 -or
        $receiver.localLatency.decoderInputToSurfaceRelease.p95Ms -ne 8.2) {
        throw 'Delayed callbacks must be distinguished from in-window callbacks and missing observations.'
    }
    Set-Content -LiteralPath $file.FullName -Value ($receiverTrace -replace '(?m)^codecCallbackRegistered.*\r?\n', '')
    $receiver = Measure-PacingTrace $file.FullName 200000 500000 41.67 Receiver
    if ($receiver.stages.Contains('renderCallback') -or $receiver.surfaceReleaseCallbackCorrelation -ne 'unavailable') {
        throw 'An unsupported render callback must stay unavailable.'
    }
} finally {
    Remove-Item -LiteralPath $file.FullName
}
Write-Output 'Measurement parser tests passed.'
