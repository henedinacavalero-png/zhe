param([string]$Path, [int]$Y = 150)

Add-Type -AssemblyName System.Drawing
$bmp = [System.Drawing.Bitmap]::new($Path)
$W = $bmp.Width
$H = $bmp.Height
"image ${W}x${H}  sampling row y=$Y"

$prevClass = ''
for ($x = 0; $x -lt $W; $x += 5) {
    $c = $bmp.GetPixel($x, $Y)
    $lum = [int](0.299 * $c.R + 0.587 * $c.G + 0.114 * $c.B)
    if ($lum -lt 20) { $cls = 'BLACK' }
    elseif ($lum -lt 60) { $cls = 'dark' }
    elseif ($lum -gt 200) { $cls = 'bright' }
    else { $cls = 'mid' }
    if ($cls -ne $prevClass) {
        "x={0,4}  RGB={1,3},{2,3},{3,3}  lum={4,3}  -> {5}" -f $x, $c.R, $c.G, $c.B, $lum, $cls
        $prevClass = $cls
    }
}
$bmp.Dispose()