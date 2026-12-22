# Picture of the smoke run's own window (PrintWindow: works behind other windows; not minimised). -Run <folder of start.ps1>
param([Parameter(Mandatory)][string]$Run, [string]$Out = '', [string]$Press = '', [double]$Wait = 0)
$ErrorActionPreference = 'Stop'
if ($Press) { [IO.File]::AppendAllText((Join-Path $Run 'input.txt'), "0:$Press;") }   # one press, then the picture
if ($Wait -gt 0) { Start-Sleep -Milliseconds ([int]($Wait * 1000)) }
$id = [int](Get-Content (Join-Path $Run 'pid.txt'))
$p = Get-Process -Id $id -ErrorAction SilentlyContinue
if (-not $p) { 'GAME IS NOT RUNNING'; exit 1 }
Add-Type -AssemblyName System.Drawing
Add-Type @'
using System; using System.Runtime.InteropServices;
public static class SmokeWin {
  [StructLayout(LayoutKind.Sequential)] public struct R { public int l, t, r, b; }
  [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out R r);
  [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint f);
  [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
}
'@
[void][SmokeWin]::SetProcessDPIAware()
$r = New-Object SmokeWin+R
[void][SmokeWin]::GetClientRect($p.MainWindowHandle, [ref]$r)
if ($r.r -le 0) { 'no window yet'; exit 0 }
$bmp = New-Object Drawing.Bitmap $r.r, $r.b
$g = [Drawing.Graphics]::FromImage($bmp); $dc = $g.GetHdc()
[void][SmokeWin]::PrintWindow($p.MainWindowHandle, $dc, 3)   # client area, full content
$g.ReleaseHdc($dc); $g.Dispose()
$small = New-Object Drawing.Bitmap $bmp, 960, ([int](960 * $r.b / $r.r))
if (-not $Out) { $Out = Join-Path $Run ('shot_{0}.png' -f (Get-Date -Format 'HHmmss')) }
$small.Save($Out, [Drawing.Imaging.ImageFormat]::Png); $bmp.Dispose(); $small.Dispose()
"$Out  ($($r.r)x$($r.b))"
