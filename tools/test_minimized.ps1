param([string]$Dir = 'C:\beauty_vcam_v1\build\app\Release')

Add-Type @"
using System;
using System.Text;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public class WinProbe {
    public delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);
    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr lParam);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassName(IntPtr hWnd, StringBuilder sb, int max);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hWnd);
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr hWnd, uint Msg, IntPtr wParam, IntPtr lParam);

    public static IntPtr FindByClass(uint target, string cls) {
        IntPtr found = IntPtr.Zero;
        EnumWindows((h, l) => {
            uint pid;
            GetWindowThreadProcessId(h, out pid);
            if (pid != target) return true;
            var sb = new StringBuilder(256);
            GetClassName(h, sb, 256);
            if (sb.ToString() == cls) { found = h; return false; }
            return true;
        }, IntPtr.Zero);
        return found;
    }
}
"@

$exe = Join-Path $Dir 'beauty_vcam.exe'
$grab = Join-Path $Dir 'grab_cam.exe'
$log = 'C:\beauty_vcam_v1\build\app\Release\logs\beauty_vcam.log'

Get-Process -Name beauty_vcam -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Seconds 3

$r = ([wmiclass]"Win32_Process").Create("`"$exe`" --minimized", $Dir)
$procId = [uint32]$r.ProcessId
"started pid    : $procId"

$hwnd = [IntPtr]::Zero
for ($i = 0; $i -lt 20; $i++) {
    Start-Sleep -Seconds 1
    $hwnd = [WinProbe]::FindByClass($procId, 'BeautyVcamPreview')
    if ($hwnd -ne [IntPtr]::Zero) { break }
}
"window handle  : $hwnd"
if ($hwnd -eq [IntPtr]::Zero) {
    "RESULT         : FAIL (window never created)"
    exit 1
}
"window visible : " + [WinProbe]::IsWindowVisible($hwnd) + "   (expected False for --minimized)"

& $grab 'C:\beauty_vcam_v1\logs\minimized_grab.bmp' 1500 960 720
"grab exit      : $LASTEXITCODE   (0 = frames were flowing while hidden)"

[void][WinProbe]::PostMessage($hwnd, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
Start-Sleep -Seconds 3

$alive = [bool](Get-Process -Id $procId -ErrorAction SilentlyContinue)
"process gone   : " + (-not $alive)
if ($alive) { Stop-Process -Id $procId -Force }

$marker = Select-String -LiteralPath $log -Pattern 'clean exit' -Encoding UTF8 -ErrorAction SilentlyContinue
"clean-exit log : " + $(if ($marker) { $marker[-1].Line.Trim() } else { 'NOT FOUND' })