# Move the standalone hardware panel to an arbitrary desktop position and take
# a screenshot, to prove it is a real top-level window (not an ImGui child
# clamped inside the main window).
param(
    [int]$X = 1360,
    [int]$Y = 540,
    [string]$Out = 'C:\beauty_vcam_v1\logs\hw_moved.png'
)

Add-Type -AssemblyName System.Drawing
Add-Type -AssemblyName System.Windows.Forms
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public class W2 {
    [DllImport("user32.dll", CharSet=CharSet.Unicode)]
    public static extern IntPtr FindWindow(string cls, string title);
    [DllImport("user32.dll")]
    public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint flags);
    [DllImport("user32.dll")]
    public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")]
    public static extern bool SetProcessDpiAwarenessContext(IntPtr ctx);
    [DllImport("user32.dll")]
    public static extern bool SetForegroundWindow(IntPtr h);
    [StructLayout(LayoutKind.Sequential)]
    public struct RECT { public int Left, Top, Right, Bottom; }
}
"@

[W2]::SetProcessDpiAwarenessContext([IntPtr](-4)) | Out-Null

$hw = [W2]::FindWindow('BeautyVcamHardwarePanel', [NullString]::Value)
$main = [W2]::FindWindow('BeautyVcamPreview', [NullString]::Value)
if ($hw -eq [IntPtr]::Zero) { "HW_WINDOW_NOT_FOUND"; exit 2 }
if ($main -eq [IntPtr]::Zero) { "MAIN_WINDOW_NOT_FOUND"; exit 3 }

$mr = New-Object W2+RECT
[W2]::GetWindowRect($main, [ref]$mr) | Out-Null
"main window : $($mr.Left),$($mr.Top) - $($mr.Right),$($mr.Bottom)"

$r = New-Object W2+RECT
[W2]::GetWindowRect($hw, [ref]$r) | Out-Null
"hw window   : $($r.Left),$($r.Top) - $($r.Right),$($r.Bottom)"

$w = $r.Right - $r.Left
$h = $r.Bottom - $r.Top
[W2]::SetWindowPos($hw, [IntPtr]::Zero, $X, $Y, $w, $h, 0x0004) | Out-Null   # SWP_NOZORDER
[W2]::SetForegroundWindow($hw) | Out-Null
Start-Sleep -Milliseconds 900

[W2]::GetWindowRect($hw, [ref]$r) | Out-Null
"hw moved to : $($r.Left),$($r.Top) - $($r.Right),$($r.Bottom)  (${w}x${h})"

$screen = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
$bmp = New-Object System.Drawing.Bitmap $screen.Width, $screen.Height
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen($screen.Location, [System.Drawing.Point]::Empty, $screen.Size)
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$g.Dispose()
$bmp.Dispose()
"shot: $Out ($($screen.Width)x$($screen.Height))"
exit 0
