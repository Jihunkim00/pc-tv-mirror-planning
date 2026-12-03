function Convert-SenderDiagnostics {
    param([string]$Text, [DateTimeOffset]$Start, [DateTimeOffset]$End, [string]$Profile, [ref]$SessionIdentity)
    if ($Text -notmatch '(?m)^=== SESSION ===\r?$') { return }
    $fields = @{}
    foreach ($line in ($Text -split '\r?\n')) {
        if ($line -match '^([^:]+):\s*(.*)$') { $fields[$Matches[1]] = $Matches[2].Trim() }
    }
    $when = [DateTimeOffset]::MinValue
    if (![DateTimeOffset]::TryParse($fields.timestampUtc, [ref]$when) -or $when -lt $Start -or $when -gt $End) { return }
    if ($fields.state -ne 'streaming' -or $fields.profileRequestedApplied -notmatch '^(\w+)\s*->\s*(\w+)$' -or
        $Matches[1] -ine $Profile) { return }
    $applied = $Matches[2]
    if ($SessionIdentity) { $SessionIdentity.Value = $fields.sessionId }
    $encode = $fields['input/outputFps'] -split '\s*/\s*'
    $receive = $fields['received/decoderInput/decoderOutputFps'] -split '\s*/\s*'
    $captureIntervals = $fields['captureIntervalFromSourceP50/P95/maxMs'] -split '\s*/\s*'
    $captureP95 = if ($captureIntervals.Count -eq 3) { $captureIntervals[1] }
    $captureP50 = if ($captureIntervals.Count -eq 3) { $captureIntervals[0] }
    $captureMax = if ($captureIntervals.Count -eq 3) { $captureIntervals[2] }
    $rawWgc = $fields['Raw WGC p50/p95'] -split '\s*/\s*'
    $released = $fields['decoderOutputReleased total/immediate/scheduled'] -split '\s*/\s*'
    $worker = $fields['Worker accepted/processed/replaced/dropped'] -split '\s*/\s*'
    $backpressure = $fields['backpressure/notAccepting'] -split '\s*/\s*'
    $keyframe = $fields['keyframes/sinceLast/lastPtsUs/lastBytes'] -split '\s*/\s*'
    $gop = $fields['keyframeIntervalFrames/lastIntervalFramesMs'] -split '\s*/\s*'
    $videoBytes = $fields['encoded/transported AU bytes'] -split '\s*/\s*'
    $encodeLatency = $fields['hardwareEncodeP50/P95/P99Ms'] -split '\s*/\s*'
    $map = [ordered]@{
        encodeInputFps = if ($encode.Count -eq 2) { $encode[0] } else { $null }
        hardwareEncodeP50Ms = if ($encodeLatency.Count -eq 3) { $encodeLatency[0] } else { $null }
        hardwareEncodeP95Ms = if ($encodeLatency.Count -eq 3) { $encodeLatency[1] } else { $null }
        hardwareEncodeP99Ms = if ($encodeLatency.Count -eq 3) { $encodeLatency[2] } else { $null }
        captureCallbackFps = $fields.captureFpsRecent
        encodeOutputFps = if ($encode.Count -eq 2) { $encode[1] } else { $null }
        sendVideoFps = $fields.sentVideoFps
        receiveAccessUnitFps = if ($receive.Count -eq 3) { $receive[0] } else { $null }
        decodeInputFps = if ($receive.Count -eq 3) { $receive[1] } else { $null }
        decodeOutputFps = if ($receive.Count -eq 3) { $receive[2] } else { $null }
        renderCallbackFps = $fields.codecRenderedFpsRecent
        renderCallbackCount = $fields.onFrameRenderedCallbackCount
        captureIntervalP95Ms = $captureP95
        captureIntervalP50Ms = $captureP50
        captureIntervalMaxMs = $captureMax
        rawWgcIntervalP50Ms = if ($rawWgc.Count -eq 2) { $rawWgc[0] } else { $null }
        rawWgcIntervalP95Ms = if ($rawWgc.Count -eq 2) { $rawWgc[1] } else { $null }
        sendIntervalP95Ms = $fields.sendIntervalP95Ms
        receiverPtsIntervalP50Ms = $fields.receiverPtsIntervalP50Ms
        targetFrameIntervalMs = $fields.targetFrameIntervalMs
        senderGeneratedPtsUs = $fields.senderGeneratedPtsUs
        gpuConversionAverageMs = $fields.gpuConversionAverageMs
        gpuFenceWaitAverageMs = $fields.gpuFenceWaitAverageMs
        gpuPoolPeak = $fields.gpuPoolPeak
        gpuPoolPayloadBytes = $fields.gpuPoolPayloadBytes
        targetBitrateKbps = $fields.bitrateKbps
        keyframeIntervalFrames = if ($gop.Count -eq 3) { $gop[0] } else { $null }
        lastKeyframePtsUs = if ($keyframe.Count -eq 4) { $keyframe[2] } else { $null }
    }
    $counters = [ordered]@{
        senderDroppedFramesTotal = $fields.droppedFrames
        cadenceSkipped = $fields.cadenceSkippedFrames
        captureReplaced = $fields.replacedFrames
        workerReplaced = if ($worker.Count -eq 4) { $worker[2] } else { $null }
        workerDropped = if ($worker.Count -eq 4) { $worker[3] } else { $null }
        encoderBackpressure = if ($backpressure.Count -eq 2) { $backpressure[0] } else { $null }
        encoderNotAccepting = if ($backpressure.Count -eq 2) { $backpressure[1] } else { $null }
        surfaceReleased = if ($released.Count -eq 3) { $released[0] } else { $null }
        surfaceReleasedImmediate = if ($released.Count -eq 3) { $released[1] } else { $null }
        surfaceReleasedScheduled = if ($released.Count -eq 3) { $released[2] } else { $null }
        renderCallbacks = $fields.onFrameRenderedCallbackCount
        receiverPtsRegressions = $fields.receiverPtsRegressionCount
        hardwarePendingFrames = $fields.hardwarePendingFrames
        dxgiInputsAccepted = $fields.dxgiInputsAccepted
        uncompressedReadbacks = $fields.uncompressedReadbacks
        cpuColorConversions = $fields.cpuColorConversions
        cpuBgraCopies = $fields.cpuBgraCopies
        cpuNv12SampleCopies = $fields.cpuNv12SampleCopies
        gpuCopyResourceCalls = $fields.gpuCopyResourceCalls
        gpuColorConversions = $fields.gpuColorConversions
        gpuPoolDrops = $fields.gpuPoolDrops
        encodedVideoBytes = if ($videoBytes.Count -eq 2) { $videoBytes[0] } else { $null }
        transportedVideoBytes = if ($videoBytes.Count -eq 2) { $videoBytes[1] } else { $null }
    }
    foreach ($key in @($map.Keys)) {
        $value = 0.0
        if ([double]::TryParse($map[$key], [Globalization.NumberStyles]::AllowDecimalPoint,
            [Globalization.CultureInfo]::InvariantCulture, [ref]$value) -and
            $value -gt 0) { $map[$key] = $value }
        else { $map[$key] = 'unavailable' }
    }
    foreach ($key in @($counters.Keys)) {
        $value = 0L
        if ([long]::TryParse($counters[$key], [ref]$value) -and $value -ge 0) { $counters[$key] = $value }
        else { $counters[$key] = 'unavailable' }
    }
    $map.senderDroppedFramesTotal = $counters.senderDroppedFramesTotal
    [pscustomobject]@{
        timestampUtc = $when.UtcDateTime.ToString('o')
        appliedProfile = $applied
        metrics = $map
        counters = $counters
        sourceDisplay = $fields.selectedDisplay
        sourceDeviceName = $fields.deviceName
        receiverRenderMode = $fields.receiverRenderMode
        encoder = if ($fields.encoder) { $fields.encoder } else { 'unavailable' }
        requestedEncoderMode = $fields.requestedEncoderMode
        effectiveEncoderMode = $fields.effectiveEncoderMode
        requestedEncoderInputMode = $fields.requestedEncoderInputMode
        effectiveEncoderInputMode = $fields.effectiveEncoderInputMode
        encoderInputFallbackReason = $fields.encoderInputFallbackReason
        colorConversionBackend = $fields.colorConversionBackend
        captureAdapterLuid = $fields.captureAdapterLuid
        gpuBackedSamples = if ($fields.gpuBackedSamples -in 'true','false') { $fields.gpuBackedSamples -eq 'true' } else { 'unavailable' }
        encoderFallbackReason = $fields.encoderFallbackReason
        encoderAdapter = $fields.encoderAdapter
        encoderClsid = $fields.encoderClsid
        encoderVerifiedOptions = $fields.encoderVerifiedOptions
        hardwareEncoderActive = if ($fields.hardwareActive -in 'true','false') { $fields.hardwareActive -eq 'true' } else { 'unavailable' }
        errors = @($fields.lastEncodeError,$fields.lastSendError,$fields.lastSocketError,$fields.errorCode |
            Where-Object { $_ -and $_ -ne 'unavailable' } | Select-Object -Unique)
    }
}

function Compare-SessionCounters($First, $Last) {
    $delta = [ordered]@{}
    foreach ($key in $Last.counters.Keys) {
        $a = $First.counters[$key]
        $b = $Last.counters[$key]
        $delta[$key] = if ($a -is [long] -and $b -is [long] -and $b -ge $a) { $b - $a } else { 'unavailable' }
    }
    $delta
}

function Get-SenderUsage($Process) {
    try {
        $Process.Refresh()
        if (!$Process.HasExited) {
            return [pscustomobject]@{ CpuSeconds = $Process.TotalProcessorTime.TotalSeconds
                WorkingSetBytes = $Process.WorkingSet64; SampleUtc = [DateTimeOffset]::UtcNow }
        }
    } catch { Write-Verbose $_.Exception.Message }
}

function Get-ReceiverUsage([string]$Adb, [string]$Serial, [string]$ReceiverPid) {
    $usage = [ordered]@{ cpuPercentOneCore = 'unavailable'; pssKiB = 'unavailable' }
    if ($ReceiverPid) {
        $top = Invoke-TestAdb $Adb $Serial @('shell','top','-b','-n','2','-d','1','-p',$ReceiverPid) -AllowFailure
        $rows = @($top.StdOut -split '\r?\n' | Where-Object { $_ -match "^\s*$ReceiverPid\s+" })
        if ($rows.Count -eq 2) {
            $columns = $rows[-1].Trim() -split '\s+'
            if ($columns.Count -ge 10 -and $columns[8] -match '^\d+(\.\d+)?$') {
                $usage.cpuPercentOneCore = [double]::Parse($columns[8], [Globalization.CultureInfo]::InvariantCulture)
            }
        }
        $memory = Invoke-TestAdb $Adb $Serial @('shell','dumpsys','meminfo',$ReceiverPid) -AllowFailure
        if ($memory.StdOut -match 'TOTAL PSS:\s+(\d+)') { $usage.pssKiB = [long]$Matches[1] }
    }
    $usage
}
