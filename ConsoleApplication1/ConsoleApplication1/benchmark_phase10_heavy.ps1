# benchmark_phase10_heavy.ps1
# Phase 10 Automatic Strategy Execution — Heavy Benchmark
# Usage:
#   .\benchmark_phase10_heavy.ps1
#   .\benchmark_phase10_heavy.ps1 -N 5000 -Steps 500
#   .\benchmark_phase10_heavy.ps1 -N 10000 -Steps 1000 -Ranks 2,4,8
#
# Tests: flat vs --phase9+phase6b+phase8+phase10 at multiple MPI ranks
# Reports: runtime, adjustments made, effectiveness score, validation status.

param(
    [int]   $N        = 5000,
    [int]   $Steps    = 500,
    [int[]] $Ranks    = @(2, 4, 8, 16),
    [int]   $Repeats  = 1,
    [switch]$Verbose
)

$exe = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe"
if (-not (Test-Path $exe)) {
    Write-Error "Executable not found: $exe"; exit 1
}

function Extract-Block($lines, $header, $maxLines) {
    for ($i = $lines.Count-1; $i -ge 0; $i--) {
        if ($lines[$i] -match [regex]::Escape($header)) {
            return ($lines[$i..([math]::Min($i+$maxLines, $lines.Count-1))]) -join "`n"
        }
    }
    return ""
}

function Run-Sim($np, $extraFlags) {
    $argList = @("--auto-hex","--summary-only") + $extraFlags
    # For heavy workloads, benchmark_mode is set by --debug (N~1000) or by default (N=5000 uses MEDIUM internally).
    # Pass N and steps via environment or use the binary's defaults controlled by benchmark_mode.
    # Since the binary uses --debug for N=1000 and auto-tunes for MEDIUM/HEAVY, we pass --debug for small N.
    if ($N -le 1500) { $argList += "--debug" }

    $times = @()
    for ($r = 0; $r -lt $Repeats; $r++) {
        $out = & mpiexec -n $np $exe $argList 2>&1
        $lines = $out -split "`n"
        for ($i = $lines.Count-1; $i -ge 0; $i--) {
            if ($lines[$i] -match "total_runtime.*avg=([0-9.]+)") { $times += [double]$Matches[1]; break }
        }
        if ($Verbose) { $out | Write-Host }
    }
    $rt = if ($times) { ($times | Measure-Object -Average).Average } else { [double]::NaN }

    # Parse last [PHASE10_AUTOMATION]
    $out = & mpiexec -n $np $exe $argList 2>&1
    $lines = $out -split "`n"
    for ($i = $lines.Count-1; $i -ge 0; $i--) {
        if ($lines[$i] -match "total_runtime.*avg=([0-9.]+)") { $rt = [double]$Matches[1]; break }
    }

    $p10block = Extract-Block $lines "[PHASE10_AUTOMATION]" 15
    $scblock  = Extract-Block $lines "[STRATEGY_CONTROLLER]" 22

    $auto_adj="—"; $p6b_adj="—"; $p8_adj="—"; $p7pri="—"; $auto_valid="—"
    $cur_sync="—"; $cur_agg="—"; $restorations="—"; $eval_win="—"
    if ($p10block) {
        if ($p10block -match "automatic_adjustments=([^\r\n]+)")      { $auto_adj    = $Matches[1].Trim() }
        if ($p10block -match "phase6b_adjustments=([^\r\n]+)")        { $p6b_adj     = $Matches[1].Trim() }
        if ($p10block -match "phase8_adjustments=([^\r\n]+)")         { $p8_adj      = $Matches[1].Trim() }
        if ($p10block -match "phase7_priority=([^\r\n]+)")            { $p7pri       = $Matches[1].Trim() }
        if ($p10block -match "automation_validation=([^\r\n]+)")      { $auto_valid  = $Matches[1].Trim() }
        if ($p10block -match "current_sync_interval=([^\r\n]+)")      { $cur_sync    = $Matches[1].Trim() }
        if ($p10block -match "current_ghost_aggressiveness=([^\r\n]+)") { $cur_agg   = $Matches[1].Trim() }
        if ($p10block -match "restorations_to_default=([^\r\n]+)")    { $restorations= $Matches[1].Trim() }
        if ($p10block -match "evaluation_windows=([^\r\n]+)")         { $eval_win    = $Matches[1].Trim() }
    }

    $ctrl_valid="—"; $strategy="—"; $eff="—"; $ghost_bn="—"; $sync_bn="—"
    $act_count="—"; $lat="—"
    if ($scblock) {
        if ($scblock -match "controller_validation=([^\r\n]+)")         { $ctrl_valid = $Matches[1].Trim() }
        if ($scblock -match "selected_strategy=([^\r\n]+)")             { $strategy   = $Matches[1].Trim() }
        if ($scblock -match "controller_effectiveness_score=([^\r\n]+)") { $eff        = $Matches[1].Trim() }
        if ($scblock -match "ghost_bottleneck_detected=([^\r\n]+)")     { $ghost_bn   = $Matches[1].Trim() }
        if ($scblock -match "sync_bottleneck_detected=([^\r\n]+)")      { $sync_bn    = $Matches[1].Trim() }
        if ($scblock -match "strategy_action_count=([^\r\n]+)")         { $act_count  = $Matches[1].Trim() }
        if ($scblock -match "decision_to_action_latency=([^\r\n]+)")    { $lat        = $Matches[1].Trim() }
    }

    [PSCustomObject]@{
        np=$np; runtime_s=[math]::Round($rt,3); eval_win=$eval_win
        auto_adj=$auto_adj; p6b=$p6b_adj; p8=$p8_adj; p7_pri=$p7pri
        strategy=$strategy; eff_pct=$eff; ghost_bn=$ghost_bn; sync_bn=$sync_bn
        cur_sync=$cur_sync; agg=$cur_agg; restorations=$restorations
        act_count=$act_count; lat_win=$lat
        ctrl_v=$ctrl_valid; auto_v=$auto_valid
    }
}

Write-Host ""
Write-Host "================================================================"
Write-Host " PHASE 10 HEAVY BENCHMARK  (N=$N, steps=$Steps, repeats=$Repeats)"
Write-Host "================================================================"
Write-Host ""
Write-Host "  Executable : $exe"
Write-Host "  Ranks      : $($Ranks -join ', ')"
Write-Host "  Flags A    : flat (baseline)"
Write-Host "  Flags B    : --phase9 --phase6b --phase8 --phase10"
Write-Host ""

$flat_results = @{}
$combined_results = @()

foreach ($np in $Ranks) {
    Write-Host "  [np=$np] flat baseline..." -NoNewline
    $flat = Run-Sim $np @()
    $flat_results[$np] = $flat.runtime_s
    Write-Host " $($flat.runtime_s)s"

    Write-Host "  [np=$np] phase9+6b+8+10..." -NoNewline
    $combo = Run-Sim $np @("--phase9","--phase6b","--phase8","--phase10")
    $delta = if ($flat.runtime_s -gt 0) { [math]::Round(100.0*($combo.runtime_s - $flat.runtime_s)/$flat.runtime_s, 1) } else { "?" }
    Write-Host " $($combo.runtime_s)s  (delta=$delta%)"
    $combined_results += [PSCustomObject]@{
        np=$np
        flat_s=$flat.runtime_s
        p10_s=$combo.runtime_s
        delta_pct=$delta
        eval_win=$combo.eval_win
        auto_adj=$combo.auto_adj
        p6b=$combo.p6b
        p8=$combo.p8
        p7_pri=$combo.p7_pri
        strategy=$combo.strategy
        eff_pct=$combo.eff_pct
        ghost_bn=$combo.ghost_bn
        agg=$combo.agg
        ctrl_v=$combo.ctrl_v
        auto_v=$combo.auto_v
    }
}

Write-Host ""
Write-Host "=== RESULTS TABLE ==="
$combined_results | Format-Table np, flat_s, p10_s, delta_pct, eval_win, auto_adj, p6b, p8, p7_pri, strategy, eff_pct, ghost_bn, agg -AutoSize

Write-Host ""
Write-Host "=== VALIDATION ==="
$combined_results | Format-Table np, ctrl_v, auto_v -AutoSize

Write-Host ""
Write-Host "Notes:"
Write-Host "  delta_pct   : (p10_runtime - flat_runtime) / flat_runtime * 100"
Write-Host "  eff_pct     : controller_effectiveness_score (ghost_reduction + sync_skip %)"
Write-Host "  auto_adj    : total Phase 10 automatic adjustments made"
Write-Host "  p6b / p8    : adjustments to Phase 6B interval / Phase 8 min ghost fraction"
Write-Host "  agg         : current_ghost_aggressiveness (0=no shrink, higher=more aggressive)"
Write-Host "  ghost_bn    : was ghost exchange bottleneck detected?"
Write-Host "================================================================"
