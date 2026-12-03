[CmdletBinding()]
param(
    [ValidatePattern('^[\w.-]+$')][string]$AvdName = 'Television_1080p',
    [ValidatePattern('^emulator-\d+$')][string]$Serial,
    [ValidateRange(15,900)][int]$BootTimeoutSeconds = 180,
    [string]$SdkRoot,
    [string]$ProjectRoot,
    [string]$LogDirectory,
    [ValidateRange(4096,1073741824)][long]$EmulatorLogBudgetBytes = 100000000
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/local_test.ps1"
. "$PSScriptRoot/emulator_test_process.ps1"
if (!$ProjectRoot) { $ProjectRoot = $LocalProjectRoot }
if ($AvdName -ieq 'Pixel_Fold') { throw 'Pixel_Fold is excluded from TV testing.' }
$sdk = Get-AndroidSdk $ProjectRoot $SdkRoot
$flutter = Resolve-TestTool flutter
$deadline = [DateTime]::UtcNow.AddSeconds($BootTimeoutSeconds)
$owned = $null
$ready = $false
$launchLock = New-Object Threading.Mutex($false, 'Local\PcTvMirrorEmulatorLaunch')
$haveLaunchLock = $false
try {
    $haveLaunchLock = $launchLock.WaitOne(0)
    if (!$haveLaunchLock) { throw 'Another performance harness is checking or starting an emulator.' }
    $instances = @(Get-RunningEmulators $sdk.Adb)
    $matching = @($instances | Where-Object { $_.Avd -ceq $AvdName -and (!$Serial -or $_.Serial -eq $Serial) })
    if ($matching.Count -gt 1) { throw "Multiple $AvdName instances are running. Specify -Serial." }
    $reused = $matching.Count -eq 1
    if (!$reused -and !$Serial) {
        if (@($instances | Where-Object { !$_.Avd }).Count) {
            throw 'ADB has an emulator whose AVD cannot be identified. Wait for it to connect or specify the intended -Serial.'
        }
        $emulatorProcesses = @(Get-Process -Name 'emulator','qemu-system-*' -ErrorAction SilentlyContinue)
        if ($instances.Count -or $emulatorProcesses.Count) {
            throw 'An emulator is already running. Wait for it to register with ADB or select the intended TV device.'
        }
        $available = Invoke-TestTool -File $sdk.Emulator -Arguments @('-list-avds')
        if (($available.StdOut -split '\r?\n') -cnotcontains $AvdName) {
            throw "AVD $AvdName was not found by $($sdk.Emulator) -list-avds for this Windows account."
        }
        if (!$LogDirectory) { $LogDirectory = New-TestArtifactDirectory }
        $owned = Start-OwnedEmulatorProcess -Executable $sdk.Emulator -Arguments @('-avd',$AvdName,'-no-snapshot-save') `
            -LogDirectory $LogDirectory -LogBudgetBytes $EmulatorLogBudgetBytes
    }
    do {
        if ($owned) {
            $owned.CheckWriters()
            if ($owned.HasExited) { throw "Emulator launcher exited with code $($owned.ExitCode). See $LogDirectory." }
        }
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
                $ownedPids = if ($owned) { @($owned.ProcessIds()) } else { @() }
                $ready = $true
                return [pscustomobject]@{
                    Avd = $AvdName; Serial = $device.Serial; Reused = $reused; BootCompleted = $true
                    AdbDetails = $device.AdbDetails; FlutterDevice = $reported[0]; Abi = $abi; BuildTarget = $target
                    EmulatorProcess = $owned; EmulatorOwnedProcessIds = $ownedPids; EmulatorLogDirectory = $LogDirectory
                }
            }
        }
        Start-Sleep -Seconds 2
    } while ([DateTime]::UtcNow -lt $deadline)
    throw "Timed out waiting for Android TV AVD $AvdName (serial: $Serial) to boot."
} finally {
    try {
        if ($owned -and !$ready) { Stop-OwnedEmulatorProcess $owned $LogDirectory }
    } finally {
        if ($haveLaunchLock) { $launchLock.ReleaseMutex() }
        $launchLock.Dispose()
    }
}
