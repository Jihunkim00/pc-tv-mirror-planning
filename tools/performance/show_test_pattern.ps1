[CmdletBinding()]
param(
    [ValidateRange(1,60)][int]$FramesPerSecond = 60,
    [ValidateRange(1,1800)][int]$MaximumSeconds = 180,
    [ValidateRange(0,16)][int]$ScreenIndex = 0
)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Windows.Forms,System.Drawing
$screens = [Windows.Forms.Screen]::AllScreens
if ($ScreenIndex -ge $screens.Length) { throw "Screen index $ScreenIndex is unavailable. Detected $($screens.Length) screens." }
$area = $screens[$ScreenIndex].WorkingArea
$form = New-Object Windows.Forms.Form
$form.Text = 'PC TV Mirror test pattern'
$form.StartPosition = 'Manual'
$width = [Math]::Min(620, $area.Width - 60)
$height = [Math]::Min(310, $area.Height - 80)
$form.Location = [Drawing.Point]::new(($area.Right - $width - 36), ($area.Bottom - $height - 64))
$form.ClientSize = [Drawing.Size]::new($width, $height)
$form.BackColor = [Drawing.Color]::FromArgb(19,25,36)
$font = New-Object Drawing.Font('Consolas', 40, [Drawing.FontStyle]::Bold)
$paint = New-Object Drawing.SolidBrush([Drawing.Color]::FromArgb(76,212,182))
$timer = New-Object Windows.Forms.Timer
$timer.Interval = [Math]::Round(1000 / $FramesPerSecond)
$clock = [Diagnostics.Stopwatch]::StartNew()
$script:frameNumber = 0
$form.Add_Paint({
    param($sender, $eventArgs)
    $script:frameNumber++
    $width = $sender.ClientSize.Width
    $height = $sender.ClientSize.Height
    $x = ($script:frameNumber * 9) % [Math]::Max(1, ($width - 80))
    $eventArgs.Graphics.DrawString(('FRAME {0:000000}' -f $script:frameNumber), $font, [Drawing.Brushes]::White, 24, 22)
    $eventArgs.Graphics.FillRectangle($paint, $x, [int]($height / 3), 80, [int]($height / 2))
})
$timer.Add_Tick({
    if ($clock.Elapsed.TotalSeconds -ge $MaximumSeconds) { $form.Close() }
    else { $form.Invalidate() }
})
try {
    $timer.Start()
    [Windows.Forms.Application]::Run($form)
} finally {
    $timer.Dispose()
    $paint.Dispose()
    $font.Dispose()
    $form.Dispose()
}
