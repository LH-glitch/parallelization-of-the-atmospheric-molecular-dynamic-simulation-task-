# benchmark_phase16_heavy.ps1
# Phase 16: Multi-Strategy Decision Engine — Benchmark Suite
# Tests 5 configs at 2/4/8/16 PU using N=50000, steps=1000 (HEAVY scale, hotspot workload).
# Runtime metric: [MPI] total_runtime avg=   (NOT best_runtime_s)
# Usage: .\benchmark_phase16_heavy.ps1 [-Ranks 2,4,8,16] [-Runs 3] [-Workload hotspot]

param(
    [int[]]$Ranks    = @(2, 4, 8, 16),
    [int]$Runs       = 3,
    [string]$Workload = "hotspot"   # "hotspot" or "storm"
)

$exe = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe"
if (-not (Test-Path $exe)) { Write-Error "Exe not found: $exe"; exit 1 }

if ($Workload -notin @("hotspot","storm")) {
    Write-Error "--Workload must be 'hotspot' or 'storm'"; exit 1
}

function GetLast($lines, $pat) {
    for ($i = $lines.Count - 1; $i -ge 0; $i--) {
        if ($lines[$i] -match $pat) { return $Matches[1] }
    }
    return "?"
}

function Run-One($np, $extra) {
    $out   = & mpiexec -n $np $exe --workload $Workload --auto-hex --determinism-check --summary-only @extra 2>&1
    $lines = $out -split "`n"
    [pscustomobject]@{
        rt              = [double](GetLast $lines "\[MPI\] total_runtime.*avg=([0-9.]+)")
        actual_steps    = (GetLast $lines "\[VERIFY_START\] actual_steps=([0-9]+)")
        init_cv         = [double](GetLast $lines "initial_load_cv=([0-9.]+)")
        final_cv        = [double](GetLast $lines "final_load_cv=([0-9.]+)")
        hs_valid        = (GetLast $lines "hotspot_validation=(yes|NO)")
        p16_enabled     = (GetLast $lines "phase16_selected=(yes|no)")
        p16_decision    = (GetLast $lines "phase16_decision=([a-z_]+)")
        p16_confidence  = [double](GetLast $lines "phase16_confidence=([0-9.]+)")
        p16_sel_count   = [int](GetLast $lines "selected_strategy_count=([0-9]+)")
        p16_sel_list    = (GetLast $lines "selected_strategy_list=([a-z0-9,]+)")
        p16_benefit_est = [double](GetLast $lines "estimated_total_benefit_s=(-?[0-9.]+)")
        p16_ov_est      = [double](GetLast $lines "estimated_total_overhead_s=(-?[0-9.]+)")
        p16_net_est     = [double](GetLast $lines "estimated_net_benefit_s=(-?[0-9.]+)")
        p16_conflicts   = [int](GetLast $lines "conflicts_detected=([0-9]+)")
        p16_resolved    = [int](GetLast $lines "conflicts_resolved=([0-9]+)")
        p16_conflict_pr = (GetLast $lines "last_conflict_pair=([a-z0-9_]+)")
        p16_winner      = (GetLast $lines "last_conflict_winner=([a-z0-9]+)")
        p16_p10_adj     = [int](GetLast $lines "phase16_action_count=([0-9]+)")
        p16_valid       = (GetLast $lines "phase16_validation=(yes|NO)")
        p9_strat        = (GetLast $lines "selected_strategy_name=([a-z0-9_]+)")
        p10_auto        = [int](GetLast $lines "strategy_action_count=([0-9]+)")
        redist_count    = [int](GetLast $lines "redistribution_events=([0-9]+)")
        domains_moved   = [int](GetLast $lines "domains_moved=([0-9]+)")
        helper_asgn     = [int](GetLast $lines "helper_assignments=([0-9]+)")
        net12           = [double](GetLast $lines "phase12_net_benefit_s=(-?[0-9.]+)")
        net13           = [double](GetLast $lines "phase13_net_benefit_s=(-?[0-9.]+)")
        net14           = [double](GetLast $lines "phase14_net_benefit_s=(-?[0-9.]+)")
        det_ok          = (GetLast $lines "determinism_check=(pass|FAIL)")
    }
}

function Avg-Runs($np, $extra) {
    $rts=@(); $icvs=@(); $fcvs=@(); $hsvs=@()
    $sels=@(); $decs=@(); $confs=@(); $scts=@(); $nets_est=@(); $cons=@(); $ress=@()
    $p10s=@(); $redists=@(); $moved=@(); $helpers=@(); $n12=@(); $n13=@(); $n14=@()
    $dets=@(); $strats=@(); $vals=@()
    for ($r = 1; $r -le $Runs; $r++) {
        $d = Run-One $np $extra
        $rts     += $d.rt;        $icvs   += $d.init_cv;     $fcvs   += $d.final_cv
        $hsvs    += $d.hs_valid;  $sels   += $d.p16_sel_list;$decs   += $d.p16_decision
        $confs   += $d.p16_confidence;    $scts   += $d.p16_sel_count
        $nets_est+= $d.p16_net_est;       $cons   += $d.p16_conflicts; $ress += $d.p16_resolved
        $p10s    += $d.p16_p10_adj;       $redists += $d.redist_count; $moved += $d.domains_moved
        $helpers += $d.helper_asgn;       $n12    += $d.net12
        $n13     += $d.net13;             $n14    += $d.net14
        $dets    += $d.det_ok;            $strats += $d.p9_strat; $vals += $d.p16_valid
    }
    $avg = { param($a) [math]::Round(($a | Measure-Object -Average).Average, 4) }
    [pscustomobject]@{
        np          = $np
        avg_rt      = & $avg $rts
        min_rt      = [math]::Round(($rts | Measure-Object -Minimum).Minimum, 4)
        max_rt      = [math]::Round(($rts | Measure-Object -Maximum).Maximum, 4)
        init_cv     = & $avg $icvs
        final_cv    = & $avg $fcvs
        hs_valid    = ($hsvs | Where-Object { $_ -eq "yes" }).Count -eq $Runs ? "yes" : "NO"
        p16_dec     = ($decs    | Select-Object -Last 1)
        p16_conf    = & $avg $confs
        p16_sel     = ($sels    | Select-Object -Last 1)
        p16_sct     = [math]::Round(($scts | Measure-Object -Average).Average, 1)
        p16_net_est = & $avg $nets_est
        conflicts   = [math]::Round(($cons | Measure-Object -Average).Average, 1)
        resolved    = [math]::Round(($ress | Measure-Object -Average).Average, 1)
        p10_adj     = [math]::Round(($p10s | Measure-Object -Average).Average, 1)
        redist      = [math]::Round(($redists | Measure-Object -Average).Average, 1)
        moved       = [math]::Round(($moved | Measure-Object -Average).Average, 1)
        helpers     = [math]::Round(($helpers | Measure-Object -Average).Average, 1)
        net12       = & $avg $n12
        net13       = & $avg $n13
        net14       = & $avg $n14
        strat       = ($strats | Select-Object -Last 1)
        p16_valid   = ($vals | Where-Object { $_ -eq "yes" }).Count -eq $Runs ? "yes" : "NO"
        det         = ($dets | Where-Object { $_ -eq "pass" }).Count -eq $Runs ? "pass" : "FAIL"
    }
}

# Config definitions
# A: Baseline — no phases
# B: Phase 9 + Phase 16 (decision engine without automation)
# C: Phase 9 + Phase 10 + Phase 16 (decision engine with Phase 10 automation)
# D: Full stack WITHOUT Phase 16 (baseline for comparison)
# E: Full stack WITH Phase 16
$configs = [ordered]@{
    "A_baseline"     = @()
    "B_p9_p16"       = @("--phase9","--phase16")
    "C_p9_p10_p16"   = @("--phase9","--phase10","--phase16")
    "D_full_no_p16"  = @("--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14")
    "E_full_with_p16"= @("--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14","--phase16")
}

$all = [ordered]@{}

Write-Host ""
Write-Host ("=" * 110)
Write-Host "PHASE 16 MULTI-STRATEGY BENCHMARK — $(Get-Date -Format 'yyyy-MM-dd HH:mm')  Workload=$Workload  Runs=$Runs"
Write-Host "Exe: $exe"
Write-Host "N=50000  steps=1000  (HEAVY hotspot scale)"
Write-Host ("=" * 110)

foreach ($cfg in $configs.GetEnumerator()) {
    Write-Host ""; Write-Host "--- Config $($cfg.Key) ---"
    $all[$cfg.Key] = @{}
    foreach ($np in $Ranks) {
        Write-Host "  np=$np  ..." -NoNewline
        $r = Avg-Runs $np $cfg.Value
        $all[$cfg.Key][$np] = $r
        Write-Host ("  avg_rt=$($r.avg_rt)s [$($r.min_rt)-$($r.max_rt)]" +
            "  init_cv=$($r.init_cv)  final_cv=$($r.final_cv)" +
            "  p16=$($r.p16_dec)/conf=$($r.p16_conf)/sel=$($r.p16_sel)" +
            "  conflicts=$($r.conflicts)/res=$($r.resolved)" +
            "  p10adj=$($r.p10_adj)  valid=$($r.p16_valid)  det=$($r.det)")
    }
}

$baseline = $all["A_baseline"]

Write-Host ""
Write-Host ("=" * 110)
Write-Host "TABLE 1: Runtime (actual_steps=1000, [MPI] total_runtime avg, hotspot workload)"
Write-Host ("-" * 110)
Write-Host ("{0,-20} {1,4} {2,10} {3,10} {4,10} {5,10} {6,10} {7,10}" -f "Config","PU","avg_rt(s)","min_rt(s)","max_rt(s)","vs_A%","init_cv","final_cv")
Write-Host ("-" * 110)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]; $b = $baseline[$np]
        $delta = if ($b.avg_rt -gt 0) { [math]::Round(100*($r.avg_rt-$b.avg_rt)/$b.avg_rt,1) } else { "?" }
        Write-Host ("{0,-20} {1,4} {2,10} {3,10} {4,10} {5,10} {6,10} {7,10}" -f $cfg.Key,$np,$r.avg_rt,$r.min_rt,$r.max_rt,"${delta}%",$r.init_cv,$r.final_cv)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 2: Phase 16 Decision Engine Output"
Write-Host ("-" * 110)
Write-Host ("{0,-20} {1,4} {2,22} {3,8} {4,6} {5,26} {6,10} {7,10}" -f "Config","PU","p16_decision","conf","sel_n","selected_strategies","net_est_s","p16_valid")
Write-Host ("-" * 110)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]
        Write-Host ("{0,-20} {1,4} {2,22} {3,8} {4,6} {5,26} {6,10} {7,10}" -f $cfg.Key,$np,$r.p16_dec,$r.p16_conf,$r.p16_sct,$r.p16_sel,$r.p16_net_est,$r.p16_valid)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 3: Conflict Detection and Resolution"
Write-Host ("-" * 110)
Write-Host ("{0,-20} {1,4} {2,12} {3,12} {4,22} {5,10}" -f "Config","PU","conflicts","resolved","last_pair","p10_p16_adjustments")
Write-Host ("-" * 110)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]
        Write-Host ("{0,-20} {1,4} {2,12} {3,12} {4,22} {5,10}" -f $cfg.Key,$np,$r.conflicts,$r.resolved,"?",$r.p10_adj)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 4: Per-Phase Net Benefit Estimates (from [MULTI_STRATEGY_ENGINE])"
Write-Host ("-" * 110)
Write-Host ("{0,-20} {1,4} {2,14} {3,14} {4,14} {5,14} {6,14}" -f "Config","PU","p16_net_est_s","net12_s","net13_s","net14_s","strategy_sel")
Write-Host ("-" * 110)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]
        Write-Host ("{0,-20} {1,4} {2,14} {3,14} {4,14} {5,14} {6,14}" -f $cfg.Key,$np,$r.p16_net_est,$r.net12,$r.net13,$r.net14,$r.strat)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 5: Full Stack Comparison — D (no P16) vs E (with P16)"
Write-Host ("-" * 110)
Write-Host ("{0,-20} {1,4} {2,10} {3,10} {4,10} {5,10} {6,10} {7,12}" -f "Config","PU","avg_rt(s)","vs_A%","redist","moved","helpers","det")
Write-Host ("-" * 110)
foreach ($cfgName in @("A_baseline","D_full_no_p16","E_full_with_p16")) {
    foreach ($np in $Ranks) {
        $r = $all[$cfgName][$np]; $b = $baseline[$np]
        $delta = if ($b.avg_rt -gt 0) { [math]::Round(100*($r.avg_rt-$b.avg_rt)/$b.avg_rt,1) } else { "?" }
        Write-Host ("{0,-20} {1,4} {2,10} {3,10} {4,10} {5,10} {6,10} {7,12}" -f $cfgName,$np,$r.avg_rt,"${delta}%",$r.redist,$r.moved,$r.helpers,$r.det)
    }
    Write-Host ""
}

Write-Host ""
Write-Host ("=" * 110)
Write-Host "PHASE 16 BENCHMARK COMPLETE — $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host ("=" * 110)
