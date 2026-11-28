[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^emulator-\d+$')][string]$Serial,
    [string]$ProjectRoot,
    [string]$SdkRoot,
    [string]$OutputDirectory,
    [ValidatePattern('^\d+\.\d{3}$')][string]$Since,
    [ValidatePattern('^\d+$')][string]$ReceiverPid
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/local_test.ps1"
if (!$ProjectRoot) { $ProjectRoot = $LocalProjectRoot }
if (!$OutputDirectory) { $OutputDirectory = New-TestArtifactDirectory }
$null = New-Item -ItemType Directory -Path $OutputDirectory -Force
$project = Get-TestProject $ProjectRoot
$sdk = Get-AndroidSdk $ProjectRoot $SdkRoot
$issues = @()
if (!$ReceiverPid) { $ReceiverPid = Get-ReceiverPid $sdk.Adb $Serial $project.ApplicationId }
try {
    $logs = Get-ReceiverLog $sdk.Adb $Serial $Since $ReceiverPid
    $logs.StdOut | Set-Content -LiteralPath (Join-Path $OutputDirectory 'receiver-logcat.log') -Encoding UTF8
    @($logs.StdOut -split '\r?\n' | Where-Object { $_ -match '\s[WEF]\s+(?:PC_TV_MIRROR|CCodec|ACodec|AndroidRuntime)\s*:' }) |
        Set-Content -LiteralPath (Join-Path $OutputDirectory 'receiver-warnings.log') -Encoding UTF8
} catch { $issues += $_.Exception.Message }
try { Save-ReceiverScreenshot $sdk.Adb $Serial (Join-Path $OutputDirectory 'receiver.png') }
catch { $issues += $_.Exception.Message }
[pscustomobject]@{ Directory = $OutputDirectory; ReceiverPid = $ReceiverPid; Issues = $issues }
