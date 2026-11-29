[CmdletBinding()]
param(
    [string]$ProjectRoot,
    [ValidateSet('android-x64','android-arm64','android-arm')][string]$AndroidTarget,
    [ValidateSet('Both','Receiver','Sender')][string]$App = 'Both',
    [ValidateRange(30,3600)][int]$BuildTimeoutSeconds = 900,
    [switch]$RefreshDependencies,
    [switch]$LegacyCoroutineToolset,
    [string]$OutputDirectory
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/local_test.ps1"
if (!$ProjectRoot) { $ProjectRoot = $LocalProjectRoot }
$project = Get-TestProject $ProjectRoot
$buildVolume = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($project.Root))
$freeBytes = $buildVolume.AvailableFreeSpace
if ($freeBytes -lt 10000000000) {
    throw "Release build requires at least 10 GB of available space on $($buildVolume.Name)."
}
if ($freeBytes -lt 20000000000) {
    Write-Warning "Only $([math]::Round($freeBytes / 1000000000, 1)) GB remains on $($buildVolume.Name)."
}
$flutter = Resolve-TestTool flutter
$pub = if (!$RefreshDependencies) { '--no-pub' }
$result = [ordered]@{ ReceiverApk = $null; SenderExe = $null; BuildMode = 'release' }
if ($OutputDirectory) { $null = New-Item -ItemType Directory -Path $OutputDirectory -Force }
if ($App -ne 'Sender') {
    if (!(Test-Path -LiteralPath (Join-Path $project.Receiver 'android/key.properties'))) {
        throw 'The existing Android release build requires local android/key.properties and its signing key.'
    }
    $argsToRun = @('build','apk','--release') + @($pub | Where-Object { $_ })
    if ($AndroidTarget) { $argsToRun += @('--target-platform',$AndroidTarget) }
    Write-Host 'Building the Android TV Receiver release APK.'
    $build = Invoke-TestTool -File $flutter -Arguments $argsToRun -WorkingDirectory $project.Receiver -TimeoutSeconds $BuildTimeoutSeconds -AllowFailure
    if ($OutputDirectory) { @($build.StdOut, $build.StdErr) | Set-Content (Join-Path $OutputDirectory 'receiver-build.log') -Encoding UTF8 }
    if ($build.ExitCode -ne 0 -or $build.TimedOut) { throw "Android release build failed: $($build.Command)`n$($build.StdErr)`n$($build.StdOut)" }
    $result.ReceiverApk = (Resolve-Path -LiteralPath (Join-Path $project.Receiver 'build/app/outputs/flutter-apk/app-release.apk')).Path
}
if ($App -ne 'Receiver') {
    Write-Host 'Building the Windows Sender release executable.'
    $argsToRun = @('build','windows','--release') + @($pub | Where-Object { $_ })
    $previousCl = $env:CL
    try {
        if ($LegacyCoroutineToolset) {
            $env:CL = ($previousCl + ' /D_SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS').Trim()
        }
        $build = Invoke-TestTool -File $flutter -Arguments $argsToRun -WorkingDirectory $project.Sender -TimeoutSeconds $BuildTimeoutSeconds -AllowFailure
    } finally { $env:CL = $previousCl }
    if ($OutputDirectory) { @($build.StdOut, $build.StdErr) | Set-Content (Join-Path $OutputDirectory 'sender-build.log') -Encoding UTF8 }
    if ($build.ExitCode -ne 0 -or $build.TimedOut) { throw "Windows release build failed: $($build.Command)`n$($build.StdErr)`n$($build.StdOut)" }
    if ($build.StdOut -notmatch ('(?im)Built\s+([^\r\n]+[\\/]' + [regex]::Escape($project.Binary) + ')\s*$')) {
        throw "Flutter did not report the $($project.Binary) release path."
    }
    $result.SenderExe = (Resolve-Path -LiteralPath (Join-Path $project.Sender $Matches[1])).Path
}
[pscustomobject]$result
