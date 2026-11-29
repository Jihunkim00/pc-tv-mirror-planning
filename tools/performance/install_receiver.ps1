[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^emulator-\d+$')][string]$Serial,
    [ValidatePattern('^[\w.-]+$')][string]$AvdName = 'Television_1080p',
    [string]$ProjectRoot,
    [string]$SdkRoot,
    [string]$ApkPath,
    [ValidatePattern('^[a-f0-9]{32}$')][string]$PacingTraceId,
    [switch]$LaunchOnly,
    [ValidateSet('DPAD_UP','DPAD_DOWN','DPAD_LEFT','DPAD_RIGHT','DPAD_CENTER','ENTER','BACK','MENU','MEDIA_PLAY_PAUSE')]
    [string[]]$RemoteKeys
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/local_test.ps1"
if (!$ProjectRoot) { $ProjectRoot = $LocalProjectRoot }
$project = Get-TestProject $ProjectRoot
$sdk = Get-AndroidSdk $ProjectRoot $SdkRoot
if ($AvdName -ieq 'Pixel_Fold' -or !(Get-RunningEmulators $sdk.Adb | Where-Object {
    $_.Serial -eq $Serial -and $_.State -eq 'device' -and $_.Avd -ceq $AvdName
})) { throw "$Serial is not a connected $AvdName TV AVD." }
$features = (Invoke-TestAdb $sdk.Adb $Serial @('shell','pm','list','features')).StdOut
if ($features -notmatch '(?m)^feature:android\.software\.leanback\s*$') { throw "$Serial is not an Android TV device." }
if (!$LaunchOnly) {
    if (!$ApkPath) { $ApkPath = Join-Path $project.Receiver 'build/app/outputs/flutter-apk/app-release.apk' }
    $apk = (Resolve-Path -LiteralPath $ApkPath).Path
    $install = Invoke-TestAdb $sdk.Adb $Serial @('install','-r',$apk) -TimeoutSeconds 120
    if ($install.StdOut -notmatch '(?m)^Success\s*$') { throw "ADB install did not confirm success: $($install.StdOut)" }
}
$resolved = Invoke-TestAdb $sdk.Adb $Serial @('shell','cmd','package','resolve-activity','--brief','-a',
    'android.intent.action.MAIN','-c','android.intent.category.LEANBACK_LAUNCHER',$project.ApplicationId)
$component = $resolved.StdOut -split '\r?\n' | Where-Object { $_ -match '^[\w.]+/[\w.]+$' } | Select-Object -Last 1
if ($component -ne $project.LaunchComponent) { throw "Expected $($project.LaunchComponent), but Android resolved $component." }
$launchArguments = @('shell','am','start','-W','-n',$component)
if ($PacingTraceId) { $launchArguments += @('--es','pc_tv_mirror.pacingTraceId',$PacingTraceId) }
$launch = Invoke-TestAdb $sdk.Adb $Serial $launchArguments -TimeoutSeconds 45
if ($launch.StdOut -notmatch '(?m)^Status: ok\s*$') { throw "Android activity did not report a successful launch.`n$($launch.StdOut)" }
foreach ($key in $RemoteKeys) {
    $null = Invoke-TestAdb $sdk.Adb $Serial @('shell','input','keyevent',"KEYCODE_$key")
}
[pscustomobject]@{ Serial = $Serial; ApplicationId = $project.ApplicationId; Component = $component
    Installed = !$LaunchOnly; Launch = $launch.StdOut; RemoteKeys = @($RemoteKeys) }
