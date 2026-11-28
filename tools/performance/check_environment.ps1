[CmdletBinding()]
param([string]$ProjectRoot, [string]$SdkRoot, [string]$OutputDirectory)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/local_test.ps1"
if (!$ProjectRoot) { $ProjectRoot = $LocalProjectRoot }
$project = Get-TestProject $ProjectRoot
$sdk = Get-AndroidSdk $ProjectRoot $SdkRoot
$flutter = Resolve-TestTool flutter
$dart = Resolve-TestTool dart
$git = Resolve-TestTool git
$result = [ordered]@{
    timestampUtc = [DateTime]::UtcNow.ToString('o')
    project = $project
    sdk = $sdk
    account = [Security.Principal.WindowsIdentity]::GetCurrent().Name
    osVersion = [Environment]::OSVersion.VersionString
    userInteractive = [Environment]::UserInteractive
    sessionId = [Diagnostics.Process]::GetCurrentProcess().SessionId
    logicalProcessors = [Environment]::ProcessorCount
    releaseSigningConfigured = Test-Path -LiteralPath (Join-Path $project.Receiver 'android/key.properties')
    tools = [ordered]@{}
}
$checks = [ordered]@{
    gitStatus = @($git, 'status','--short','--branch')
    gitBranch = @($git, 'branch','--show-current')
    flutterVersion = @($flutter,'--version')
    dartVersion = @($dart,'--version')
    adbDevices = @($sdk.Adb,'devices','-l')
    availableAvds = @($sdk.Emulator,'-list-avds')
    emulatorAcceleration = @($sdk.Emulator,'-accel-check')
    flutterDevices = @($flutter,'devices','--machine')
}
foreach ($check in $checks.GetEnumerator()) {
    $cwd = if ($check.Key -like 'git*') { $LocalProjectRoot } else { $project.Root }
    $result.tools[$check.Key] = Invoke-TestTool -File $check.Value[0] -Arguments $check.Value[1..($check.Value.Count - 1)] -WorkingDirectory $cwd -AllowFailure -TimeoutSeconds 25
}
try {
    $result.cpu = @(Get-CimInstance Win32_Processor -OperationTimeoutSec 5 |
        Select-Object Name,NumberOfCores,NumberOfLogicalProcessors)
} catch {
    $result.cpu = (Get-ItemProperty 'HKLM:\HARDWARE\DESCRIPTION\System\CentralProcessor\0').ProcessorNameString
    $result.cpuCimError = $_.Exception.Message
}
try {
    $result.ramBytes = (Get-CimInstance Win32_ComputerSystem -OperationTimeoutSec 5).TotalPhysicalMemory
} catch { $result.ramBytes = 'unavailable'; $result.ramError = $_.Exception.Message }
try {
    $result.gpu = @(Get-CimInstance Win32_VideoController -OperationTimeoutSec 5 | Select-Object Name,DriverVersion)
} catch {
    $nvidia = Get-Command nvidia-smi.exe -ErrorAction SilentlyContinue
    $result.gpu = if ($nvidia) {
        (Invoke-TestTool -File $nvidia.Source -Arguments @('--query-gpu=name,driver_version,memory.total','--format=csv,noheader') -AllowFailure).StdOut
    } else { 'unavailable' }
    $result.gpuCimError = $_.Exception.Message
}
if ($OutputDirectory) {
    $null = New-Item -ItemType Directory -Path $OutputDirectory -Force
    Write-TestJson $result (Join-Path $OutputDirectory 'environment.json')
}
[pscustomobject]$result
