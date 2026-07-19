# benchmark_phase15_hotspot.ps1
# Phase 15: Hotspot / Storm Workload — Benchmark Suite
# Tests 5 configs at 2/4/8/16 PU using N=50000, steps=1000 (HEAVY scale).
# Runtime metric: [MPI] total_runtime avg=   (NOT best_runtime_s)
# Usage: .\benchmark_phase15_hotspot.ps1 [-Ranks 2,4,8,16] [-Runs 3] [-Workload hotspot]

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
        rt           = [double](GetLast $lines "\[MPI\] total_runtime.*avg=([0-9.]+)")
        actual_steps = (GetLast $lines "\[VERIFY_START\] actual_steps=([0-9]+)")
        init_cv      = [double](GetLast $lines "initial_load_cv=([0-9.]+)")
        final_cv     = [double](GetLast $lines "final_load_cv=([0-9.]+)")
        hs_domain    = [double](GetLast $lines "hotspot_domain_percent=([0-9.]+)")
        hs_valid     = (GetLast $lines "hotspot_validation=(yes|NO)")
        redist_count = [int](GetLast $lines "redistribution_events=([0-9]+)")
        domains_moved= [int](GetLast $lines "domains_moved=([0-9]+)")
        helper_asgn  = [int](GetLast $lines "helper_assignments=([0-9]+)")
        ov_s         = [double](GetLast $lines "helper_overhead_s=([0-9.]+)")
        ben_s        = [double](GetLast $lines "helper_benefit_s=([0-9.]+)")
        net_s        = [double](GetLast $lines "net_benefit_s=(-?[0-9.]+)")
        p14_rec      = (GetLast $lines "phase14_recommendation=([a-z0-9_]+)")
        p12_rec      = (GetLast $lines "redistribution_recommendation=([a-z_]+)")
        p9_strat     = (GetLast $lines "selected_strategy_name=([a-z0-9_]+)")
        p14_ratio    = [double](GetLast $lines "load_ratio_last=([0-9.]+)")
        det_ok       = (GetLast $lines "determinism_check=(pass|FAIL)")
    }
}

function Avg-Runs($np, $extra) {
    $rts=@(); $icvs=@(); $fcvs=@(); $asgns=@(); $ovs=@(); $bens=@(); $nets=@()
    $redists=@(); $moved=@(); $recs=@(); $p12recs=@(); $strats=@(); $ratios=@(); $dets=@()
    $hsvs=@(); $hsds=@()
    for ($r = 1; $r -le $Runs; $r++) {
        $d = Run-One $np $extra
        $rts    += $d.rt;    $icvs   += $d.init_cv; $fcvs   += $d.final_cv
        $asgns  += $d.helper_asgn; $ovs += $d.ov_s; $bens += $d.ben_s; $nets += $d.net_s
        $redists += $d.redist_count; $moved += $d.domains_moved
        $recs   += $d.p14_rec; $p12recs += $d.p12_rec; $strats += $d.p9_strat
        $ratios += $d.p14_ratio; $dets += $d.det_ok; $hsvs += $d.hs_valid; $hsds += $d.hs_domain
    }
    $avg = { param($a) [math]::Round(($a | Measure-Object -Average).Average, 4) }
    [pscustomobject]@{
        np        = $np
        avg_rt    = & $avg $rts
        min_rt    = [math]::Round(($rts | Measure-Object -Minimum).Minimum, 4)
        max_rt    = [math]::Round(($rts | Measure-Object -Maximum).Maximum, 4)
        init_cv   = & $avg $icvs
        final_cv  = & $avg $fcvs
        hs_domain = & $avg $hsds
        hs_valid  = ($hsvs | Where-Object { $_ -eq "yes" }).Count -eq $Runs ? "yes" : "NO"
        redist    = [math]::Round(($redists | Measure-Object -Average).Average, 1)
        moved     = [math]::Round(($moved | Measure-Object -Average).Average, 1)
        asgn      = [math]::Round(($asgns | Measure-Object -Average).Average, 1)
        ov_s      = & $avg $ovs
        ben_s     = & $avg $bens
        net_s     = & $avg $nets
        ratio     = & $avg $ratios
        p14_rec   = ($recs  | Select-Object -Last 1)
        p12_rec   = ($p12recs | Select-Object -Last 1)
        strat     = ($strats | Select-Object -Last 1)
        det       = ($dets | Where-Object { $_ -eq "pass" }).Count -eq $Runs ? "pass" : "FAIL"
    }
}

$configs = [ordered]@{
    "A_baseline"      = @()
    "B_phase12"       = @("--phase9","--phase10","--phase11","--phase12")
    "C_phase14"       = @("--phase9","--phase10","--phase14")
    "D_full_no_p14"   = @("--phase8","--phase9","--phase10","--phase11","--phase12","--phase13")
    "E_full_with_p14" = @("--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14")
}

$all = [ordered]@{}

Write-Host ""
Write-Host ("=" * 100)
Write-Host "PHASE 15 HOTSPOT BENCHMARK — $(Get-Date -Format 'yyyy-MM-dd HH:mm')  Workload=$Workload  Runs=$Runs"
Write-Host "Exe: $exe"
Write-Host "N=50000  steps=1000  (HEAVY scale)"
Write-Host ("=" * 100)

foreach ($cfg in $configs.GetEnumerator()) {
    Write-Host ""; Write-Host "--- Config $($cfg.Key) ---"
    $all[$cfg.Key] = @{}
    foreach ($np in $Ranks) {
        Write-Host "  np=$np  ..." -NoNewline
        $r = Avg-Runs $np $cfg.Value
        $all[$cfg.Key][$np] = $r
        Write-Host ("  avg_rt=$($r.avg_rt)s [$($r.min_rt)-$($r.max_rt)]" +
            "  init_cv=$($r.init_cv)  final_cv=$($r.final_cv)" +
            "  hs_domain=$($r.hs_domain)%  hs_valid=$($r.hs_valid)" +
            "  redist=$($r.redist)/moved=$($r.moved)" +
            "  p14:asgn=$($r.asgn)/net=$($r.net_s)s/rec=$($r.p14_rec)" +
            "  ratio=$($r.ratio)  strat=$($r.strat)  det=$($r.det)")
    }
}

$baseline = $all["A_baseline"]

Write-Host ""
Write-Host ("=" * 100)
Write-Host "TABLE 1: Runtime (actual_steps=1000, [MPI] total_runtime avg)"
Write-Host ("-" * 100)
Write-Host ("{0,-20} {1,4} {2,10} {3,10} {4,10} {5,10} {6,10} {7,10}" -f "Config","PU","avg_rt(s)","min_rt(s)","max_rt(s)","vs_A%","init_cv","final_cv")
Write-Host ("-" * 100)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]; $b = $baseline[$np]
        $delta = if ($b.avg_rt -gt 0) { [math]::Round(100*($r.avg_rt-$b.avg_rt)/$b.avg_rt,1) } else { "?" }
        Write-Host ("{0,-20} {1,4} {2,10} {3,10} {4,10} {5,10} {6,10} {7,10}" -f $cfg.Key,$np,$r.avg_rt,$r.min_rt,$r.max_rt,"${delta}%",$r.init_cv,$r.final_cv)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 2: Load CV Before vs After (hotspot validation)"
Write-Host ("-" * 100)
Write-Host ("{0,-20} {1,4} {2,12} {3,12} {4,16} {5,10} {6,12}" -f "Config","PU","init_cv","final_cv","cv_reduction%","hs_domain%","hs_valid")
Write-Host ("-" * 100)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]
        $cvr = if ($r.init_cv -gt 1e-6) { [math]::Round(100*($r.init_cv-$r.final_cv)/$r.init_cv,1) } else { "?" }
        Write-Host ("{0,-20} {1,4} {2,12} {3,12} {4,16} {5,10} {6,12}" -f $cfg.Key,$np,$r.init_cv,$r.final_cv,"${cvr}%",$r.hs_domain,$r.hs_valid)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 3: Phase 12 Redistribution Events"
Write-Host ("-" * 100)
Write-Host ("{0,-20} {1,4} {2,12} {3,12} {4,20}" -f "Config","PU","redist_events","domains_moved","p12_recommendation")
Write-Host ("-" * 100)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]
        Write-Host ("{0,-20} {1,4} {2,12} {3,12} {4,20}" -f $cfg.Key,$np,$r.redist,$r.moved,$r.p12_rec)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 4: Phase 14 Helper Assignments"
Write-Host ("-" * 100)
Write-Host ("{0,-20} {1,4} {2,8} {3,12} {4,12} {5,12} {6,8} {7,20}" -f "Config","PU","load_ratio","helper_asgn","overhead(s)","benefit(s)","net(s)","p14_recommendation")
Write-Host ("-" * 100)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]
        Write-Host ("{0,-20} {1,4} {2,8} {3,12} {4,12} {5,12} {6,8} {7,20}" -f $cfg.Key,$np,$r.ratio,$r.asgn,$r.ov_s,$r.ben_s,$r.net_s,$r.p14_rec)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 5: Net Benefit vs Baseline (A) per Strategy"
Write-Host ("-" * 100)
Write-Host ("{0,-20} {1,4} {2,10} {3,10} {4,10} {5,20}" -f "Config","PU","baseline_s","config_s","net_ben_s","strategy")
Write-Host ("-" * 100)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]; $b = $baseline[$np]
        $net = [math]::Round($b.avg_rt - $r.avg_rt, 4)
        Write-Host ("{0,-20} {1,4} {2,10} {3,10} {4,10} {5,20}" -f $cfg.Key,$np,$b.avg_rt,$r.avg_rt,$net,$r.strat)
    }
    Write-Host ""
}

Write-Host ""
Write-Host ("=" * 100)
Write-Host "PHASE 15 HOTSPOT BENCHMARK COMPLETE — $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host ("=" * 100)
