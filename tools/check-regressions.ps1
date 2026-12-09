# check-regressions.ps1 -- regression self-test for donsole-t (Windows)
#
# Covers the automatable acceptance items from docs/TODO-regressions.md:
#   1) {"op":"session","state":...} passes the L2D state through unchanged
#      (working must stay working -- NOT collapsed into thinking)
#   2) an unchanged l2d/state file must not clobber a state set through the API
#   3) a rewritten l2d/state file still takes effect
#   4) a selection must not be painted by the Qt overlay in web mode
#      (snapshot must contain no Qt-drawn blue selection band)
#
# IMPORTANT: this starts the app the way users start it. When the session is
# elevated the app intentionally splits into a High pty host + a Medium GUI
# (the Medium GUI is what accepts Explorer drag & drop). The API named pipe is
# served by the GUI process, so the test connects to the pipe, not to the host
# process it started. Cleanup kills every donsole-t.exe whose command line
# mentions this run's temp dir.
#
# Needs full access: the confined token breaks QtWebEngine (Chromium STATUS_BREAKPOINT).
#
# Usage: powershell -ExecutionPolicy Bypass -File tools\check-regressions.ps1

param(
    [string]$Exe = '',
    [string]$QtBin = 'C:\Users\mark\Documents\deepseek-harness\default-workspace\.tool\Qt\6.9.3\msvc2022_64\bin',
    [int]$WaitStartupMs = 9000
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
if (-not $Exe) { $Exe = Join-Path $root 'build\Release\donsole-t.exe' }
if (-not (Test-Path $Exe)) { throw "exe not found: $Exe" }
if (Test-Path $QtBin) { $env:PATH = "$QtBin;$env:PATH" }

$fails = New-Object System.Collections.Generic.List[string]
function Check([string]$name, [bool]$cond, $detail = '') {
    if ($cond) {
        Write-Host "  ok    $name"
    } else {
        Write-Host "  FAIL  $name" -ForegroundColor Red
        [void]$fails.Add($name)
        if ($detail) { Write-Host ("        " + ($detail -replace "`n", "`n        ")) -ForegroundColor DarkYellow }
    }
}

function Get-PageMode($dbgJson) {
    if (-not $dbgJson) { return $null }
    try { return ($dbgJson | ConvertFrom-Json).mode } catch { return $null }
}

# stop every process (host and split GUI) that belongs to this run
function Stop-RunProcesses([string]$marker) {
    Get-CimInstance Win32_Process -Filter "Name='donsole-t.exe'" -ErrorAction SilentlyContinue |
        Where-Object { $_.CommandLine -and $_.CommandLine.Contains($marker) } |
        ForEach-Object { try { Stop-Process -Id $_.ProcessId -Force -ErrorAction Stop } catch {} }
}

$work = Join-Path $env:TEMP ('donsole-regress-' + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Force (Join-Path $work 'l2d') | Out-Null
$stateFile = Join-Path $work 'l2d\state'
Set-Content -Path $stateFile -Value 'idle' -Encoding ascii

$pipe = 'donsole-regress-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
$appErr = Join-Path $work 'app.err.txt'
$appOut = Join-Path $work 'app.out.txt'
$proc = Start-Process -FilePath $Exe -PassThru -RedirectStandardError $appErr -RedirectStandardOutput $appOut `
    -ArgumentList @('--dir', $work, '--socket', $pipe, '--geometry', '900x600')
Write-Host "start $Exe (pid=$($proc.Id)) dir=$work pipe=$pipe"

function Read-Line([System.IO.StreamReader]$r, [int]$timeoutMs = 5000) {
    try {
        $task = $r.ReadLineAsync()
        if (-not $task.Wait($timeoutMs)) { return $null }
        return $task.Result
    } catch { return $null }
}

$client = $null
$writer = $null
$reader = $null
try {
    # wait for the named pipe (served by the split GUI process)
    $deadline = (Get-Date).AddMilliseconds($WaitStartupMs + 25000)
    while ((Get-Date) -lt $deadline) {
        if ($proc.HasExited) { throw ("host exited early, code=" + $proc.ExitCode + "`n" + (Get-Content $appErr -Raw -ErrorAction SilentlyContinue)) }
        try {
            $client = New-Object System.IO.Pipes.NamedPipeClientStream('.', $pipe, [System.IO.Pipes.PipeDirection]::InOut)
            $client.Connect(400)
            break
        } catch {
            if ($client) { try { $client.Dispose() } catch {} ; $client = $null }
            Start-Sleep -Milliseconds 250
        }
    }
    if (-not $client) {
        throw ("cannot connect to pipe " + $pipe + "`n" + (Get-Content $appErr -Raw -ErrorAction SilentlyContinue))
    }
    $writer = New-Object System.IO.StreamWriter($client)
    $writer.AutoFlush = $true
    $reader = New-Object System.IO.StreamReader($client)
    Start-Sleep -Milliseconds $WaitStartupMs   # let the WebEngine page load

    function Send-Op([string]$json) {
        try {
            $writer.WriteLine($json)
            $line = Read-Line $reader 8000
            if (-not $line) { return $null }
            return $line | ConvertFrom-Json
        } catch { return $null }
    }

    function Get-DebugMode([string]$label) {
        $dbg = Send-Op '{"op":"l2d-debug"}'
        if (-not $dbg) { Check "$label (l2d-debug reply)" $false 'no reply'; return $null }
        return Get-PageMode $dbg.json
    }

    # ---- 1) session -> L2D pass-through ----
    foreach ($k in @('working', 'thinking', 'done', 'idle')) {
        $resp = Send-Op ('{"op":"session","name":"lead","state":"' + $k + '"}')
        $l2d = if ($resp) { $resp.l2d } else { $null }
        Check "session=$k echoes l2d=$k" ($resp -and $resp.op -eq 'session' -and $l2d -eq $k) ($resp | ConvertTo-Json -Compress)

        $mode = Get-DebugMode "  page mode after $k"
        Check "  page state is $k" ($mode -eq $k) "page mode=$mode"
    }

    # unknown state falls back to idle
    $resp = Send-Op '{"op":"session","state":"bogus"}'
    $l2d = if ($resp) { $resp.l2d } else { $null }
    Check "session=bogus falls back to idle" ($resp -and $l2d -eq 'idle') ($resp | ConvertTo-Json -Compress)

    # ---- 2) unchanged state file must not override the API state ----
    $null = Send-Op '{"op":"session","state":"working"}'
    Start-Sleep -Milliseconds 900
    $mode = Get-DebugMode '  page mode with stale state file'
    Check "stale l2d/state (idle) keeps API working" ($mode -eq 'working') "page mode=$mode"

    # ---- 3) a rewritten state file still applies ----
    Start-Sleep -Milliseconds 400
    Set-Content -Path $stateFile -Value 'thinking' -Encoding ascii
    Start-Sleep -Milliseconds 900
    $mode = Get-DebugMode '  page mode after state file rewrite'
    Check "rewritten l2d/state -> thinking works" ($mode -eq 'thinking') "page mode=$mode"

    # ---- 4) selection is not drawn by the Qt overlay ----
    $shot = Join-Path $work 'sel.png'
    $p2 = Start-Process -FilePath $Exe -PassThru -RedirectStandardError (Join-Path $work 'sel.err.txt') `
        -ArgumentList @('--dir', $work, '--socket', ($pipe + '-sel'), '--geometry', '900x600',
                        '--select', '2,3,6,30', '--snapshot', $shot)
    if (-not $p2.WaitForExit(40000)) { try { $p2.Kill() } catch {} }
    Check "selection snapshot created" (Test-Path $shot) $shot
    if (Test-Path $shot) {
        Add-Type -AssemblyName System.Drawing
        $bmp = [System.Drawing.Bitmap]::FromFile($shot)
        # The old overlay fill was QColor(120,170,255,110): blue clearly above red/green.
        # In web mode the selection is drawn by the page canvas, so the Qt snapshot
        # (wallpaper + overlay only) must not contain that band.
        $blueish = 0
        $samples = 0
        for ($y = 0; $y -lt $bmp.Height; $y += 7) {
            for ($x = 0; $x -lt $bmp.Width; $x += 7) {
                $c = $bmp.GetPixel($x, $y)
                $samples++
                if (($c.B - $c.R) -gt 40 -and ($c.B - $c.G) -gt 30 -and $c.B -gt 120) { $blueish++ }
            }
        }
        $bmp.Dispose()
        $ratio = if ($samples) { $blueish / $samples } else { 0 }
        $pct = [math]::Round($ratio * 100, 2)
        Check "snapshot has no Qt selection band (blue pixels ${pct}%)" ($ratio -lt 0.05) "blueish=$blueish samples=$samples"
    }
}
catch {
    Write-Host ("ERROR: " + $_.Exception.Message) -ForegroundColor Red
    [void]$fails.Add('harness error')
}
finally {
    if ($reader) { try { $reader.Dispose() } catch {} }
    if ($writer) { try { $writer.Dispose() } catch {} }
    if ($client) { try { $client.Dispose() } catch {} }
    Stop-RunProcesses $work
    $err = Get-Content $appErr -Raw -ErrorAction SilentlyContinue
    if ($err) { Write-Host "--- app stderr (tail) ---"; Write-Host ($err.Substring([math]::Max(0, $err.Length - 1200))) }
    Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
}

Write-Host ''
if ($fails.Count) {
    Write-Host ("{0} failed: {1}" -f $fails.Count, ($fails -join '; ')) -ForegroundColor Red
    exit 1
}
Write-Host 'all passed' -ForegroundColor Green
exit 0
