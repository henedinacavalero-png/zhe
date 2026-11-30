param([int]$ProcessId)

Add-Type @"
using System;
using System.Text;
using System.Collections.Generic;
using System.Runtime.InteropServices;
public class WinEnum {
    public delegate bool EnumProc(IntPtr hWnd, IntPtr lParam);
    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumProc cb, IntPtr lParam);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassName(IntPtr hWnd, StringBuilder sb, int max);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetWindowTextW(IntPtr hWnd, StringBuilder sb, int max);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hWnd);

    public static List<string> ForProcess(uint target) {
        var list = new List<string>();
        EnumWindows((h, l) => {
            uint pid;
            GetWindowThreadProcessId(h, out pid);
            if (pid == target) {
                var cls = new StringBuilder(256);
                var txt = new StringBuilder(256);
                GetClassName(h, cls, 256);
                GetWindowTextW(h, txt, 256);
                list.Add(string.Format("hwnd=0x{0:X}  class='{1}'  visible={2}  title='{3}'",
                    h.ToInt64(), cls, IsWindowVisible(h), txt));
            }
            return true;
        }, IntPtr.Zero);
        return list;
    }
}
"@

$rows = [WinEnum]::ForProcess([uint32]$ProcessId)
"windows of pid ${ProcessId}: $($rows.Count)"
$rows | ForEach-Object { $_ }