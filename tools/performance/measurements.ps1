function Convert-SenderDiagnostics {
    param([string]$Text, [DateTimeOffset]$Start, [DateTimeOffset]$End, [string]$Profile)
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
    $encode = $fields['input/outputFps'] -split '\s*/\s*'
    $receive = $fields['received/decoderInput/decoderOutputFps'] -split '\s*/\s*'
    $captureIntervals = $fields['captureIntervalFromSourceP50/P95/maxMs'] -split '\s*/\s*'
    $captureP95 = if ($captureIntervals.Count -eq 3) { $captureIntervals[1] }
    $map = [ordered]@{
        captureCallbackFps = $fields.captureFpsRecent
        encodeOutputFps = if ($encode.Count -eq 2) { $encode[1] } else { $null }
        sendVideoFps = $fields.sentVideoFps
        receiveAccessUnitFps = if ($receive.Count -eq 3) { $receive[0] } else { $null }
        decodeOutputFps = if ($receive.Count -eq 3) { $receive[2] } else { $null }
        renderCallbackFps = $fields.codecRenderedFpsRecent
        renderCallbackCount = $fields.onFrameRenderedCallbackCount
        captureIntervalP95Ms = $captureP95
        sendIntervalP95Ms = $fields.sendIntervalP95Ms
        receiverPtsIntervalP50Ms = $fields.receiverPtsIntervalP50Ms
        senderDroppedFramesTotal = $fields.droppedFrames
    }
    foreach ($key in @($map.Keys)) {
        $value = 0.0
        if ([double]::TryParse($map[$key], [Globalization.NumberStyles]::AllowDecimalPoint,
            [Globalization.CultureInfo]::InvariantCulture, [ref]$value) -and
            ($value -gt 0 -or $key -eq 'senderDroppedFramesTotal')) { $map[$key] = $value }
        else { $map[$key] = 'unavailable' }
    }
    [pscustomobject]@{
        timestampUtc = $when.UtcDateTime.ToString('o')
        appliedProfile = $applied
        metrics = $map
        encoder = if ($fields.encoder) { $fields.encoder } else { 'unavailable' }
        hardwareEncoderActive = if ($fields.hardwareActive -in 'true','false') { $fields.hardwareActive -eq 'true' } else { 'unavailable' }
        errors = @($fields.lastEncodeError,$fields.lastSendError,$fields.lastSocketError,$fields.errorCode |
            Where-Object { $_ -and $_ -ne 'unavailable' } | Select-Object -Unique)
    }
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
