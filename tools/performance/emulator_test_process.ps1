function Start-OwnedEmulatorProcess {
    param([string]$Executable, [string[]]$Arguments, [string]$LogDirectory, [long]$LogBudgetBytes)
    if (!('PcTvMirror.Performance.EmulatorTestProcess' -as [type])) {
        Add-Type -Path "$PSScriptRoot/EmulatorTestProcess.cs" -ErrorAction Stop
    }
    $launcher = @'
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
if ([Console]::ReadLine() -cne 'start') { exit 1 }
$info = New-Object Diagnostics.ProcessStartInfo
$info.FileName = $env:PCTV_TEST_EMULATOR_EXE
$info.Arguments = $env:PCTV_TEST_EMULATOR_ARGS
$info.UseShellExecute = $false
$info.CreateNoWindow = $true
$info.RedirectStandardOutput = $true
$info.RedirectStandardError = $true
$child = [Diagnostics.Process]::Start($info)
try {
    $stdout = $child.StandardOutput.BaseStream.CopyToAsync([Console]::OpenStandardOutput())
    $stderr = $child.StandardError.BaseStream.CopyToAsync([Console]::OpenStandardError())
    $child.WaitForExit()
    [Threading.Tasks.Task]::WaitAll([Threading.Tasks.Task[]]@($stdout, $stderr))
    exit $child.ExitCode
} finally {
    $child.Dispose()
}
'@
    $info = New-Object Diagnostics.ProcessStartInfo
    $info.FileName = Resolve-TestTool powershell.exe
    $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($launcher))
    $info.Arguments = "-NoProfile -NonInteractive -EncodedCommand $encoded"
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardInput = $true
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    $info.EnvironmentVariables['PCTV_TEST_EMULATOR_EXE'] = $Executable
    $info.EnvironmentVariables['PCTV_TEST_EMULATOR_ARGS'] = ($Arguments | ForEach-Object { ConvertTo-NativeArgument $_ }) -join ' '
    [PcTvMirror.Performance.EmulatorTestProcess]::new($info, $LogDirectory, $LogBudgetBytes)
}

function Stop-OwnedEmulatorProcess {
    param($Process, [string]$LogDirectory)
    $report = [ordered]@{ launcherId = $Process.LauncherId; ownedProcessIds = @(); streams = @(); error = $null }
    try {
        $report.ownedProcessIds = @($Process.ProcessIds())
    } catch {
        $report.error = $_.Exception.Message
    } finally {
        try {
            $report.streams = @($Process.Stop())
        } catch {
            $report.error = $_.Exception.Message
        } finally {
            $Process.Dispose()
            Write-TestJson $report (Join-Path $LogDirectory 'emulator-process.json')
        }
    }
    if ($report.error) { throw "Emulator cleanup: $($report.error)" }
}
