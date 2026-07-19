# ============================================================
# Phase 9 Heavy Benchmark Script
# Compares flat vs --phase9 vs --phase9 --phase8 at
# 2 / 4 / 8 / 16 MPI ranks with a larger workload.
# Usage:
#   .\benchmark_phase9_heavy.ps1
#   .\benchmark_phase9_heavy.ps1 -N 10000 -Steps 500
# ============================================================
param(
    [int]   $N      = 5000,   # particle count  (debug=1000, heavy=5000+)
    [int]   $Steps  = 200,    # simulation steps (debug=100, heavy=200+)
    [int[]] $Ranks  = @(2, 4, 8, 16)
)

$mpi = "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe"
$exe = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\ConsoleApplication1\x64\Release\ConsoleApplication1.exe"

function Get-Run($n, $extra) {
    $args_arr = @("--auto-hex", "--steps", $Steps, "--summary-only", "--N", $N) + $extra
    $lines = & $mpi -n $n $exe @args_arr 2>&1
    $rts = $lines | Select-String "\[MPI\] total_runtime.*avg=([0-9.]+)" | ForEach-Object {
        if ($_.Line -match "avg=([0-9.]+)") { [double]$Matches[1] } }
    $rt   = if ($rts) { $rts | Select-Object -Last 1 } else { -1.0 }
    $out  = $lines -join "`n"
    $intok = if ($out -match "integration_ok=yes") { "yes" } else { "NO" }
    $in_ctrl = $false; $last_ctrl = @()
    foreach ($l in $lines) {
        if ($l -match "^\[STRATEGY_CONTROLLER\]") { $in_ctrl = $true; $last_ctrl = @() }
        if ($in_ctrl) { $last_ctrl += $l }
        if ($in_ctrl -and $l -match "^controller_validation=") { $in_ctrl = $false }
    }
    $ctrl  = $last_ctrl -join "`n"
    $ev    = if ($ctrl -match "evaluation_windows=(\d+)")           { $Matches[1] } else { "" }
    $strat = if ($ctrl -match "selected_strategy=(\S+)")             { $Matches[1] } else { "" }
    $cv    = if ($ctrl -match "controller_validation=(\S+)")         { $Matches[1] } else { "" }
    $p8d   = if ($ctrl -match "phase8_decision=(\S+)")               { $Matches[1] } else { "" }
    $p6d   = if ($ctrl -match "phase6b_decision=(\S+)")              { $Matches[1] } else { "" }
    $p7d   = if ($ctrl -match "phase7_decision=(\S+)")               { $Matches[1] } else { "" }
    $gb    = if ($ctrl -match "ghost_bottleneck_detected=(\S+)")     { $Matches[1] } else { "" }
    $sb    = if ($ctrl -match "sync_bottleneck_detected=(\S+)")      { $Matches[1] } else { "" }
    $mb    = if ($ctrl -match "migration_bottleneck_detected=(\S+)") { $Matches[1] } else { "" }
    $fb    = if ($ctrl -match "force_bottleneck_detected=(\S+)")     { $Matches[1] } else { "" }
    $sc    = if ($ctrl -match "strategy_changes=(\d+)")              { $Matches[1] } else { "" }
    # Ghost reduction (from [ADAPTIVE_GHOST_REGION] if --phase8)
    $gred  = if ($out -match "ghost_region_reduction_percent=([0-9.]+)") { $Matches[1] } else { "" }
    return @{rt=$rt;int=$intok;ev=$ev;strat=$strat;cv=$cv;p8d=$p8d;p6d=$p6d;p7d=$p7d;
             gb=$gb;sb=$sb;mb=$mb;fb=$fb;sc=$sc;gred=$gred}
}

$stamp = Get-Date -Format "yyyy-MM-dd HH:mm"
Write-Host ""
Write-Host "================================================================"
Write-Host "Phase 9 Heavy Benchmark   N=$N  steps=$Steps   $stamp"
Write-Host "================================================================"
Write-Host ""

# --- Flat baseline ---
Write-Host "--- FLAT (no optimizations) ---"
$flat = @{}
foreach ($n in $Ranks) {
    $r = Get-Run $n @()
    $flat[$n] = $r.rt
    Write-Host ("  {0,2}PU  runtime={1,8:F3}s  int={2}" -f $n, $r.rt, $r.int)
}

Write-Host ""
Write-Host "--- --phase9 (controller, no behavior change) ---"
Write-Host ("  {0,-4} {1,8} {2,8} {3,8}  {4,-4} {5,-30} {6,-5} {7,-5}" -f "PU","flat_s","p9_s","delta%","eval","strategy","ghost","ctrl")
foreach ($n in $Ranks) {
    $r  = Get-Run $n @("--phase9")
    $ft = $flat[$n]
    $oh = if ($ft -gt 0) { "{0:+0.0;-0.0}%" -f (($r.rt - $ft)/$ft*100) } else { "n/a" }
    Write-Host ("  {0,2}PU  {1,8:F3}  {2,8:F3}  {3,8}  {4,-4} {5,-30} {6,-5} {7}" -f `
        $n,$ft,$r.rt,$oh,$r.ev,$r.strat,$r.gb,$r.cv)
    Write-Host ("        phase8_dec={0}" -f $r.p8d)
    Write-Host ("        phase7_dec={0}  mig_bn={1}" -f $r.p7d,$r.mb)
}

Write-Host ""
Write-Host "--- --phase9 --phase8 (controller + adaptive ghost) ---"
Write-Host ("  {0,-4} {1,8} {2,8} {3,8}  {4,-4} {5,-30} {6,-10} {7}" -f "PU","flat_s","p9p8_s","delta%","eval","strategy","ghost_red%","ctrl")
foreach ($n in $Ranks) {
    $r  = Get-Run $n @("--phase9","--phase8")
    $ft = $flat[$n]
    $oh = if ($ft -gt 0) { "{0:+0.0;-0.0}%" -f (($r.rt - $ft)/$ft*100) } else { "n/a" }
    Write-Host ("  {0,2}PU  {1,8:F3}  {2,8:F3}  {3,8}  {4,-4} {5,-30} {6,-10} {7}" -f `
        $n,$ft,$r.rt,$oh,$r.ev,$r.strat,$r.gred,$r.cv)
    Write-Host ("        phase8_dec={0}" -f $r.p8d)
}

Write-Host ""
Write-Host "--- --phase9 --phase6b (controller + adaptive sync) ---"
foreach ($n in $Ranks) {
    $r  = Get-Run $n @("--phase9","--phase6b")
    $ft = $flat[$n]
    $oh = if ($ft -gt 0) { "{0:+0.0;-0.0}%" -f (($r.rt - $ft)/$ft*100) } else { "n/a" }
    Write-Host ("  {0,2}PU  flat={1:F3}s  p9p6b={2:F3}s  {3}  strategy={4}  sync_bn={5}  phase6b_dec={6}  ctrl={7}" -f `
        $n,$ft,$r.rt,$oh,$r.strat,$r.sb,$r.p6d,$r.cv)
}

Write-Host ""
Write-Host "================================================================"
Write-Host "Expected: Phase 9 overhead < 2% of step time at all PU counts."
Write-Host "Controller should detect ghost bottleneck at higher PU counts"
Write-Host "and recommend phase8_ghost_reduction as primary strategy."
Write-Host "================================================================"
