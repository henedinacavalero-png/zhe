param([string]$Path)

Add-Type -AssemblyName System.Drawing
$bmp = [System.Drawing.Bitmap]::new($Path)
$W = $bmp.Width
$H = $bmp.Height

function Test-Black($c) { return ($c.R -lt 25) -and ($c.G -lt 25) -and ($c.B -lt 25) }

# column profile: fraction of black pixels in the vertical band that contains video
$runs = New-Object System.Collections.ArrayList
$inRun = $false
$start = 0
for ($x = 0; $x -lt $W; $x++) {
    $blackCount = 0
    for ($y = 0; $y -lt $H; $y += 2) {
        if (Test-Black ($bmp.GetPixel($x, $y))) { $blackCount++ }
    }
    $ratio = $blackCount / [math]::Ceiling($H / 2.0)
    $isBar = $ratio -gt 0.85
    if ($isBar -and -not $inRun) { $inRun = $true; $start = $x }
    elseif (-not $isBar -and $inRun) {
        $inRun = $false
        $null = $runs.Add([pscustomobject]@{ From = $start; To = $x - 1; Width = $x - $start })
    }
}
if ($inRun) { $null = $runs.Add([pscustomobject]@{ From = $start; To = $W - 1; Width = $W - $start }) }

"image ${W}x${H}"
"black column bands (ratio>0.85):"
foreach ($r in $runs) { "  x={0}..{1}  width={2}" -f $r.From, $r.To, $r.Width }

# vertical profile inside the widest non-black span
$videoLeft = 0
$videoRight = $W - 1
if ($runs.Count -ge 2) {
    $videoLeft = $runs[0].To + 1
    $videoRight = $runs[$runs.Count - 1].From - 1
}
$mid = [int](($videoLeft + $videoRight) / 2)
$firstRow = -1
$lastRow = -1
for ($y = 0; $y -lt $H; $y++) {
    if (-not (Test-Black ($bmp.GetPixel($mid, $y)))) {
        if ($firstRow -lt 0) { $firstRow = $y }
        $lastRow = $y
    }
}
$bmp.Dispose()

"video span x: $videoLeft..$videoRight  width=$($videoRight - $videoLeft + 1)"
"video span y: $firstRow..$lastRow  height=$($lastRow - $firstRow + 1)"
if (($lastRow - $firstRow) -gt 0) {
    "aspect = " + [math]::Round((($videoRight - $videoLeft + 1) / ($lastRow - $firstRow + 1)), 3)
}