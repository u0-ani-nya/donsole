# diag-render.ps1 -- temporary: is the page actually visible on screen?
# Starts one donsole-t window, waits, snapshots the SCREEN region, and asks the
# page for its own metrics over the named-pipe API. ASCII only (PS 5.1 reads
# scripts as ANSI).

param(
    [string]$Exe = 'C:\Users\mark\Documents\deepseek-harness\default-workspace\donsole-up\dist\donsole-t.exe',
    [string]$Out = 'C:\Users\mark\Documents\deepseek-harness\default-workspace\donsole-up\build\shots\screen-check.png',
    [int]$WaitMs = 9000
)

$ErrorActionPreference = 'Continue'
Add-Type -AssemblyName System.Drawing
Add-Type @'
using System;
using System.Runtime.InteropServices;
public class Scr {
  [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
  [DllImport("user32.dll")] public static extern bool SetWindowPos(IntPtr h, IntPtr after, int x, int y, int cx, int cy, uint flags);
  [DllImport("user32.dll")] public static extern IntPtr GetDC(IntPtr h);
  [DllImport("user32.dll")] public static extern int ReleaseDC(IntPtr h, IntPtr dc);
  [DllImport("gdi32.dll")] public static extern bool BitBlt(IntPtr dst, int x, int y, int w, int h, IntPtr src, int sx, int sy, uint rop);
}
'@

$work = Join-Path $env:TEMP ('donsole-diag-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Force (Join-Path $work 'l2d') | Out-Null
Set-Content (Join-Path $work 'l2d\state') 'idle' -Encoding ascii
$pipe = 'donsole-diag-' + [guid]::NewGuid().ToString('N').Substring(0, 8)

Write-Host "exe=$Exe"
Write-Host "dir=$work pipe=$pipe"

$p = Start-Process -FilePath $Exe -PassThru -ArgumentList @(
    '--no-split', '--dir', $work, '--socket', $pipe, '--geometry', '1000x700'
)
Start-Sleep -Milliseconds $WaitMs
if ($p.HasExited) { Write-Host "APP EXITED code=$($p.ExitCode)"; exit 1 }
$proc = Get-Process -Id $p.Id
Write-Host "hwnd=$($proc.MainWindowHandle) title=$($proc.MainWindowTitle)"

# bring it to (40,40) and capture the real screen
[void][Scr]::SetWindowPos($proc.MainWindowHandle, [IntPtr]::Zero, 40, 40, 1000, 700, 0x0040)
[void][Scr]::SetForegroundWindow($proc.MainWindowHandle)
Start-Sleep -Milliseconds 1500
$bmp = New-Object System.Drawing.Bitmap(1000, 700)
$g = [System.Drawing.Graphics]::FromImage($bmp)
$dst = $g.GetHdc()
$src = [Scr]::GetDC([IntPtr]::Zero)
$ok = [Scr]::BitBlt($dst, 0, 0, 1000, 700, $src, 40, 40, 0x00CC0020)
[void][Scr]::ReleaseDC([IntPtr]::Zero, $src)
$g.ReleaseHdc($dst)
$g.Dispose()
$bmp.Save($Out, [System.Drawing.Imaging.ImageFormat]::Png)
$bmp.Dispose()
Write-Host "bitblt=$ok saved=$Out"

# ask the page
try {
    $cli = New-Object System.IO.Pipes.NamedPipeClientStream('.', $pipe, [System.IO.Pipes.PipeDirection]::InOut)
    $cli.Connect(4000)
    $wr = New-Object System.IO.StreamWriter($cli)
    $wr.AutoFlush = $true
    $rd = New-Object System.IO.StreamReader($cli)
    $wr.WriteLine('{"op":"l2d-debug"}')
    $task = $rd.ReadLineAsync()
    if ($task.Wait(5000)) { Write-Host "debug=$($task.Result)" } else { Write-Host "debug=TIMEOUT" }
} catch {
    Write-Host "pipe error: $($_.Exception.Message)"
}

if (-not $p.HasExited) { $p.Kill(); $p.WaitForExit(3000) | Out-Null }
Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
