[CmdletBinding()]
param(
    [ValidateSet('Launch','Stream','Performance')][string]$Mode = 'Stream',
    [ValidatePattern('^[\w.-]+$')][string]$AvdName = 'Television_1080p',
    [ValidatePattern('^emulator-\d+$')][string]$Serial,
    [string]$ProjectRoot,
    [string]$SdkRoot,
    [string]$Profile = 'Cinema1080p24',
    [ValidateRange(15,900)][int]$BootTimeoutSeconds = 180,
    [ValidateRange(4096,1073741824)][long]$EmulatorLogBudgetBytes = 100000000,
    [ValidateRange(10,600)][int]$StreamTimeoutSeconds = 90,
    [ValidateRange(5,600)][int]$DurationSeconds = 30,
    [ValidateRange(0,300)][int]$WarmupSeconds = 0,
    [switch]$BoundaryDiagnostics,
    [switch]$FramePacingTrace,
    [ValidatePattern('^[0-9a-fA-F]{40}$')][string]$SourceCommit,
    [ValidateRange(30,3600)][int]$BuildTimeoutSeconds = 900,
    [ValidateRange(0,16)][int]$PatternScreenIndex = 0,
    [switch]$FullscreenPattern,
    [switch]$SkipPattern,
    [switch]$ReadSenderClipboard,
    [string]$SenderDiagnosticsFile,
    [switch]$SkipBuild,
    [string]$SenderExecutablePath,
    [string]$ReceiverApkPath,
    [ValidateSet('software','auto','hardware_required')][string]$EncoderMode,
    [ValidateSet('cpu','gpu_auto','gpu_required')][string]$EncoderInputMode,
    [switch]$RefreshDependencies,
    [switch]$LegacyCoroutineToolset,
    [ValidateSet('Auto','Direct','AdbForward')][string]$Network = 'Auto',
    [ValidateRange(1,65535)][int]$AdbForwardPort,
    [ValidateSet('DPAD_UP','DPAD_DOWN','DPAD_LEFT','DPAD_RIGHT','DPAD_CENTER','ENTER','BACK','MENU','MEDIA_PLAY_PAUSE')]
    [string[]]$RemoteKeys
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/local_test.ps1"
. "$PSScriptRoot/emulator_test_process.ps1"
. "$PSScriptRoot/pacing_trace.ps1"
if (!$ProjectRoot) { $ProjectRoot = $LocalProjectRoot }
$directory = New-TestArtifactDirectory
$CommandJournal = Join-Path $directory 'commands.jsonl'
Write-Host "Artifacts are saved in $directory"
$result = [ordered]@{ startedUtc = [DateTime]::UtcNow.ToString('o'); mode = $Mode; profileRequested = $Profile
    sourceCommit = if ($SourceCommit) { $SourceCommit } else { 'unavailable' }
    sourceRoot = $ProjectRoot; buildMode = 'release'; reusedBuildArtifacts = [bool]$SkipBuild
    legacyCoroutineToolset = [bool]$LegacyCoroutineToolset; status = 'failed'; receiver = $null; sender = $null
    network = $null; streamEvidence = $null; performance = $null; issues = @() }
$device = $null
$sender = $null
$pattern = $null
$forwardPort = $null
$logStart = $null
$receiverPid = $null
$failure = $null
$pacingTraceId = if ($FramePacingTrace) { [guid]::NewGuid().ToString('N') }
$senderTrace = Join-Path $directory 'sender-pacing.csv'
$receiverTrace = Join-Path $directory 'receiver-pacing.csv'
try {
    $project = Get-TestProject $ProjectRoot
    if (($SenderExecutablePath -or $ReceiverApkPath) -and !$SkipBuild) {
        throw 'Binary path overrides require -SkipBuild.'
    }
    if ($BoundaryDiagnostics -and (!$ReadSenderClipboard -and !$SenderDiagnosticsFile -or $DurationSeconds -lt 10)) {
        throw 'Boundary diagnostics require a diagnostics source and at least 10 seconds of measurement.'
    }
    if ($FramePacingTrace -and $Mode -ne 'Performance') { throw 'A pacing trace requires Performance mode.' }
    if ($SourceCommit -and (Test-Path -LiteralPath (Join-Path $project.Root '.git'))) {
        $head = Invoke-TestTool -File (Resolve-TestTool git) -Arguments @('rev-parse','HEAD') -WorkingDirectory $project.Root
        if ($head.StdOut -ne $SourceCommit) { throw "Project HEAD $($head.StdOut) differs from SourceCommit $SourceCommit." }
    }
    $result.sourceRoot = $project.Root
    if ($Mode -ne 'Launch' -and $project.Profiles -notcontains $Profile) {
        throw "Profile $Profile is unavailable in $($project.Root). Available profiles: $($project.Profiles -join ', ')."
    }
    $result.sourceDefaultProfile = $project.DefaultProfile
    $sdk = Get-AndroidSdk $project.Root $SdkRoot
    Assert-InteractiveDesktop
    $emulatorOptions = @{ AvdName = $AvdName; BootTimeoutSeconds = $BootTimeoutSeconds
        SdkRoot = $sdk.Root; ProjectRoot = $project.Root; LogDirectory = $directory
        EmulatorLogBudgetBytes = $EmulatorLogBudgetBytes }
    if ($Serial) { $emulatorOptions.Serial = $Serial }
    $device = & "$PSScriptRoot/start_emulator.ps1" @emulatorOptions
    $result.device = $device | Select-Object -Property * -ExcludeProperty EmulatorProcess
    $build = @{ SenderExe = $SenderExecutablePath; ReceiverApk = $ReceiverApkPath }
    if (!$SkipBuild) {
        $buildOptions = @{ ProjectRoot = $project.Root; AndroidTarget = $device.BuildTarget
            BuildTimeoutSeconds = $BuildTimeoutSeconds; RefreshDependencies = $RefreshDependencies
            LegacyCoroutineToolset = $LegacyCoroutineToolset; OutputDirectory = $directory }
        $build = & "$PSScriptRoot/build_apps.ps1" @buildOptions
    }
    $serial = $device.Serial
    $logStart = Get-AndroidLogStart $sdk.Adb $serial
    $receiverOptions = @{ ProjectRoot = $project.Root; Serial = $serial; AvdName = $AvdName
        SdkRoot = $sdk.Root; ApkPath = $build.ReceiverApk }
    if ($RemoteKeys) { $receiverOptions.RemoteKeys = $RemoteKeys }
    if ($FramePacingTrace) { $receiverOptions.PacingTraceId = $pacingTraceId }
    $result.receiver = & "$PSScriptRoot/install_receiver.ps1" @receiverOptions
    $receiverPid = Get-ReceiverPid $sdk.Adb $serial $project.ApplicationId
    $senderOptions = @{ ProjectRoot = $project.Root; ExecutablePath = $build.SenderExe
        SettingsDirectory = (Join-Path $directory 'sender-settings') }
    if ($EncoderMode) { $senderOptions.EncoderMode = $EncoderMode }
    if ($EncoderInputMode) { $senderOptions.EncoderInputMode = $EncoderInputMode }
    if ($FramePacingTrace) { $senderOptions.PacingTracePath = $senderTrace }
    $sender = & "$PSScriptRoot/start_sender.ps1" @senderOptions
    $result.sender = [ordered]@{ pid = $sender.ProcessId; executable = $sender.Executable; reused = $sender.Reused }
    if ($Mode -eq 'Launch') {
        $result.status = 'apps_launched'
        if ($device.EmulatorProcess) {
            Write-Host 'Close the test emulator or press Ctrl+C here to end this launch session.'
            while (!$device.EmulatorProcess.HasExited) {
                $device.EmulatorProcess.CheckWriters()
                Start-Sleep -Milliseconds 500
            }
            $device.EmulatorProcess.CheckWriters()
            if ($device.EmulatorProcess.ExitCode -ne 0) {
                throw "Emulator launcher exited with code $($device.EmulatorProcess.ExitCode)."
            }
        }
    } else {
        $deadline = [DateTime]::UtcNow.AddSeconds(15)
        do {
            $sockets = Invoke-TestAdb $sdk.Adb $serial @('shell','ss','-ltn') -AllowFailure -TimeoutSeconds 5
            $listening = $sockets.StdOut -match "(?m)^LISTEN\s+\d+\s+\d+\s+\S+:$($project.Port)\s+"
            if (!$listening) { Start-Sleep -Milliseconds 500 }
        } until ($listening -or [DateTime]::UtcNow -ge $deadline)
        if (!$listening) { throw "No guest TCP listener was observed on receiver port $($project.Port)." }
        $interfaces = (Invoke-TestAdb $sdk.Adb $serial @('shell','ip','-o','-4','addr','show','scope','global')).StdOut
        $addresses = @([regex]::Matches($interfaces, '\binet (\d+\.\d+\.\d+\.\d+)/') | ForEach-Object { $_.Groups[1].Value })
        $directAddress = $null
        $directProbes = [ordered]@{}
        if ($Network -ne 'AdbForward') {
            foreach ($address in $addresses) {
                $directProbes[$address] = Test-LocalTcp $address $project.Port
                if ($directProbes[$address]) { $directAddress = $address; break }
            }
        }
        $result.network = [ordered]@{ receiverTcpPort = $project.Port; guestListening = $listening
            guestAddresses = $addresses; directTcpProbes = $directProbes; transport = 'unavailable'
            senderAddress = 'unavailable'; senderPort = 'unavailable' }
        if ($directAddress) {
            $result.network.transport = 'direct'
            $result.network.senderAddress = $directAddress
            $result.network.senderPort = $project.Port
        } elseif ($Network -eq 'Direct') {
            throw 'Direct Windows-to-guest TCP connectivity failed.'
        } else {
            $mapping = Invoke-TestAdb $sdk.Adb $serial @('forward','--no-rebind',"tcp:$AdbForwardPort","tcp:$($project.Port)")
            if ($AdbForwardPort) {
                $forwardPort = $AdbForwardPort
            } else {
                if ($mapping.StdOut.Trim() -notmatch '^\d+$') { throw "ADB did not report an allocated host port: $($mapping.StdOut)" }
                $forwardPort = [int]$mapping.StdOut.Trim()
            }
            $result.network.transport = 'adb_forward'
            $result.network.senderAddress = [Net.IPAddress]::Loopback.ToString()
            $result.network.senderPort = $forwardPort
            $result.network.hostListenerReachable = Test-LocalTcp $result.network.senderAddress $forwardPort
            if (!$result.network.hostListenerReachable) { throw "The ADB forwarded TCP port $forwardPort was not reachable from Windows." }
        }
        if ($Mode -eq 'Performance' -and !$SkipPattern) {
            $powershell = Resolve-TestTool powershell.exe
            $patternArgs = @('-NoProfile','-STA','-File',"$PSScriptRoot/show_test_pattern.ps1",'-ScreenIndex',
                "$PatternScreenIndex",'-MaximumSeconds',($StreamTimeoutSeconds + $WarmupSeconds + $DurationSeconds + 25))
            if ($FullscreenPattern) { $patternArgs += '-FullScreen' }
            $patternInfo = New-Object Diagnostics.ProcessStartInfo
            $patternInfo.FileName = $powershell
            $patternInfo.Arguments = ($patternArgs | ForEach-Object { ConvertTo-NativeArgument $_ }) -join ' '
            $patternInfo.UseShellExecute = $false
            $patternInfo.CreateNoWindow = $true
            $pattern = [Diagnostics.Process]::Start($patternInfo)
        }
        $streamStart = Get-AndroidLogStart $sdk.Adb $serial
        Write-Host "In Windows Sender, select the display and profile $Profile. Enter $($result.network.senderAddress) as TV IP and $($result.network.senderPort) as the control port. Select Start."
        $deadline = [DateTime]::UtcNow.AddSeconds($StreamTimeoutSeconds)
        do {
            $log = Get-ReceiverLog $sdk.Adb $serial $streamStart $receiverPid
            $evidence = @($log.StdOut -split '\r?\n' | Where-Object { $_ -match 'PC_TV_MIRROR\s*:\s+First output buffer released to Surface' })
            if (!$evidence.Count) { Start-Sleep -Seconds 2 }
        } until ($evidence.Count -or [DateTime]::UtcNow -ge $deadline)
        if (!$evidence.Count) { throw "No first video Surface release was observed within ${StreamTimeoutSeconds}s." }
        $result.streamEvidence = $evidence[0]
        $result.status = 'video_released_to_surface'
        if ($Mode -eq 'Performance') {
            if ($pattern -and $pattern.HasExited) { $result.issues += 'The standalone moving pattern exited before measurement.' }
            $measureOptions = @{ Adb = $sdk.Adb; Serial = $serial; ReceiverPid = $receiverPid; Sender = $sender.Process
                Profile = $Profile; OutputDirectory = $directory; DurationSeconds = $DurationSeconds
                WarmupSeconds = $WarmupSeconds; BoundaryDiagnostics = $BoundaryDiagnostics; SourceCommit = $SourceCommit
                ReadSenderClipboard = $ReadSenderClipboard; SenderDiagnosticsFile = $SenderDiagnosticsFile; StreamLogStart = $streamStart
                FramePacingTrace = $FramePacingTrace }
            $result.performance = & "$PSScriptRoot/run_performance_test.ps1" @measureOptions
            $result.status = if ($result.performance.senderSnapshot) { 'performance_snapshot_collected' } else { 'performance_video_counters_unavailable' }
        }
    }
} catch {
    $failure = $_
    $result.status = 'failed'
    $result.issues += $_.Exception.Message
} finally {
    try {
        if ($device -and ($Mode -ne 'Launch' -or !$device.EmulatorProcess -or !$device.EmulatorProcess.HasExited)) {
            try {
                $logOptions = @{ Serial = $device.Serial; ProjectRoot = $ProjectRoot; SdkRoot = $sdk.Root
                    OutputDirectory = $directory }
                if ($logStart) { $logOptions.Since = $logStart }
                if ($receiverPid) { $logOptions.ReceiverPid = $receiverPid }
                $collected = & "$PSScriptRoot/collect_logs.ps1" @logOptions
                $result.issues += $collected.Issues
            } catch { $result.issues += $_.Exception.Message }
        }
        if ($pattern -and !$pattern.HasExited) {
            try { $pattern.Kill() } catch { $result.issues += $_.Exception.Message }
        }
        if ($sender -and !$sender.Reused -and ($Mode -ne 'Launch' -or $failure) -and !$sender.Process.HasExited) {
            try {
                if (!$sender.Process.CloseMainWindow() -or !$sender.Process.WaitForExit(5000)) {
                    $result.issues += "Close the Sender window manually (PID $($sender.ProcessId))."
                }
            } catch { $result.issues += $_.Exception.Message }
        }
        if ($forwardPort) {
            try { $null = Invoke-TestAdb $sdk.Adb $device.Serial @('forward','--remove',"tcp:$forwardPort") }
            catch { $result.issues += $_.Exception.Message }
        }
        if ($FramePacingTrace -and $result.performance) {
            try {
                $boundaries = $result.performance.pacingBoundaries
                $target = $result.performance.videoMetrics.targetFrameIntervalMs
                $targetMs = if ($target -is [double] -and $target -gt 0) {
                    1000 / [math]::Round(1000 / $target)
                } else { 0 }
                $guestPath = "/sdcard/Android/data/$($project.ApplicationId)/cache/pacing-$pacingTraceId.csv"
                $traceDeadline = [DateTime]::UtcNow.AddSeconds(20)
                do {
                    $tail = Invoke-TestAdb $sdk.Adb $device.Serial @('shell','tail','-n','1',$guestPath) -AllowFailure -TimeoutSeconds 5
                    if ($tail.ExitCode -eq 0 -and $tail.StdOut -match '^traceEnd,') {
                        $null = Invoke-TestAdb $sdk.Adb $device.Serial @('pull',$guestPath,$receiverTrace)
                        break
                    }
                    Start-Sleep -Milliseconds 500
                } while ([DateTime]::UtcNow -lt $traceDeadline)
                $pacing = [ordered]@{
                    targetIntervalMs = if ($targetMs -gt 0) { $targetMs } else { 'unavailable' }
                    sender = Measure-PacingTrace $senderTrace $boundaries.start.senderUs $boundaries.end.senderUs $targetMs Sender
                    receiver = Measure-PacingTrace $receiverTrace $boundaries.start.receiverUs $boundaries.end.receiverUs $targetMs Receiver
                }
                Write-TestJson $pacing (Join-Path $directory 'frame-pacing.json')
                $result.framePacing = $pacing
                foreach ($side in 'sender','receiver') {
                    if ($pacing[$side].status -ne 'available') {
                        $result.issues += "Frame pacing trace (${side}): $($pacing[$side].reason)"
                    }
                }
            } catch { $result.issues += "Frame pacing diagnostics: $($_.Exception.Message)" }
        }
    } finally {
        if ($device -and $device.EmulatorProcess) {
            try { Stop-OwnedEmulatorProcess $device.EmulatorProcess $device.EmulatorLogDirectory }
            catch {
                $result.issues += $_.Exception.Message
                if (!$failure) { $failure = $_; $result.status = 'failed' }
            }
        }
    }
    $result.endedUtc = [DateTime]::UtcNow.ToString('o')
    Write-TestJson $result (Join-Path $directory 'result.json')
    @("Mode $Mode", "Result $($result.status)", "Requested profile $Profile",
        "Video Surface release $($result.streamEvidence)", "Source $ProjectRoot") + $result.issues |
        Set-Content -LiteralPath (Join-Path $directory 'summary.txt') -Encoding UTF8
}
if ($failure) { throw $failure }
[pscustomobject]$result
