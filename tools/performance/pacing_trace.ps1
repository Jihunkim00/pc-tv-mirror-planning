function Get-PacingBoundary([string]$Adb, [string]$Serial) {
    $frequency = [Diagnostics.Stopwatch]::Frequency
    $before = [Diagnostics.Stopwatch]::GetTimestamp()
    $uptime = Invoke-TestAdb $Adb $Serial @('shell','cat','/proc/uptime') -TimeoutSeconds 5
    $after = [Diagnostics.Stopwatch]::GetTimestamp()
    if ($uptime.StdOut -notmatch '^(\d+\.\d+)\s+') { throw 'Android uptime is unavailable.' }
    [pscustomobject]@{
        senderUs = [long](($before + ($after - $before) / 2.0) * 1000000 / $frequency)
        receiverUs = [long]([decimal]::Parse($Matches[1], [Globalization.CultureInfo]::InvariantCulture) * 1000000)
        adbRoundTripUs = [long](($after - $before) * 1000000 / $frequency)
    }
}

function Get-PacingDistribution([double[]]$Samples) {
    if (!$Samples.Count) { return 'unavailable' }
    [array]::Sort($Samples)
    $mean = ($Samples | Measure-Object -Average).Average
    $squared = 0.0
    foreach ($sample in $Samples) { $squared += ($sample - $mean) * ($sample - $mean) }
    [ordered]@{
        sampleCount = $Samples.Count
        meanMs = [math]::Round($mean / 1000, 3)
        p50Ms = [math]::Round($Samples[[int][math]::Ceiling($Samples.Count * .50) - 1] / 1000, 3)
        p95Ms = [math]::Round($Samples[[int][math]::Ceiling($Samples.Count * .95) - 1] / 1000, 3)
        p99Ms = [math]::Round($Samples[[int][math]::Ceiling($Samples.Count * .99) - 1] / 1000, 3)
        maxMs = [math]::Round($Samples[-1] / 1000, 3)
        stddevMs = [math]::Round([math]::Sqrt($squared / $Samples.Count) / 1000, 3)
    }
}

function Get-VideoCompositorSample([string]$Adb, [string]$Serial, [string]$OutputDirectory) {
    $layers = Invoke-TestAdb $Adb $Serial @('shell','dumpsys','SurfaceFlinger','--list') -TimeoutSeconds 5
    $videoLayers = @([regex]::Matches($layers.StdOut,
        '(?m)^RequestedLayerState\{([0-9a-f]+ SurfaceView\[\]\(BLAST\)#\d+) parentId=') |
        ForEach-Object { $_.Groups[1].Value })
    if ($videoLayers.Count -ne 1) {
        return [ordered]@{status='unavailable'; reason='The video SurfaceView layer could not be identified uniquely.'}
    }
    $layer = $videoLayers[0]
    $sample = Invoke-TestAdb $Adb $Serial @('shell','dumpsys','SurfaceFlinger','--latency',"'$layer'") -TimeoutSeconds 5
    $sample.StdOut | Set-Content -LiteralPath (Join-Path $OutputDirectory 'surfaceflinger-latency.txt') -Encoding UTF8
    $presentTimes = [Collections.Generic.HashSet[long]]::new()
    $validRows = 0
    foreach ($line in ($sample.StdOut -split '\r?\n')) {
        if ($line -match '^\s*\d+\s+(\d+)\s+\d+\s*$') {
            $actualNs = [long]$Matches[1]
            if ($actualNs -gt 0 -and $actualNs -lt [long]::MaxValue) {
                $validRows++
                [void]$presentTimes.Add($actualNs)
            }
        }
    }
    if ($presentTimes.Count -lt 2) {
        return [ordered]@{status='unavailable'; layer=$layer; reason='The compositor returned fewer than two present timestamps.'}
    }
    $times = [long[]]@($presentTimes)
    [array]::Sort($times)
    $intervals = [double[]]::new($times.Length - 1)
    for ($i = 1; $i -lt $times.Length; $i++) { $intervals[$i - 1] = ($times[$i] - $times[$i - 1]) / 1000.0 }
    $seconds = ($times[-1] - $times[0]) / 1000000000.0
    [ordered]@{
        status = 'available'; layer = $layer; sampleScope = 'recent emulator video layer history'
        validRows = $validRows; uniquePresentTimestamps = $times.Length
        sampleDurationSeconds = [math]::Round($seconds, 3)
        compositorFps = [math]::Round(($times.Length - 1) / $seconds, 3)
        intervals = Get-PacingDistribution $intervals
    }
}

function Measure-PacingTrace {
    param(
        [string]$Path, [long]$StartUs, [long]$EndUs, [double]$TargetIntervalMs,
        [ValidateSet('Sender','Receiver')][string]$Side
    )
    if (!$StartUs -or $EndUs -le $StartUs -or !(Test-Path -LiteralPath $Path -PathType Leaf)) {
        return [ordered]@{status='unavailable'; reason='Trace or local measurement boundary is unavailable.'}
    }
    $rows = @(Import-Csv -LiteralPath $Path)
    if ($rows.Count -lt 2 -or $rows[0].stage -cne 'traceStart' -or $rows[-1].stage -cne 'traceEnd') {
        return [ordered]@{status='unavailable'; reason='The trace did not finish writing.'}
    }
    if ([long]$rows[0].atUs -gt $StartUs -or [long]$rows[-1].atUs -lt $EndUs) {
        return [ordered]@{status='unavailable'; reason='A single session did not cover the full local measurement window.'}
    }
    if ([long]$rows[-1].value -ne 0) {
        return [ordered]@{status='unavailable'; reason='The bounded trace filled up.'; lostTraceEvents=[long]$rows[-1].value}
    }

    $groups = @{}
    foreach ($row in $rows) {
        $timeUs = [long]$row.atUs
        if ($timeUs -lt $StartUs -or $timeUs -ge $EndUs) { continue }
        if (!$groups.ContainsKey($row.stage)) { $groups[$row.stage] = [Collections.Generic.List[object]]::new() }
        $groups[$row.stage].Add($row)
    }
    if ($Side -eq 'Sender') {
        $frameStages = 'wgcArrival','wgcAcquire','wgcLatest','captureAdmission','capture','conversion','encodeInput',
            'encodeOutput','send'
        $countStages = 'cadenceSkip','wgcReplaced','captureHandoffReplacement','captureHandoffDrop',
            'captureReadyQueueOverflow','encoderDrop','sendQueueOverflow','staleSendDrop','gpuPoolDrop'
        $queueStages = 'captureReadyQueue','sendQueue','gpuConversion'
        $latencyStages = [ordered]@{
            wgcSourceToAcquisition = 'wgcLatest'
            captureToConversion = 'conversion'
            gpuSubmitToCompletion = 'gpuConversion'
            gpuFenceWait = 'gpuFenceWait'
            encoderCall = 'encodeCall'
            encodeCompletionToVideoSendStart = 'send'
            videoSocketWrite = 'videoSocketWrite'
        }
    } else {
        $frameStages = 'receive','decodeInput','decodeOutput','surfaceRelease','renderCallback','codecRenderTime'
        $callbackRegistered = @($rows | Where-Object { $_.stage -eq 'codecCallbackRegistered' }).Count -gt 0
        if (!$callbackRegistered) { $frameStages = $frameStages | Where-Object { $_ -notin 'renderCallback','codecRenderTime' } }
        $countStages = 'decodeQueueOverflow','receiverDrop','surfaceReleaseFailure'
        $queueStages = 'decodeQueue'
        $latencyStages = [ordered]@{
            readVideoMessage = 'receive'
            decoderQueueLockWait = 'decodeQueueLock'
            receiveToDecoderInput = 'decodeInput'
            decoderInputToSurfaceRelease = 'surfaceRelease'
            surfaceReleaseCall = 'releaseCall'
            codecRenderToCallbackDispatch = 'renderCallback'
        }
    }
    $seconds = ($EndUs - $StartUs) / 1000000.0
    $frames = [ordered]@{}
    foreach ($stage in $frameStages) {
        $events = $groups[$stage]
        $times = [long[]]@($events | Where-Object { $_ } | ForEach-Object { [long]$_.atUs })
        [array]::Sort($times)
        $intervals = [double[]]::new([math]::Max(0, $times.Length - 1))
        $gaps15 = $gaps2 = 0
        for ($i = 1; $i -lt $times.Length; $i++) {
            $interval = $times[$i] - $times[$i - 1]
            $intervals[$i - 1] = $interval
            if ($TargetIntervalMs -gt 0 -and $stage -notlike 'wgc*') {
                if ($interval -gt $TargetIntervalMs * 1500) { $gaps15++ }
                if ($interval -gt $TargetIntervalMs * 2000) { $gaps2++ }
            }
        }
        $previousPts = $null
        $seenPts = [Collections.Generic.HashSet[long]]::new()
        $ptsIntervals = [Collections.Generic.List[double]]::new()
        $ptsCount = $duplicates = $regressions = 0
        foreach ($event in $events) {
            $pts = [long]$event.ptsUs
            if ($pts -lt 0) { continue }
            if (!$seenPts.Add($pts)) { $duplicates++ }
            if ($null -ne $previousPts) {
                if ($pts -lt $previousPts) { $regressions++ }
                else { $ptsIntervals.Add($pts - $previousPts) }
            }
            $ptsCount++
            $previousPts = $pts
        }
        $hasGapTarget = $TargetIntervalMs -gt 0 -and $stage -notlike 'wgc*'
        $frames[$stage] = [ordered]@{
            frameCount = $times.Length
            fps = [math]::Round($times.Length / $seconds, 3)
            intervals = Get-PacingDistribution $intervals
            tailIdleMs = if ($times.Length) { [math]::Round(($EndUs - $times[-1]) / 1000, 3) } else { 'unavailable' }
            gapsOver1_5x = if ($hasGapTarget -and $intervals.Length) { $gaps15 } else { 'unavailable' }
            gapsOver2x = if ($hasGapTarget -and $intervals.Length) { $gaps2 } else { 'unavailable' }
            ptsIntervals = Get-PacingDistribution $ptsIntervals.ToArray()
            duplicatePts = if ($ptsCount -ge 2) { $duplicates } else { 'unavailable' }
            regressingPts = if ($ptsCount -ge 2) { $regressions } else { 'unavailable' }
        }
    }
    $counts = [ordered]@{}
    foreach ($stage in $countStages) {
        $total = 0L
        foreach ($event in $groups[$stage]) { $total += [math]::Max(1L, [long]$event.value) }
        $counts[$stage] = $total
    }
    $queues = [ordered]@{}
    foreach ($stage in $queueStages) {
        $depths = @($groups[$stage] | Where-Object { $_ -and [int]$_.queueDepth -ge 0 } |
            ForEach-Object { [int]$_.queueDepth })
        $queues[$stage] = if ($depths.Count) { ($depths | Measure-Object -Maximum).Maximum } else { 'unavailable' }
    }
    $latencies = [ordered]@{}
    foreach ($entry in $latencyStages.GetEnumerator()) {
        $timesUs = [double[]]@($groups[$entry.Value] | Where-Object { $_ -and [long]$_.value -ge 0 } |
            ForEach-Object { [double]$_.value })
        $latencies[$entry.Key] = Get-PacingDistribution $timesUs
    }
    $callbackCorrelation = 'unavailable'
    if ($Side -eq 'Receiver' -and $callbackRegistered) {
        $reportedPts = [Collections.Generic.HashSet[long]]::new()
        foreach ($row in $rows) {
            if ($row.stage -eq 'renderCallback' -and [long]$row.ptsUs -ge 0) {
                [void]$reportedPts.Add([long]$row.ptsUs)
            }
        }
        $matched = $eligible = 0
        foreach ($event in $groups.surfaceRelease) {
            $pts = [long]$event.ptsUs
            if ($pts -lt 0) { continue }
            $eligible++
            if ($reportedPts.Contains($pts)) { $matched++ }
        }
        $callbackCorrelation = [ordered]@{
            surfaceReleasesWithPts = $eligible
            matchingCallbackByTraceEnd = $matched
            missingMatchingCallbackByTraceEnd = $eligible - $matched
        }
    }
    [ordered]@{
        status = 'available'; durationSeconds = [math]::Round($seconds, 6)
        stages = $frames; countDeltas = $counts; maxQueueDepthAtEnqueue = $queues
        localLatency = $latencies
        surfaceReleaseCallbackCorrelation = $callbackCorrelation
    }
}
