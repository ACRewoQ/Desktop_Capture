<#
.SYNOPSIS
  Checks the fixes for "the mouse pointer and the desktop stutter during a game until capd is killed" (2026-12-27)
  without showing anything on the screen or playing anything.

.DESCRIPTION
  Builds Release (capd, mixd, dc-cli, dc-vcam-probe, dc-gpu-contention) unless -NoBuild, then:

    1. The virtual camera captures the screen only while an app reads it. A test mixd (port 47900, fake audio
       devices, no profiles) with /video/vcam/mix = 1 and capd following it:
         - nobody reads the camera: no screen capture (source 1 not "ok"), camera "waiting"
         - dc-vcam-probe reads the camera (no window): the capture starts, camera "active"
         - the probe stops: capd releases the mix within about 6 s and the capture closes
       Skipped when another capd runs: the camera's shared memory is the same for every capd on the PC.
    2. Only with -GpuLoad: dc-gpu-contention measures how regularly DWM composes (a 1x1 fully transparent window)
       under an off-screen GPU load like an uncapped game, with the old and the new way of capturing. The load keeps
       the GPU's queue busy on only a few of its cores; the GPU's board power is read 20 times a second and the load
       stops at once above -MaxWatts (default 280, at most 300: Reo's limit for tests on his PC). It can still slow
       the PC's own rendering while it runs (about 1.5 minutes): use it only when the PC is not in use.

  Writes build\capture-load\<time>\report.md and prints it.

.EXAMPLE
  .\scripts\capture-load-check.ps1                 # build, camera check (nothing visible, no GPU load)
  .\scripts\capture-load-check.ps1 -NoBuild -GpuLoad
#>
param(
    [switch]$NoBuild,
    [switch]$GpuLoad,
    [double]$Seconds = 10,
    [int]$Rounds = 2,
    [ValidateRange(1, 300)][double]$MaxWatts = 280
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Set-Location $root
if (-not $NoBuild) {
    cmake --preset windows | Out-Null
    cmake --build --preset windows-release --target capd mixd dc-cli dc-vcam-probe dc-gpu-contention
    if ($LASTEXITCODE -ne 0) { throw 'build failed' }
}
$bin = Join-Path $root 'build/windows'
$mixd = Join-Path $bin 'apps/mixd/Release/mixd.exe'
$capd = Join-Path $bin 'apps/capd/Release/capd.exe'
$cli = Join-Path $bin 'tools/dc_cli/Release/dc-cli.exe'
$probe = Join-Path $bin 'tools/vcam_probe/Release/dc-vcam-probe.exe'
$contention = Join-Path $bin 'tools/gpu_contention/Release/dc-gpu-contention.exe'
$port = 47900
$out = Join-Path $root "build/capture-load/$((Get-Date).ToString('yyyyMMdd_HHmmss'))"
New-Item -ItemType Directory -Force -Path $out | Out-Null

$report = @("# Capture load check, $(Get-Date -Format 'yyyy-MM-dd HH:mm')", '')
$failures = @()
function Note([string]$line) { Write-Host $line; $script:report += $line }
function Check([bool]$ok, [string]$what) {
    if ($ok) { Write-Host "  OK   $what" -ForegroundColor Green; $script:report += "- OK $what" }
    else { Write-Host "  FAIL $what" -ForegroundColor Red; $script:report += "- **FAIL** $what"; $script:failures += $what }
}
function Get-Param([string]$path) {
    $line = & $cli --port $port snapshot $path 2>$null | Where-Object { $_ -like "$path = *" } | Select-Object -First 1
    if (-not $line) { return $null }
    return ($line -replace '^[^=]+= ', '').Trim('"')
}
function Set-Param([string]$path, $value) {
    $r = & $cli --port $port set $path $value 2>&1
    if ($LASTEXITCODE -ne 0) { Write-Warning "set $path $value : $r" }
}
function Wait-Until([scriptblock]$cond, [double]$seconds) {
    $end = (Get-Date).AddSeconds($seconds)
    while ((Get-Date) -lt $end) { if (& $cond) { return $true }; Start-Sleep -Milliseconds 250 }
    return [bool](& $cond)
}
function Capd-Log { if (Test-Path $capdLog) { Get-Content $capdLog } else { @() } }

# --- 1. virtual camera: capture only while an app reads it ---------------------------------------------------------
$report += '', '## Virtual camera: screen capture only while an app reads it', ''
$capdLog = Join-Path $out 'capd.log'
$installed = Join-Path $env:ProgramData 'DesktopCapture\vcam\current.txt'
if (Get-Process capd -ErrorAction SilentlyContinue) {
    Note '- skipped: another capd is running (the camera is shared with it)'
} elseif (-not (Test-Path $installed)) {
    Note "- skipped: the virtual camera is not installed ($installed)"
} else {
    $mixdProc = Start-Process -FilePath $mixd -PassThru -WindowStyle Hidden `
        -ArgumentList '--port', $port, '--fake-devices', '--shm-suffix', 'dccapload', '--no-discovery', '--no-profiles',
                      '--no-plugins', '--no-hotkeys' `
        -RedirectStandardOutput (Join-Path $out 'mixd.log') -RedirectStandardError (Join-Path $out 'mixd.err')
    $stopName = "DesktopCapture-capload-stop-$PID"
    $stop = New-Object System.Threading.EventWaitHandle($false, [System.Threading.EventResetMode]::ManualReset, $stopName)
    $capdProc = $null
    try {
        Check (Wait-Until { (Get-Param '/video/vcam/mix') -ne $null } 15) 'test mixd answers'
        Set-Param '/video/vcam/mix' 1
        $capdProc = Start-Process -FilePath $capd -PassThru -WindowStyle Hidden `
            -ArgumentList 'serve', '--port', $port, '--shm-suffix', 'dccapload', '--stop-event', $stopName `
            -RedirectStandardOutput $capdLog -RedirectStandardError (Join-Path $out 'capd.err')
        Check (Wait-Until { (Get-Param '/video/vcam/state') -eq 'waiting' } 15) "camera waiting while nobody reads it ($(Get-Param '/video/vcam/state'))"
        Start-Sleep -Seconds 5
        $idle = Get-Param '/video/source/1/state'
        Check ($idle -ne 'ok') "no screen capture while nobody reads the camera (source 1: $idle)"
        Check (-not ((Capd-Log) -match 'an app reads the camera')) 'capd did not start the mix'

        $probeLog = Join-Path $out 'probe.log'
        $p = Start-Process -FilePath $probe -PassThru -WindowStyle Hidden -RedirectStandardOutput $probeLog `
            -ArgumentList 'mf', '--name', '"Desktop Capture Camera"', '--seconds', '8'
        $t0 = Get-Date
        $capturing = Wait-Until { (Get-Param '/video/source/1/state') -eq 'ok' } 6
        $startS = ((Get-Date) - $t0).TotalSeconds
        Start-Sleep -Seconds 1
        $active = Get-Param '/video/vcam/state'
        $p.WaitForExit(30000) | Out-Null
        $r = Get-Content $probeLog -ErrorAction SilentlyContinue | Where-Object { $_ -match '^RESULT' } | Select-Object -Last 1
        Note "  probe: $r"
        Check $capturing ("the screen capture starts when an app reads the camera ({0:N1} s after the probe started)" -f $startS)
        Check ($active -eq 'active') "camera active while read ($active)"
        Check ([bool]((Capd-Log) -match 'an app reads the camera')) 'capd took the mix for the reading app'
        Check ($r -match 'frames=(\d+)' -and [int]$Matches[1] -gt 100) 'the probe got frames'

        $released = Wait-Until { [bool]((Capd-Log) -match 'no app reads the camera') } 12
        Check $released 'capd released the mix after the app stopped reading'
        $closed = Wait-Until { (Get-Param '/video/source/1/state') -ne 'ok' } 8
        Check $closed "the screen capture stopped (source 1: $(Get-Param '/video/source/1/state'))"
        Check ((Get-Param '/video/vcam/state') -eq 'waiting') "camera waiting again ($(Get-Param '/video/vcam/state'))"
    } finally {
        $stop.Set() | Out-Null
        if ($capdProc -and -not $capdProc.WaitForExit(10000)) { Stop-Process -Id $capdProc.Id -Force -ErrorAction SilentlyContinue }
        $stop.Dispose()
        Stop-Process -Id $mixdProc.Id -Force -ErrorAction SilentlyContinue
    }
    $report += '', '```', ((Capd-Log) | Select-Object -Last 15), '```'
}

# --- 2. DWM timing under a GPU load ---------------------------------------------------------------------------------
$report += '', '## DWM composition under a GPU load (dc-gpu-contention)', ''
if (-not $GpuLoad) {
    Note '- not run (needs -GpuLoad; the load slows the PC while it runs)'
} else {
    $lines = & $contention --seconds $Seconds --rounds $Rounds --max-watts $MaxWatts 2>&1 | ForEach-Object { "$_" }
    $code = $LASTEXITCODE
    $report += '```', $lines, '```'
    $lines | ForEach-Object { Write-Host "  $_" }
    $res = @{}
    $peak = $null
    foreach ($l in $lines) {
        if ($l -match '^RESULT case=(\S+) n=\d+ late=([0-9.]+)') {
            $case = $Matches[1]
            if (-not $res.ContainsKey($case)) { $res[$case] = @() }
            $res[$case] += [double]$Matches[2]
        } elseif ($l -match '^RESULT power peak_w=([0-9.]+) limit_w=([0-9.]+) readings="([^"]*)" stopped=(\d)') {
            $peak = [double]$Matches[1]
            Note ("  GPU power: highest reading {0:N0} W (limit {1} W, {2}){3}" -f $peak, $Matches[2], $Matches[3],
                $(if ($Matches[4] -eq '1') { ', the guard stopped the load' } else { '' }))
        }
    }
    Check ($null -ne $peak -and $peak -le 300) 'the GPU stayed at or below 300 W'
    Check ($code -eq 0) "dc-gpu-contention ran without errors (exit $code)"
    if ($res.ContainsKey('load+old') -and $res.ContainsKey('load+new')) {
        $old = ($res['load+old'] | Measure-Object -Average).Average
        $new = ($res['load+new'] | Measure-Object -Average).Average
        $base = if ($res.ContainsKey('load')) { $res['load'][0] } else { 0 }
        Note ("  late frames: load alone {0:N2} %, load + old capture {1:N2} %, load + new capture {2:N2} %" -f $base, $old, $new)
        Check ($new -le [Math]::Max($old, $base + 0.5)) 'the new capture does not make DWM later than the old one'
    }
}

$report += ''
if ($failures.Count -eq 0) { $report += '**All checks passed.**' } else { $report += "**$($failures.Count) check(s) failed.**" }
$md = Join-Path $out 'report.md'
$report | Set-Content -Encoding UTF8 $md
Write-Host "`nreport: $md"
if ($failures.Count -eq 0) { Write-Host 'ALL CHECKS PASSED' -ForegroundColor Green; exit 0 }
Write-Host "$($failures.Count) CHECK(S) FAILED" -ForegroundColor Red
exit 1
