# benchmark_phase17_heavy.ps1
# Phase 17: Predictive Migration — Benchmark Suite
# Tests 5 configs at 2/4/8/16 PU using N=50000, steps=1000 (HEAVY scale, hotspot workload).
# Runtime metric: [MPI] total_runtime avg=   (NOT best_runtime_s)
# Usage: .\benchmark_phase17_heavy.ps1 [-Ranks 2,4,8,16] [-Runs 3] [-Workload hotspot]

param(
    [int[]]$Ranks    = @(2, 4, 8, 16),
    [int]$Runs       = 3,
    [string]$Workload = "hotspot"   # "hotspot" or "storm" — high-migration workload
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
        p17_enabled     = (GetLast $lines "^enabled=(yes|no)")
        p17_scans       = [long](GetLast $lines "scan_count=([0-9]+)")
        p17_predicted   = [long](GetLast $lines "predicted_migrations=([0-9]+)")
        p17_confirmed   = [long](GetLast $lines "confirmed_migrations=([0-9]+)")
        p17_false       = [long](GetLast $lines "false_predictions=([0-9]+)")
        p17_accuracy    = [double](GetLast $lines "prediction_accuracy_percent=([0-9.]+)")
        p17_prepare     = [long](GetLast $lines "migration_prepare_count=([0-9]+)")
        p17_bytes_prep  = [long](GetLast $lines "bytes_prepared=([0-9]+)")
        p17_bytes_saved = [long](GetLast $lines "bytes_saved=([0-9]+)")
        p17_lat_bef     = [double](GetLast $lines "latency_before_s=([0-9.]+)")
        p17_lat_aft     = [double](GetLast $lines "latency_after_s=([0-9.]+)")
        p17_overhead    = [double](GetLast $lines "overhead_s=([0-9.]+)")
        p17_net_s       = [double](GetLast $lines "net_benefit_s=(-?[0-9.]+)")
        p17_rec         = (GetLast $lines "recommendation=([a-z0-9_]+)")
        p17_valid       = (GetLast $lines "phase17_validation=(yes|NO)")
        p17_selected    = (GetLast $lines "phase17_selected=(yes|no)")
        p17_decision    = (GetLast $lines "phase17_decision=([a-z0-9_]+)")
        p17_accuracy_c  = [double](GetLast $lines "phase17_accuracy=([0-9.]+)")
        p10_auto        = [int](GetLast $lines "strategy_action_count=([0-9]+)")
        det_ok          = (GetLast $lines "determinism_check=(pass|FAIL)")
    }
}

function Avg-Runs($np, $extra) {
    $rts=@(); $icvs=@(); $fcvs=@(); $hsvs=@()
    $scans=@(); $preds=@(); $confs=@(); $falses=@(); $accs=@()
    $preps=@(); $bpreps=@(); $bsavs=@()
    $lbefs=@(); $lafts=@(); $ovhs=@(); $nets=@()
    $recs=@(); $vals=@(); $sels=@(); $decs=@(); $dets=@()
    for ($r = 1; $r -le $Runs; $r++) {
        $d = Run-One $np $extra
        $rts    += $d.rt;      $icvs   += $d.init_cv;  $fcvs   += $d.final_cv
        $hsvs   += $d.hs_valid
        $scans  += $d.p17_scans;   $preds += $d.p17_predicted; $confs += $d.p17_confirmed
        $falses += $d.p17_false;   $accs  += $d.p17_accuracy
        $preps  += $d.p17_prepare; $bpreps += $d.p17_bytes_prep; $bsavs += $d.p17_bytes_saved
        $lbefs  += $d.p17_lat_bef; $lafts += $d.p17_lat_aft; $ovhs += $d.p17_overhead
        $nets   += $d.p17_net_s;   $recs  += $d.p17_rec; $vals += $d.p17_valid
        $sels   += $d.p17_selected; $decs += $d.p17_decision; $dets += $d.det_ok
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
        scans       = [math]::Round(($scans | Measure-Object -Average).Average, 1)
        predicted   = [math]::Round(($preds  | Measure-Object -Average).Average, 1)
        confirmed   = [math]::Round(($confs  | Measure-Object -Average).Average, 1)
        false_n     = [math]::Round(($falses | Measure-Object -Average).Average, 1)
        accuracy    = & $avg $accs
        prepare     = [math]::Round(($preps  | Measure-Object -Average).Average, 1)
        bytes_prep  = [math]::Round(($bpreps | Measure-Object -Average).Average, 0)
        bytes_saved = [math]::Round(($bsavs  | Measure-Object -Average).Average, 0)
        lat_bef     = & $avg $lbefs
        lat_aft     = & $avg $lafts
        overhead    = & $avg $ovhs
        net_s       = & $avg $nets
        rec         = ($recs | Select-Object -Last 1)
        p17_valid   = ($vals  | Where-Object { $_ -eq "yes" }).Count -eq $Runs ? "yes" : "NO"
        p17_sel     = ($sels  | Select-Object -Last 1)
        p17_dec     = ($decs  | Select-Object -Last 1)
        det         = ($dets  | Where-Object { $_ -eq "pass" }).Count -eq $Runs ? "pass" : "FAIL"
    }
}

# Config definitions
# A: Baseline — no phases
# B: Phase 9 + Phase 17 (prediction with controller, no automation)
# C: Phase 9 + Phase 10 + Phase 17 (prediction with automation; auto-disable if accuracy drops)
# D: Full stack WITHOUT Phase 17
# E: Full stack WITH Phase 17
$configs = [ordered]@{
    "A_baseline"     = @()
    "B_p9_p17"       = @("--phase9","--phase17")
    "C_p9_p10_p17"   = @("--phase9","--phase10","--phase17")
    "D_full_no_p17"  = @("--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14","--phase16")
    "E_full_with_p17"= @("--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14","--phase16","--phase17")
}

$all = [ordered]@{}

Write-Host ""
Write-Host ("=" * 110)
Write-Host "PHASE 17 PREDICTIVE MIGRATION BENCHMARK — $(Get-Date -Format 'yyyy-MM-dd HH:mm')  Workload=$Workload  Runs=$Runs"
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
            "  acc=$($r.accuracy)%  net=$($r.net_s)s" +
            "  pred=$($r.predicted)/conf=$($r.confirmed)/false=$($r.false_n)" +
            "  rec=$($r.rec)  valid=$($r.p17_valid)  det=$($r.det)")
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
Write-Host "TABLE 2: Prediction Accuracy and Volume"
Write-Host ("-" * 110)
Write-Host ("{0,-20} {1,4} {2,8} {3,10} {4,10} {5,10} {6,12} {7,10}" -f "Config","PU","scans","predicted","confirmed","false","accuracy%","prepare")
Write-Host ("-" * 110)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]
        Write-Host ("{0,-20} {1,4} {2,8} {3,10} {4,10} {5,10} {6,12} {7,10}" -f $cfg.Key,$np,$r.scans,$r.predicted,$r.confirmed,$r.false_n,$r.accuracy,$r.prepare)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 3: Migration Latency and Overhead"
Write-Host ("-" * 110)
Write-Host ("{0,-20} {1,4} {2,14} {3,14} {4,12} {5,14} {6,20}" -f "Config","PU","lat_before_s","lat_after_s","overhead_s","net_benefit_s","recommendation")
Write-Host ("-" * 110)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]
        Write-Host ("{0,-20} {1,4} {2,14} {3,14} {4,12} {5,14} {6,20}" -f $cfg.Key,$np,$r.lat_bef,$r.lat_aft,$r.overhead,$r.net_s,$r.rec)
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 4: Bytes Prepared vs Saved"
Write-Host ("-" * 110)
Write-Host ("{0,-20} {1,4} {2,14} {3,14} {4,12}" -f "Config","PU","bytes_prepared","bytes_saved","save_ratio%")
Write-Host ("-" * 110)
foreach ($cfg in $all.GetEnumerator()) {
    foreach ($np in $Ranks) {
        $r = $cfg.Value[$np]
        $ratio = if ($r.bytes_prep -gt 0) { [math]::Round(100*$r.bytes_saved/$r.bytes_prep, 1) } else { "?" }
        Write-Host ("{0,-20} {1,4} {2,14} {3,14} {4,12}" -f $cfg.Key,$np,$r.bytes_prep,$r.bytes_saved,"${ratio}%")
    }
    Write-Host ""
}

Write-Host ""
Write-Host "TABLE 5: Full Stack Comparison — D (no P17) vs E (with P17)"
Write-Host ("-" * 110)
Write-Host ("{0,-20} {1,4} {2,10} {3,10} {4,12} {5,10} {6,12} {7,8}" -f "Config","PU","avg_rt(s)","vs_A%","accuracy%","net_s","p17_valid","det")
Write-Host ("-" * 110)
foreach ($cfgName in @("A_baseline","D_full_no_p17","E_full_with_p17")) {
    foreach ($np in $Ranks) {
        $r = $all[$cfgName][$np]; $b = $baseline[$np]
        $delta = if ($b.avg_rt -gt 0) { [math]::Round(100*($r.avg_rt-$b.avg_rt)/$b.avg_rt,1) } else { "?" }
        Write-Host ("{0,-20} {1,4} {2,10} {3,10} {4,12} {5,10} {6,12} {7,8}" -f $cfgName,$np,$r.avg_rt,"${delta}%",$r.accuracy,$r.net_s,$r.p17_valid,$r.det)
    }
    Write-Host ""
}

Write-Host ""
Write-Host ("=" * 110)
Write-Host "PHASE 17 PREDICTIVE MIGRATION BENCHMARK COMPLETE — $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host ("=" * 110)
