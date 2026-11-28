[CmdletBinding()]
param(
    [ValidatePattern('^[\w.-]+$')][string]$AvdName = 'Television_1080p',
    [ValidatePattern('^emulator-\d+$')][string]$Serial,
    [ValidateRange(15,900)][int]$BootTimeoutSeconds = 180,
    [string]$SdkRoot,
    [string]$ProjectRoot
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/local_test.ps1"
if (!$ProjectRoot) { $ProjectRoot = $LocalProjectRoot }
if ($AvdName -ieq 'Pixel_Fold') { throw 'Pixel_Fold is excluded from TV testing.' }
$sdk = Get-AndroidSdk $ProjectRoot $SdkRoot
$flutter = Resolve-TestTool flutter
$deadline = [DateTime]::UtcNow.AddSeconds($BootTimeoutSeconds)
$instances = @(Get-RunningEmulators $sdk.Adb)
$matching = @($instances | Where-Object { $_.Avd -ceq $AvdName -and (!$Serial -or $_.Serial -eq $Serial) })
if ($matching.Count -gt 1) { throw "Multiple $AvdName instances are running. Specify -Serial." }
$reused = $matching.Count -eq 1
if (!$reused -and !$Serial) {
    if (@($instances | Where-Object { !$_.Avd }).Count) {
        throw 'ADB has an emulator whose AVD cannot be identified. Wait for it to connect or specify the intended -Serial.'
    }
    $available = Invoke-TestTool -File $sdk.Emulator -Arguments @('-list-avds')
    if (($available.StdOut -split '\r?\n') -cnotcontains $AvdName) {
        throw "AVD $AvdName was not found by $($sdk.Emulator) -list-avds for this Windows account."
    }
    $null = Invoke-TestTool -File $flutter -Arguments @('emulators','--launch',$AvdName) -TimeoutSeconds 45
}
do {
    $matching = @(Get-RunningEmulators $sdk.Adb | Where-Object { $_.Avd -ceq $AvdName -and (!$Serial -or $_.Serial -eq $Serial) })
    if ($matching.Count -gt 1) { throw "Multiple $AvdName instances are running. Specify -Serial." }
    if ($matching.Count -eq 1 -and $matching[0].State -eq 'device') {
        $device = $matching[0]
        $boot = Invoke-TestAdb $sdk.Adb $device.Serial @('shell','getprop','sys.boot_completed') -AllowFailure -TimeoutSeconds 5
        $features = if ($boot.StdOut.Trim() -eq '1') {
            Invoke-TestAdb $sdk.Adb $device.Serial @('shell','pm','list','features') -AllowFailure -TimeoutSeconds 5
        }
        if ($features -and $features.ExitCode -eq 0) {
            if ($features.StdOut -notmatch '(?m)^feature:android\.software\.leanback\s*$') { throw "$($device.Serial) is not an Android TV device." }
            $devices = Invoke-TestTool -File $flutter -Arguments @('devices','--machine') -TimeoutSeconds 25
            # Flutter may print a notice before the JSON array.
            $json = [regex]::Match($devices.StdOut, '(?ms)^\[\s*(?:\{|\]).*').Value
            if (!$json) { throw 'Flutter devices did not return its JSON device list.' }
            $flutterDevices = ConvertFrom-Json -InputObject $json
            $reported = @($flutterDevices | Where-Object { $_.id -eq $device.Serial -and $_.emulator -eq $true })
            if (!$reported.Count) { throw "Flutter devices did not confirm ADB device $($device.Serial)." }
            $abi = (Invoke-TestAdb $sdk.Adb $device.Serial @('shell','getprop','ro.product.cpu.abi')).StdOut.Trim()
            $target = switch ($abi) {
                'x86_64' { 'android-x64' }
                'arm64-v8a' { 'android-arm64' }
                'armeabi-v7a' { 'android-arm' }
                default { throw "No Flutter release APK target for device ABI $abi." }
            }
            return [pscustomobject]@{
                Avd = $AvdName; Serial = $device.Serial; Reused = $reused; BootCompleted = $true
                AdbDetails = $device.AdbDetails; FlutterDevice = $reported[0]; Abi = $abi; BuildTarget = $target
            }
        }
    }
    Start-Sleep -Seconds 2
} while ([DateTime]::UtcNow -lt $deadline)
throw "Timed out waiting for Android TV AVD $AvdName (serial: $Serial) to boot."
