$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/local_test.ps1"
. "$PSScriptRoot/emulator_test_process.ps1"
$directory = New-TestArtifactDirectory
$budget = 16384L
$powershellExe = Resolve-TestTool powershell.exe

function Start-SimulatedEmulator([string]$Code, [string]$Name) {
    $logs = Join-Path $directory $Name
    [IO.Directory]::CreateDirectory($logs) | Out-Null
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($Code))
    $process = Start-OwnedEmulatorProcess $powershellExe @('-NoProfile','-EncodedCommand',$encoded) $logs $budget
    [pscustomobject]@{ Process = $process; Logs = $logs }
}

$output = @'
$ProgressPreference = 'SilentlyContinue'
$streams = @([Console]::OpenStandardOutput(), [Console]::OpenStandardError())
$block = [Text.Encoding]::UTF8.GetBytes(('repetitive error ' * 240) + "`n")
foreach ($stream in $streams) {
    $first = [Text.Encoding]::UTF8.GetBytes("initial error`n")
    $stream.Write($first, 0, $first.Length)
    foreach ($index in 1..256) { $stream.Write($block, 0, $block.Length) }
    $last = [Text.Encoding]::UTF8.GetBytes("latest error`n")
    $stream.Write($last, 0, $last.Length)
    $stream.Flush()
}
exit 37
'@

$run = Start-SimulatedEmulator $output 'repetitive-output'
try {
    $until = [DateTime]::UtcNow.AddSeconds(15)
    while (!$run.Process.HasExited -and [DateTime]::UtcNow -lt $until) { Start-Sleep -Milliseconds 50 }
    if (!$run.Process.HasExited -or $run.Process.ExitCode -ne 37) { throw 'Simulated emulator exit was not propagated.' }
} finally { Stop-OwnedEmulatorProcess $run.Process $run.Logs }
$report = Get-Content -Raw -LiteralPath (Join-Path $run.Logs 'emulator-process.json') | ConvertFrom-Json
if ($report.streams.Count -ne 2) { throw 'Both output streams must have log accounting.' }
foreach ($stream in $report.streams) {
    if ($stream.RetainedBytes -gt $budget -or $stream.ReceivedBytes -lt 1000000 -or
        $stream.ReceivedBytes -ne $stream.RetainedBytes + $stream.DiscardedBytes -or $stream.Rotations -lt 1) {
        throw "Incorrect log budget accounting for $($stream.Stream)."
    }
    if ((Get-Content -Raw -LiteralPath $stream.FilesInReadOrder[0]) -notmatch '(?m)^initial error' -or
        (Get-Content -Raw -LiteralPath $stream.FilesInReadOrder[-1]) -notmatch '(?m)^latest error') {
        throw "Initial or latest diagnostic text was lost for $($stream.Stream)."
    }
}
$retained = (Get-ChildItem -LiteralPath $run.Logs -File -Filter '*.log' | Measure-Object Length -Sum).Sum
if ($retained -gt 2 * $budget) { throw 'Rotated log files exceed the total budget.' }

$sleep = [Diagnostics.ProcessStartInfo]::new($powershellExe, '-NoProfile -Command "Start-Sleep -Seconds 30"')
$sleep.UseShellExecute = $false
$sleep.CreateNoWindow = $true
$unrelated = [Diagnostics.Process]::Start($sleep)
$run = $null
try {
    $run = Start-SimulatedEmulator @'
$info = [Diagnostics.ProcessStartInfo]::new('powershell.exe', '-NoProfile -Command "Start-Sleep -Seconds 30"')
$info.UseShellExecute = $false
$info.CreateNoWindow = $true
$child = [Diagnostics.Process]::Start($info)
$child.WaitForExit()
'@ 'owned-tree'
    $until = [DateTime]::UtcNow.AddSeconds(15)
    do {
        $pids = @($run.Process.ProcessIds())
        if ($pids.Count -ge 3) { break }
        Start-Sleep -Milliseconds 50
    } while ([DateTime]::UtcNow -lt $until)
    if ($pids.Count -lt 3 -or $pids -contains $unrelated.Id) { throw 'Process job ownership is incorrect.' }
    $owned = @($pids | ForEach-Object { [Diagnostics.Process]::GetProcessById($_) })
    try {
        $completed = $run
        $run = $null
        Stop-OwnedEmulatorProcess $completed.Process $completed.Logs
        foreach ($process in $owned) {
            if (!$process.WaitForExit(3000)) { throw "Owned PID $($process.Id) survived cleanup." }
        }
        if ($unrelated.HasExited) { throw 'Cleanup stopped the unrelated process.' }
    } finally {
        foreach ($process in $owned) { $process.Dispose() }
    }
} finally {
    if ($run) { Stop-OwnedEmulatorProcess $run.Process $run.Logs }
    if (!$unrelated.HasExited) { $unrelated.Kill() }
    $unrelated.Dispose()
}

"Emulator ownership, failure cleanup and bounded stdout/stderr passed. Evidence $directory"
