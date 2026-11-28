$LocalProjectRoot = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path

function New-TestArtifactDirectory {
    $stamp = [DateTime]::UtcNow.ToString('yyyyMMddTHHmmssfffZ')
    $path = Join-Path $PSScriptRoot "artifacts/$stamp-$([guid]::NewGuid().ToString('N').Substring(0,8))"
    (New-Item -ItemType Directory -Path $path -Force).FullName
}

function Write-TestJson($Value, [string]$Path) {
    ConvertTo-Json -InputObject $Value -Depth 12 | Set-Content -LiteralPath $Path -Encoding UTF8
}

function Resolve-TestTool([string]$Name) {
    (Get-Command $Name -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source
}

function Get-AndroidSdk([string]$ProjectRoot, [string]$SdkRoot) {
    if (!$SdkRoot) {
        $adb = Get-Command adb.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        $local = Join-Path $ProjectRoot 'apps/android_tv_receiver/android/local.properties'
        $configured = if (Test-Path -LiteralPath $local) {
            $line = Get-Content -LiteralPath $local | Where-Object { $_ -match '^sdk\.dir\s*=' } | Select-Object -First 1
            if ($line) { ($line -split '=', 2)[1].Trim().Replace('\\', '\').Replace('\:', ':') }
        }
        $candidates = @($env:ANDROID_HOME, $env:ANDROID_SDK_ROOT, $configured)
        if ($adb) { $candidates += Split-Path (Split-Path $adb.Source) }
        if ($env:LOCALAPPDATA) { $candidates += Join-Path $env:LOCALAPPDATA 'Android/Sdk' }
        $SdkRoot = $candidates | Where-Object { $_ -and (Test-Path -LiteralPath (Join-Path $_ 'platform-tools/adb.exe')) -and
            (Test-Path -LiteralPath (Join-Path $_ 'emulator/emulator.exe')) } | Select-Object -First 1
    }
    if (!$SdkRoot) { throw 'Android SDK containing platform-tools and emulator was not found. Specify -SdkRoot.' }
    [pscustomobject]@{
        Root = (Resolve-Path -LiteralPath $SdkRoot).Path
        Adb = (Resolve-Path -LiteralPath (Join-Path $SdkRoot 'platform-tools/adb.exe')).Path
        Emulator = (Resolve-Path -LiteralPath (Join-Path $SdkRoot 'emulator/emulator.exe')).Path
    }
}

function Get-TestProject([string]$Root) {
    $rootPath = (Resolve-Path -LiteralPath $Root).Path
    $receiver = Join-Path $rootPath 'apps/android_tv_receiver'
    $sender = Join-Path $rootPath 'apps/windows_sender'
    $gradle = Get-Content -LiteralPath (Join-Path $receiver 'android/app/build.gradle.kts') -Raw
    $cmake = Get-Content -LiteralPath (Join-Path $sender 'windows/CMakeLists.txt') -Raw
    $controller = Get-Content -LiteralPath (Join-Path $receiver 'lib/features/receiver/receiver_controller.dart') -Raw
    $profiles = Get-Content -LiteralPath (Join-Path $sender 'lib/features/mirroring/mirror_controller.dart') -Raw
    $id = [regex]::Match($gradle, 'applicationId\s*=\s*"([\w.]+)"').Groups[1].Value
    $binary = [regex]::Match($cmake, 'set\(BINARY_NAME\s+"([\w.-]+)"\)').Groups[1].Value
    $port = [regex]::Match($controller, 'defaultPort\s*=\s*(\d+)').Groups[1].Value
    $profileEnum = [regex]::Match($profiles, '(?s)enum SenderVideoProfile\s*\{([^;]+);').Groups[1].Value
    if (!$id -or !$binary -or !$port -or !$profileEnum) { throw "Could not resolve app metadata in $rootPath." }
    [xml]$manifest = Get-Content -LiteralPath (Join-Path $receiver 'android/app/src/main/AndroidManifest.xml') -Raw
    $ns = New-Object Xml.XmlNamespaceManager($manifest.NameTable)
    $ns.AddNamespace('a','http://schemas.android.com/apk/res/android')
    $activity = $manifest.SelectSingleNode('//activity[intent-filter/action/@a:name="android.intent.action.MAIN" and intent-filter/category/@a:name="android.intent.category.LEANBACK_LAUNCHER"]', $ns)
    if (!$activity) { throw "No Android TV launcher activity found in $rootPath." }
    [pscustomobject]@{
        Root = $rootPath
        Receiver = $receiver
        Sender = $sender
        ApplicationId = $id
        LaunchComponent = "$id/$($activity.GetAttribute('name', $ns.LookupNamespace('a')))"
        Port = [int]$port
        Binary = "$binary.exe"
        Profiles = @($profileEnum -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ })
        DefaultProfile = [regex]::Match($profiles, '_videoProfile\s*=\s*SenderVideoProfile\.(\w+)').Groups[1].Value
    }
}

function ConvertTo-NativeArgument([string]$Value) {
    # ProcessStartInfo.Arguments uses Windows command-line quoting.
    '"' + [regex]::Replace([regex]::Replace($Value, '(\\*)"', '$1$1\"'), '(\\+)$', '$1$1') + '"'
}

function Invoke-TestTool {
    param(
        [Parameter(Mandatory)][string]$File,
        [string[]]$Arguments = @(),
        [string]$WorkingDirectory = $LocalProjectRoot,
        [ValidateRange(1,3600)][int]$TimeoutSeconds = 20,
        [string]$OutputFile,
        [switch]$AllowFailure
    )
    $display = (@($File) + $Arguments | ForEach-Object { ConvertTo-NativeArgument $_ }) -join ' '
    $started = [DateTime]::UtcNow
    $result = [ordered]@{ Command = $display; Cwd = $WorkingDirectory; StartedUtc = $started.ToString('o')
        ExitCode = $null; TimedOut = $false; StdOut = ''; StdErr = '' }
    $info = New-Object Diagnostics.ProcessStartInfo
    $info.FileName = $File
    $info.Arguments = ($Arguments | ForEach-Object { ConvertTo-NativeArgument $_ }) -join ' '
    if ($File -match '\.(bat|cmd)$') {
        # Only Flutter/Dart batch entry points and literal arguments are used here.
        if ($File -match '[%"]' -or @($Arguments | Where-Object { $_ -match '[%"]' }).Count) {
            throw "Unsupported command-shell characters in $display"
        }
        $info.FileName = $env:ComSpec
        $info.Arguments = '/d /v:off /s /c "' + $display + '"'
    }
    $info.WorkingDirectory = $WorkingDirectory
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardOutput = $true
    $info.RedirectStandardError = $true
    $process = New-Object Diagnostics.Process
    $process.StartInfo = $info
    $sink = $null
    try {
        $null = $process.Start()
        $stderr = $process.StandardError.ReadToEndAsync()
        $stdout = if ($OutputFile) {
            $sink = [IO.File]::Open($OutputFile, [IO.FileMode]::Create)
            $process.StandardOutput.BaseStream.CopyToAsync($sink)
        } else { $process.StandardOutput.ReadToEndAsync() }
        $budget = [Math]::Max(0, ($TimeoutSeconds * 1000) - ([DateTime]::UtcNow - $started).TotalMilliseconds)
        if (!$process.WaitForExit([int]$budget)) {
            $result.TimedOut = $true
            # Stop this command and its children only. Never stop the shared ADB server.
            if ([IO.Path]::GetFileName($File) -ieq 'adb.exe') { $process.Kill() }
            else { & taskkill.exe /PID $process.Id /T /F 2>$null | Out-Null }
        }
        if ($process.HasExited) { $result.ExitCode = $process.ExitCode }
        if ($stderr.Wait(1000)) { $result.StdErr = $stderr.Result.TrimEnd() }
        if ($stdout.Wait(1000) -and !$OutputFile) { $result.StdOut = $stdout.Result.TrimEnd() }
    } catch {
        $result.StdErr = $_.Exception.Message
        if ($result.ExitCode -eq 0) { $result.ExitCode = $null }
    } finally {
        if ($sink) { $sink.Dispose() }
        $process.Dispose()
        if ($CommandJournal) {
            $entry = [ordered]@{ command = $display; workingDirectory = $WorkingDirectory
                startedUtc = $result.StartedUtc; exitCode = $result.ExitCode; timedOut = $result.TimedOut }
            ConvertTo-Json $entry -Compress | Add-Content -LiteralPath $CommandJournal -Encoding UTF8
        }
    }
    if (!$AllowFailure -and ($null -eq $result.ExitCode -or $result.ExitCode -ne 0 -or $result.TimedOut)) {
        $detail = if ($result.TimedOut) { "timed out after ${TimeoutSeconds}s" } else { "exit $($result.ExitCode)" }
        throw "$display ($detail)`n$($result.StdErr)`n$($result.StdOut)"
    }
    [pscustomobject]$result
}

function Invoke-TestAdb {
    param([string]$Adb, [string]$Serial, [string[]]$Command, [int]$TimeoutSeconds = 15, [switch]$AllowFailure, [string]$OutputFile)
    Invoke-TestTool -File $Adb -Arguments (@('-s', $Serial) + $Command) -TimeoutSeconds $TimeoutSeconds -AllowFailure:$AllowFailure -OutputFile $OutputFile
}

function Get-RunningEmulators([string]$Adb) {
    $devices = Invoke-TestTool -File $Adb -Arguments @('devices','-l')
    foreach ($line in ($devices.StdOut -split '\r?\n')) {
        if ($line -notmatch '^(emulator-\d+)\s+(\S+)') { continue }
        $id = $Matches[1]
        $state = $Matches[2]
        $name = $null
        if ($state -eq 'device') {
            # The console can return an empty result when the current account cannot read its auth token.
            $prop = Invoke-TestAdb $Adb $id @('shell','getprop','ro.boot.qemu.avd_name') -AllowFailure -TimeoutSeconds 5
            $name = $prop.StdOut.Trim()
        }
        if (!$name) {
            $console = Invoke-TestAdb $Adb $id @('emu','avd','name') -AllowFailure -TimeoutSeconds 5
            if ($console.ExitCode -eq 0 -and $console.StdOut -match '(?m)^([\w.-]+)\r?\nOK\s*$') { $name = $Matches[1] }
        }
        [pscustomobject]@{ Serial = $id; State = $state; Avd = $name; AdbDetails = $line }
    }
}

function Assert-InteractiveDesktop {
    $current = [Diagnostics.Process]::GetCurrentProcess()
    if (![Environment]::UserInteractive -or $current.SessionId -eq 0) {
        throw 'Launch this script in the signed-in Windows desktop session, for example from the VS Code terminal.'
    }
}

function Get-AndroidLogStart([string]$Adb, [string]$Serial) {
    $clock = Invoke-TestAdb $Adb $Serial @('shell','date','+%s.%N')
    if ($clock.StdOut -notmatch '^\d+\.\d{3,}$') { throw "Android clock returned $($clock.StdOut)." }
    $clock.StdOut.Substring(0, $clock.StdOut.IndexOf('.') + 4)
}

function Get-ReceiverLog([string]$Adb, [string]$Serial, [string]$Since, [string]$ReceiverPid) {
    $window = if ($Since) { @('-T', $Since) } else { @('-t','1000') }
    $filter = if ($ReceiverPid) { @("--pid=$ReceiverPid",'CCodec:I','ACodec:I','AndroidRuntime:E') }
    Invoke-TestAdb $Adb $Serial (@('logcat','-d','-v','epoch') + $window + @($filter | Where-Object { $_ }) + @('PC_TV_MIRROR:V','*:S'))
}

function Save-ReceiverScreenshot([string]$Adb, [string]$Serial, [string]$Path) {
    $null = Invoke-TestAdb $Adb $Serial @('exec-out','screencap','-p') -OutputFile $Path
    $stream = [IO.File]::OpenRead($Path)
    try {
        $header = New-Object byte[] 8
        if ($stream.Read($header, 0, 8) -ne 8 -or [BitConverter]::ToString($header) -ne '89-50-4E-47-0D-0A-1A-0A') {
            throw "ADB did not return a PNG screenshot: $Path"
        }
    } finally { $stream.Dispose() }
}

function Get-ReceiverPid([string]$Adb, [string]$Serial, [string]$ApplicationId) {
    $process = Invoke-TestAdb $Adb $Serial @('shell','pidof',$ApplicationId) -AllowFailure
    if ($process.StdOut -match '^\d+$') { $process.StdOut }
}

function Test-LocalTcp([string]$Address, [int]$Port) {
    $client = New-Object Net.Sockets.TcpClient
    try {
        $pending = $client.BeginConnect($Address, $Port, $null, $null)
        if (!$pending.AsyncWaitHandle.WaitOne(2000)) { return $false }
        $client.EndConnect($pending)
        $client.Connected
    } catch { $false } finally { $client.Dispose() }
}
