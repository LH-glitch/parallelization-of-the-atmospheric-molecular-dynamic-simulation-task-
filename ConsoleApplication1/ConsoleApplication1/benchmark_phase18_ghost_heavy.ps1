# benchmark_phase18_ghost_heavy.ps1
# Phase 18: Ghost Communication Reduction Package — Benchmark Suite
# Tests 5 configs at 2/4/8/16 PU using N=50000, steps=1000 (HEAVY scale, --workload heavy).
# Runtime metric: [MPI] total_runtime avg=   (NOT best_runtime_s)
# Usage: .\benchmark_phase18_ghost_heavy.ps1 [-Ranks 2,4,8,16] [-Runs 3]

param(
    [int[]]$Ranks = @(2, 4, 8, 16),
    [int]$Runs    = 3
)

$exe = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe"
if (-not (Test-Path $exe)) { Write-Error "Exe not found: $exe"; exit 1 }

function GetLast($lines, $pat) {
    for ($i = $lines.Count - 1; $i -ge 0; $i--) {
        if ($lines[$i] -match $pat) { return $Matches[1] }
    }
    return "?"
}

function Run-One($np, $extra) {
    $out   = & mpiexec -n $np $exe --workload heavy --auto-hex --determinism-check --summary-only @extra 2>&1
    $lines = $out -split "`n"
    [pscustomobject]@{
        # Runtime
        rt              = [double](GetLast $lines "\[MPI\] total_runtime.*avg=([0-9.]+)")
        actual_steps    = (GetLast $lines "\[VERIFY_START\] actual_steps=([0-9]+)")
        # Ghost exchange timing
        ghost_time_s    = [double](GetLast $lines "timing_ghost_exchange_s=([0-9.]+)")
        # S1: Prefetch
        p18_enabled     = (GetLast $lines "^enabled=(yes|no)")
        s1_interval     = (GetLast $lines "prefetch_interval=([0-9]+)")
        s1_skipped      = [long](GetLast $lines "steps_skipped=([0-9]+)")
        s1_predicted    = [long](GetLast $lines "predicted_ghosts=([0-9]+)")
        s1_confirmed    = [long](GetLast $lines "confirmed_ghosts=([0-9]+)")
        s1_accuracy     = [double](GetLast $lines "prefetch_accuracy_percent=([0-9.]+)")
        s1_wasted_b     = [long](GetLast $lines "wasted_prefetch_bytes=([0-9]+)")
        # S2: Budget
        s2_budget_hits  = [long](GetLast $lines "budget_hits=([0-9]+)")
        s2_req_bytes    = [long](GetLast $lines "total_required_bytes=([0-9]+)")
        s2_opt_bytes    = [long](GetLast $lines "total_optional_bytes=([0-9]+)")
        s2_saved_bytes  = [long](GetLast $lines "bytes_saved_budget=([0-9]+)")
        s2_save_pct     = [double](GetLast $lines "save_percent=([0-9.]+)")
        s2_forced       = [long](GetLast $lines "safety_forced_sends=([0-9]+)")
        # S3: Compact
        s3_baseline_b   = [long](GetLast $lines "baseline_bytes=([0-9]+)")
        s3_compact_b    = [long](GetLast $lines "compact_bytes_estimate=([0-9]+)")
        s3_compact_pct  = [double](GetLast $lines "compact_saving_percent=([0-9.]+)")
        # S4: Reuse Cache
        s4_hits         = [long](GetLast $lines "cache_hits=([0-9]+)")
        s4_misses       = [long](GetLast $lines "cache_misses=([0-9]+)")
        s4_reuse_pct    = [double](GetLast $lines "reuse_rate_percent=([0-9.]+)")
        # S5: Aggressiveness
        s5_adjustments  = [long](GetLast $lines "aggr_adjustments=([0-9]+)")
        s5_fn_count     = [long](GetLast $lines "false_negative_neighbors=([0-9]+)")
        s5_aggressiveness = [double](GetLast $lines "current_aggressiveness=([0-9.]+)")
        s5_p8_min       = [double](GetLast $lines "phase8_ghost_region_min=([0-9.]+)")
        # S6: Decision Gate
        s6_mode         = (GetLast $lines "selected_mode=([a-z]+)")
        s6_net_est      = [double](GetLast $lines "gate_net_est_s=(-?[0-9.]+)")
        s6_confidence   = [double](GetLast $lines "gate_confidence=([0-9.]+)")
        # Overall Phase 18
        p18_net_s       = [double](GetLast $lines "net_benefit_s=(-?[0-9.]+)")
        p18_overhead_s  = [double](GetLast $lines "total_overhead_s=([0-9.]+)")
        p18_p10_adj     = [int](GetLast $lines "p10_adjustments=([0-9]+)")
        p18_valid       = (GetLast $lines "phase18_validation=(yes|NO)")
        p18_ghost_safe  = (GetLast $lines "ghost_safe=(yes|NO)")
        p18_fn_val      = [long](GetLast $lines "false_negative_neighbors=([0-9]+)")
        # Strategy controller
        p18_selected    = (GetLast $lines "phase18_selected=(yes|no)")
        p18_decision    = (GetLast $lines "phase18_decision=([a-z0-9_]+)")
        p10_auto        = [int](GetLast $lines "strategy_action_count=([0-9]+)")
        # Determinism
        det_ok          = (GetLast $lines "determinism_check=(pass|FAIL)")
    }
}

function Avg-Runs($np, $extra) {
    $rts=@(); $ghosts=@()
    $s1skip=@(); $s1pred=@(); $s1conf=@(); $s1acc=@(); $s1wast=@()
    $s2hits=@(); $s2req=@(); $s2opt=@(); $s2sav=@(); $s2pct=@(); $s2forc=@()
    $s3base=@(); $s3comp=@(); $s3pct=@()
    $s4hits=@(); $s4miss=@(); $s4pct=@()
    $s5adj=@(); $s5fn=@(); $s5aggr=@(); $s5min=@()
    $s6mode=@(); $s6net=@(); $s6conf=@()
    $p18net=@(); $p18ovh=@(); $p18adj=@(); $p18val=@(); $p18ghs=@()
    $p18sel=@(); $p18dec=@(); $dets=@()
    for ($r = 1; $r -le $Runs; $r++) {
        $d = Run-One $np $extra
        $rts    += $d.rt;    $ghosts += $d.ghost_time_s
        $s1skip += $d.s1_skipped; $s1pred += $d.s1_predicted; $s1conf += $d.s1_confirmed
        $s1acc  += $d.s1_accuracy; $s1wast += $d.s1_wasted_b
        $s2hits += $d.s2_budget_hits; $s2req += $d.s2_req_bytes; $s2opt += $d.s2_opt_bytes
        $s2sav  += $d.s2_saved_bytes; $s2pct += $d.s2_save_pct; $s2forc += $d.s2_forced
        $s3base += $d.s3_baseline_b; $s3comp += $d.s3_compact_b; $s3pct += $d.s3_compact_pct
        $s4hits += $d.s4_hits; $s4miss += $d.s4_misses; $s4pct += $d.s4_reuse_pct
        $s5adj  += $d.s5_adjustments; $s5fn += $d.s5_fn_count; $s5aggr += $d.s5_aggressiveness
        $s5min  += $d.s5_p8_min
        $s6mode += $d.s6_mode; $s6net += $d.s6_net_est; $s6conf += $d.s6_confidence
        $p18net += $d.p18_net_s; $p18ovh += $d.p18_overhead_s; $p18adj += $d.p18_p10_adj
        $p18val += $d.p18_valid; $p18ghs += $d.p18_ghost_safe
        $p18sel += $d.p18_selected; $p18dec += $d.p18_decision; $dets += $d.det_ok
    }
    $avg = { param($a) [math]::Round(($a | Measure-Object -Average).Average, 4) }
    $avgi = { param($a) [math]::Round(($a | Measure-Object -Average).Average, 0) }
    [pscustomobject]@{
        np          = $np
        avg_rt      = & $avg $rts
        min_rt      = [math]::Round(($rts | Measure-Object -Minimum).Minimum, 4)
        max_rt      = [math]::Round(($rts | Measure-Object -Maximum).Maximum, 4)
        ghost_s     = & $avg $ghosts
        s1_skipped  = & $avgi $s1skip
        s1_predicted= & $avgi $s1pred
        s1_confirmed= & $avgi $s1conf
        s1_accuracy = & $avg  $s1acc
        s1_wasted_b = & $avgi $s1wast
        s2_hits     = & $avgi $s2hits
        s2_req_b    = & $avgi $s2req
        s2_opt_b    = & $avgi $s2opt
        s2_saved_b  = & $avgi $s2sav
        s2_save_pct = & $avg  $s2pct
        s2_forced   = & $avgi $s2forc
        s3_base_b   = & $avgi $s3base
        s3_comp_b   = & $avgi $s3comp
        s3_save_pct = & $avg  $s3pct
        s4_hits     = & $avgi $s4hits
        s4_misses   = & $avgi $s4miss
        s4_reuse_pct= & $avg  $s4pct
        s5_adj      = & $avgi $s5adj
        s5_fn       = & $avgi $s5fn
        s5_aggr     = & $avg  $s5aggr
        s5_min      = & $avg  $s5min
        s6_mode     = ($s6mode | Select-Object -Last 1)
        s6_net_est  = & $avg  $s6net
        s6_conf     = & $avg  $s6conf
        p18_net_s   = & $avg  $p18net
        p18_ovh_s   = & $avg  $p18ovh
        p18_adj     = & $avgi $p18adj
        p18_valid   = ($p18val | Where-Object { $_ -eq "yes" }).Count -eq $Runs ? "yes" : "NO"
        ghost_safe  = ($p18ghs | Where-Object { $_ -eq "yes" }).Count -eq $Runs ? "yes" : "NO"
        p18_sel     = ($p18sel | Select-Object -Last 1)
        p18_dec     = ($p18dec | Select-Object -Last 1)
        det         = ($dets   | Where-Object { $_ -eq "pass" }).Count -eq $Runs ? "pass" : "FAIL"
    }
}

# Config definitions
# A: Baseline — no phases
# B: Phase 4 + Phase 8 (existing ghost optimizations only)
# C: Phase 18 alone (ghost package without prior phases)
# D: Full stack WITHOUT Phase 18
# E: Full stack WITH Phase 18
$configs = [ordered]@{
    "A_baseline"      = @()
    "B_p4_p8"         = @("--phase4","--phase8")
    "C_p18_only"      = @("--phase9","--phase18")
    "D_full_no_p18"   = @("--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14","--phase16","--phase17")
    "E_full_with_p18" = @("--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14","--phase16","--phase17","--phase18")
}

$all = [ordered]@{}

Write-Host ""
Write-Host ("=" * 120)
Write-Host "PHASE 18 GHOST COMMUNICATION REDUCTION BENCHMARK — $(Get-Date -Format 'yyyy-MM-dd HH:mm')  Runs=$Runs"
Write-Host "Exe: $exe"
Write-Host "N=50000  steps=1000  --workload heavy  (NOT hotspot)"
Write-Host ("=" * 120)

foreach ($cfg in $configs.GetEnumerator()) {
    Write-Host ""; Write-Host "--- Config $($cfg.Key) ---"
    $all[$cfg.Key] = @{}
    foreach ($np in $Ranks) {
        Write-Host "  np=$np  ..." -NoNewline
        $r = Avg-Runs $np $cfg.Value
        $all[$cfg.Key][$np] = $r
        Write-Host ("  avg_rt=$($r.avg_rt)s [$($r.min_rt)-$($r.max_rt)]" +
            "  ghost_s=$($r.ghost_s)" +
            "  s2_save=$($r.s2_save_pct)%  s3_save=$($r.s3_save_pct)%  s4_reuse=$($r.s4_reuse_pct)%" +
            "  ghost_safe=$($r.ghost_safe)  valid=$($r.p18_valid)  det=$($r.det)")
    }
}

$baseline = $all["A_baseline"]

Write-Host ""
Write-Host ("=" * 120)
Write-Host "TABLE 1: Runtime (actual_steps=1000, [MPI] total_runtime avg, --workload heavy)"
Write-Host ("-" * 120)
Write-Host ("{0,-22} {1,4} {2,10} {3,10} {4,10} {5,10} {6,12} {7,8}" -f `
    "Config","PU","avg_rt(s)","min_rt(s)","max_rt(s)","vs_A%","ghost_s","det")
Write-Host ("-" * 120)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]; $b = $baseline[$np]
        $delta = if ($b.avg_rt -gt 0) { [math]::Round(100*($r.avg_rt-$b.avg_rt)/$b.avg_rt,1) } else { "?" }
        Write-Host ("{0,-22} {1,4} {2,10} {3,10} {4,10} {5,10} {6,12} {7,8}" -f `
            $cfg.Key,$np,$r.avg_rt,$r.min_rt,$r.max_rt,"${delta}%",$r.ghost_s,$r.det)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 2: S1 Predictive Ghost Prefetch"
Write-Host ("-" * 120)
Write-Host ("{0,-22} {1,4} {2,10} {3,12} {4,12} {5,12} {6,8}" -f `
    "Config","PU","s1_skipped","s1_predicted","s1_confirmed","wasted_bytes","acc%")
Write-Host ("-" * 120)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]
        Write-Host ("{0,-22} {1,4} {2,10} {3,12} {4,12} {5,12} {6,8}" -f `
            $cfg.Key,$np,$r.s1_skipped,$r.s1_predicted,$r.s1_confirmed,$r.s1_wasted_b,$r.s1_accuracy)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 3: S2 Ghost Send Budget"
Write-Host ("-" * 120)
Write-Host ("{0,-22} {1,4} {2,10} {3,16} {4,16} {5,16} {6,8} {7,10}" -f `
    "Config","PU","hits","req_bytes","opt_bytes","saved_bytes","save%","forced")
Write-Host ("-" * 120)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]
        Write-Host ("{0,-22} {1,4} {2,10} {3,16} {4,16} {5,16} {6,8} {7,10}" -f `
            $cfg.Key,$np,$r.s2_hits,$r.s2_req_b,$r.s2_opt_b,$r.s2_saved_b,$r.s2_save_pct,$r.s2_forced)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 4: S3 Compact Packing (measurement only) + S4 Reuse Cache (measurement only)"
Write-Host ("-" * 120)
Write-Host ("{0,-22} {1,4} {2,16} {3,16} {4,8} {5,12} {6,12} {7,8}" -f `
    "Config","PU","s3_base_bytes","s3_compact_est","s3_save%","s4_hits","s4_misses","s4_reuse%")
Write-Host ("-" * 120)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]
        Write-Host ("{0,-22} {1,4} {2,16} {3,16} {4,8} {5,12} {6,12} {7,8}" -f `
            $cfg.Key,$np,$r.s3_base_b,$r.s3_comp_b,$r.s3_save_pct,$r.s4_hits,$r.s4_misses,$r.s4_reuse_pct)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 5: S5 Aggressiveness Guard + S6 Decision Gate + Phase 18 Validation"
Write-Host ("-" * 120)
Write-Host ("{0,-22} {1,4} {2,8} {3,8} {4,8} {5,8} {6,12} {7,12} {8,10} {9,8}" -f `
    "Config","PU","s5_adj","fn_count","s5_aggr","s5_p8min","s6_mode","gate_net","ghost_safe","valid")
Write-Host ("-" * 120)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]
        Write-Host ("{0,-22} {1,4} {2,8} {3,8} {4,8} {5,8} {6,12} {7,12} {8,10} {9,8}" -f `
            $cfg.Key,$np,$r.s5_adj,$r.s5_fn,$r.s5_aggr,$r.s5_min,$r.s6_mode,$r.s6_net_est,$r.ghost_safe,$r.p18_valid)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 6: Full Stack Comparison — D (no P18) vs E (with P18)"
Write-Host ("-" * 120)
Write-Host ("{0,-22} {1,4} {2,10} {3,10} {4,12} {5,12} {6,10} {7,10} {8,8}" -f `
    "Config","PU","avg_rt(s)","vs_A%","p18_net_s","ghost_s","save%","ghost_safe","det")
Write-Host ("-" * 120)
foreach ($cfgName in @("A_baseline","D_full_no_p18","E_full_with_p18")) {
    foreach ($np in $Ranks) {
        $r = $all[$cfgName][$np]; $b = $baseline[$np]
        $delta = if ($b.avg_rt -gt 0) { [math]::Round(100*($r.avg_rt-$b.avg_rt)/$b.avg_rt,1) } else { "?" }
        Write-Host ("{0,-22} {1,4} {2,10} {3,10} {4,12} {5,12} {6,10} {7,10} {8,8}" -f `
            $cfgName,$np,$r.avg_rt,"${delta}%",$r.p18_net_s,$r.ghost_s,$r.s2_save_pct,$r.ghost_safe,$r.det)
    }
    Write-Host ""
}

Write-Host ""
Write-Host ("=" * 120)
Write-Host "PHASE 18 GHOST COMMUNICATION REDUCTION BENCHMARK COMPLETE — $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host ("=" * 120)
