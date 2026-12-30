# SPDX-FileCopyrightText: 2026 Filip Leonarski, Paul Scherrer Institute <filip.leonarski@psi.ch>
# SPDX-License-Identifier: GPL-3.0-only
#
# window.ps1 VIEWER MASTER_FILE PICTURE - jfjoch_viewer on Windows: it opens the file, shows the image, and ends when
# its window is closed. PICTURE gets the window as a .png. Fails when no image shows up within 90 s, which is seen by
# the marker of the beam centre, or when the viewer ends early or with an error.
param([string]$Viewer, [string]$File, [string]$Picture)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Drawing
Add-Type -ReferencedAssemblies System.Drawing @'
using System; using System.Drawing; using System.Runtime.InteropServices;
public static class Window {
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr window, out RECT r);
    [DllImport("user32.dll")] static extern bool PrintWindow(IntPtr window, IntPtr dc, uint flags);
    // The window itself, not the screen: Windows may have put something in front of it
    public static Bitmap Picture(IntPtr window) {
        RECT r;
        GetWindowRect(window, out r);
        var picture = new Bitmap(Math.Max(1, r.Right - r.Left), Math.Max(1, r.Bottom - r.Top));
        using (var g = Graphics.FromImage(picture)) {
            IntPtr dc = g.GetHdc();
            PrintWindow(window, dc, 2);   // PW_RENDERFULLCONTENT
            g.ReleaseHdc(dc);
        }
        return picture;
    }
    public static int Marker(Bitmap picture) {
        int n = 0, magenta = Color.Magenta.ToArgb();
        for (int y = 0; y < picture.Height; y++)
            for (int x = 0; x < picture.Width; x++)
                if (picture.GetPixel(x, y).ToArgb() == magenta) n++;
        return n;
    }
}
'@

$process = Start-Process $Viewer -ArgumentList "`"$((Resolve-Path $File).Path)`"" -PassThru
$null = $process.Handle   # without it the exit code is not kept
$marker = 0
for ($i = 0; $i -lt 30 -and $marker -eq 0; $i++) {
    Start-Sleep 3
    $process.Refresh()
    if ($process.HasExited) { throw "the viewer ended by itself, exit code $($process.ExitCode)" }
    if ($process.MainWindowHandle -eq 0) { continue }
    $image = [Window]::Picture($process.MainWindowHandle)
    $marker = [Window]::Marker($image)
    $image.Save([IO.Path]::Combine($PWD, $Picture))
}
"window '$($process.MainWindowTitle)', $marker pixels of the beam centre marker"
if ($marker -eq 0) { $process.Kill(); throw 'no image in the window' }
$null = $process.CloseMainWindow()
if (-not $process.WaitForExit(20000)) { $process.Kill(); throw 'the viewer does not end' }
if ($process.ExitCode -ne 0) { throw "exit code $($process.ExitCode)" }
