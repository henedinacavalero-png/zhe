param(
    [string]$Out = 'C:\beauty_vcam_v1\logs\screen.png',
    [int]$Left = 0, [int]$Top = 0, [int]$Width = 0, [int]$Height = 0
)

Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.Windows.Forms

$bounds = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
if ($Width -le 0) { $Width = $bounds.Width }
if ($Height -le 0) { $Height = $bounds.Height }

$bmp = New-Object System.Drawing.Bitmap $Width, $Height
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($Left, $Top, 0, 0, (New-Object System.Drawing.Size $Width, $Height))
$g.Dispose()
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()

"screen ${Width}x${Height} -> $Out"
"size = " + (Get-Item $Out).Length