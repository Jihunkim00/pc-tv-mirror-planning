[CmdletBinding()]
param([string]$ProjectRoot, [string]$ExecutablePath, [string]$SettingsDirectory, [string]$PacingTracePath,
    [ValidateSet('software','auto','hardware_required')][string]$EncoderMode,
    [ValidateSet('cpu','gpu_auto','gpu_required')][string]$EncoderInputMode,
    [ValidateRange(1,90)][int]$WindowTimeoutSeconds = 20)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/local_test.ps1"
if (!$ProjectRoot) { $ProjectRoot = $LocalProjectRoot }
$project = Get-TestProject $ProjectRoot
Assert-InteractiveDesktop
if (!$ExecutablePath) {
    $buildRoot = Join-Path $project.Sender 'build/windows'
    $executables = @(Get-ChildItem -LiteralPath $buildRoot -Directory -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -in 'x64','arm64' } | ForEach-Object {
            Get-Item -LiteralPath (Join-Path $_.FullName "runner/Release/$($project.Binary)") -ErrorAction SilentlyContinue
        })
    if ($executables.Count -ne 1) { throw 'Build the Windows release or specify the unique -ExecutablePath.' }
    $ExecutablePath = $executables[0].FullName
}
$exe = (Resolve-Path -LiteralPath $ExecutablePath).Path
$name = [IO.Path]::GetFileNameWithoutExtension($exe)
$existing = @(Get-Process -Name $name -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exe })
if ($existing.Count -gt 1) { throw "Multiple Sender instances use $exe. Close the extra instances using the desktop." }
$reused = $existing.Count -eq 1
if ($reused -and ($PacingTracePath -or $EncoderMode -or $EncoderInputMode)) { throw 'Close the existing Sender before requesting an encoder mode, input mode or pacing trace.' }
$process = if ($reused) { $existing[0] } else {
    if ($CommandJournal) {
        $entry = @{ command = (ConvertTo-NativeArgument $exe); workingDirectory = (Split-Path $exe); startedUtc = [DateTime]::UtcNow.ToString('o') }
        ConvertTo-Json $entry -Compress | Add-Content -LiteralPath $CommandJournal -Encoding UTF8
    }
    $originalAppData = $env:APPDATA
    $originalPacingPath = $env:PCTV_MIRROR_PACING_TRACE
    $originalEncoderMode = $env:PCTV_MIRROR_ENCODER_MODE
    $originalEncoderInputMode = $env:PCTV_MIRROR_ENCODER_INPUT_MODE
    try {
        if ($SettingsDirectory) {
            $env:APPDATA = (New-Item -ItemType Directory -Path $SettingsDirectory -Force).FullName
        }
        $env:PCTV_MIRROR_PACING_TRACE = $PacingTracePath
        if ($EncoderMode) { $env:PCTV_MIRROR_ENCODER_MODE = $EncoderMode.ToLowerInvariant() }
        if ($EncoderInputMode) { $env:PCTV_MIRROR_ENCODER_INPUT_MODE = $EncoderInputMode.ToLowerInvariant() }
        Start-Process -FilePath $exe -WorkingDirectory (Split-Path $exe) -PassThru
    } finally {
        $env:APPDATA = $originalAppData
        $env:PCTV_MIRROR_PACING_TRACE = $originalPacingPath
        $env:PCTV_MIRROR_ENCODER_MODE = $originalEncoderMode
        $env:PCTV_MIRROR_ENCODER_INPUT_MODE = $originalEncoderInputMode
    }
}
$deadline = [DateTime]::UtcNow.AddSeconds($WindowTimeoutSeconds)
do {
    $process.Refresh()
    if ($process.HasExited) { throw "Sender $exe exited before opening a window (exit $($process.ExitCode))." }
    if ($process.MainWindowHandle -ne [IntPtr]::Zero) {
        return [pscustomobject]@{ Process = $process; ProcessId = $process.Id; Executable = $exe; Reused = $reused }
    }
    Start-Sleep -Milliseconds 200
} while ([DateTime]::UtcNow -lt $deadline)
if (!$reused -and !$process.HasExited) { $process.Kill() }
throw "No window opened for $exe. Run from the signed-in, unlocked Windows desktop."
