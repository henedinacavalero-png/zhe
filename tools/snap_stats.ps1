# snap_stats.ps1 - objective stats for snapshot BMPs
#   mean R/G/B (colour cast), mean luma, gradient energy (detail/sharpness proxy)
# usage: powershell -File snap_stats.ps1 -Path a.bmp[,b.bmp,...]
param([string[]]$Path)

Add-Type -AssemblyName System.Drawing

function Load-Rgb([string]$file) {
    $bmp = [System.Drawing.Bitmap]::new($file)
    $w = $bmp.Width; $h = $bmp.Height
    $rect = [System.Drawing.Rectangle]::new(0, 0, $w, $h)
    $data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::ReadOnly,
                          [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $bytes = New-Object byte[] ($data.Stride * $h)
    [System.Runtime.InteropServices.Marshal]::Copy($data.Scan0, $bytes, 0, $bytes.Length)
    $bmp.UnlockBits($data)
    $stride = $data.Stride
    $bmp.Dispose()
    return [pscustomobject]@{ W = $w; H = $h; Stride = $stride; Data = $bytes }
}

function Stats($img) {
    $d = $img.Data; $s = $img.Stride; $w = $img.W; $h = $img.H
    $sr = 0.0; $sg = 0.0; $sb = 0.0; $sl = 0.0; $n = 0
    $grad = 0.0; $gn = 0
    for ($y = 0; $y -lt $h; $y += 2) {
        $row = $y * $s
        for ($x = 0; $x -lt $w; $x += 2) {
            $i = $row + $x * 4
            $b = $d[$i]; $g = $d[$i + 1]; $r = $d[$i + 2]
            $sr += $r; $sg += $g; $sb += $b
            $sl += 0.299 * $r + 0.587 * $g + 0.114 * $b
            $n++
            if ($x + 4 -lt $w -and $y + 2 -lt $h) {
                $j = $row + ($x + 4) * 4
                $k = ($y + 2) * $s + $x * 4
                $lr = 0.299 * $r + 0.587 * $g + 0.114 * $b
                $lr1 = 0.299 * $d[$j + 2] + 0.587 * $d[$j + 1] + 0.114 * $d[$j]
                $lr2 = 0.299 * $d[$k + 2] + 0.587 * $d[$k + 1] + 0.114 * $d[$k]
                $grad += [math]::Abs($lr1 - $lr) + [math]::Abs($lr2 - $lr)
                $gn++
            }
        }
    }
    [pscustomobject]@{
        MeanR = [math]::Round($sr / $n, 2)
        MeanG = [math]::Round($sg / $n, 2)
        MeanB = [math]::Round($sb / $n, 2)
        Luma = [math]::Round($sl / $n, 2)
        Gradient = [math]::Round($grad / $gn, 3)
    }
}

function MeanAbsDiff($a, $b) {
    if ($a.W -ne $b.W -or $a.H -ne $b.H) { return -1 }
    $d1 = $a.Data; $d2 = $b.Data; $s1 = $a.Stride; $s2 = $b.Stride
    $sum = 0.0; $n = 0
    for ($y = 0; $y -lt $a.H; $y += 2) {
        $r1 = $y * $s1; $r2 = $y * $s2
        for ($x = 0; $x -lt $a.W; $x += 2) {
            $i1 = $r1 + $x * 4; $i2 = $r2 + $x * 4
            for ($c = 0; $c -lt 3; $c++) {
                $sum += [math]::Abs([int]$d1[$i1 + $c] - [int]$d2[$i2 + $c])
                $n++
            }
        }
    }
    return [math]::Round($sum / $n, 2)
}

$paths = @()
foreach ($p0 in $Path) {
    foreach ($p1 in ($p0 -split ',')) {
        if ($p1 -ne '') { $paths += $p1 }
    }
}

$images = @{}
foreach ($p in $paths) {
    if (-not (Test-Path -LiteralPath $p)) { "MISSING $p"; continue }
    $img = Load-Rgb $p
    $st = Stats $img
    $images[$p] = $img
    "{0}  {1}x{2}  R={3} G={4} B={5}  luma={6}  gradient={7}" -f `
        (Split-Path $p -Leaf), $img.W, $img.H, $st.MeanR, $st.MeanG, $st.MeanB, $st.Luma, $st.Gradient
}

$keys = @($images.Keys)
for ($i = 0; $i -lt $keys.Count; $i++) {
    for ($j = $i + 1; $j -lt $keys.Count; $j++) {
        $d = MeanAbsDiff $images[$keys[$i]] $images[$keys[$j]]
        "diff  {0}  vs  {1} = {2}" -f (Split-Path $keys[$i] -Leaf), (Split-Path $keys[$j] -Leaf), $d
    }
}
