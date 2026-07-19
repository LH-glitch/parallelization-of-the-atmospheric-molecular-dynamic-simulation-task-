# benchmark_stable_runtime.ps1
# Phase 19A: Stable Wall-Clock Benchmarking
# Runs each PU config with 1 warmup + 3 measured repetitions (median = official runtime).
# Runtime metric: [OFFICIAL_RUNTIME] official_runtime_s=   (median across N reps)
# Usage: .\benchmark_stable_runtime.ps1 [-Ranks 2,4,8,16] [-Repetitions 3] [-Workload heavy] [-ExtraArgs @()]

param(
    [int[]]$Ranks       = @(2, 4, 8, 16),
    [int]$Repetitions   = 3,
    [string]$Workload   = "heavy",
    [string[]]$ExtraArgs = @()          # pass additional phase flags, e.g. @("--phase8","--phase9")
)

$exe = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe"
if (-not (Test-Path $exe)) { Write-Error "Exe not found: $exe"; exit 1 }

if ($Workload -notin @("heavy","hotspot","storm","medium")) {
    Write-Error "Workload must be heavy|hotspot|storm|medium"; exit 1
}

function GetLast($lines, $pat) {
    for ($i = $lines.Count - 1; $i -ge 0; $i--) {
        if ($lines[$i] -match $pat) { return $Matches[1] }
    }
    return "?"
}

function Run-Stable($np) {
    $args_list = @(
        "--workload", $Workload,
        "--auto-hex",
        "--determinism-check",
        "--summary-only",
        "--benchmark-repetitions", $Repetitions
    ) + $ExtraArgs

    $out   = & mpiexec -n $np $exe @args_list 2>&1
    $lines = $out -split "`n"

    # Core stability fields
    $reps       = (GetLast $lines "^repetitions=([0-9]+)")
    $rt_min     = [double](GetLast $lines "^runtime_min_s=([0-9.]+)")
    $rt_max     = [double](GetLast $lines "^runtime_max_s=([0-9.]+)")
    $rt_avg     = [double](GetLast $lines "^runtime_avg_s=([0-9.]+)")
    $rt_med     = [double](GetLast $lines "^runtime_median_s=([0-9.]+)")
    $rt_std     = [double](GetLast $lines "^runtime_stddev_s=([0-9.]+)")
    $rt_cv      = [double](GetLast $lines "^runtime_cv_percent=([0-9.]+)")
    $stable     = (GetLast $lines "^stable=(yes|no)")

    # Official runtime (median)
    $official   = [double](GetLast $lines "official_runtime_s=([0-9.]+)")
    $metric     = (GetLast $lines "official_metric=([a-z_]+)")

    # Environment
    $mpi_r      = (GetLast $lines "mpi_ranks=([0-9]+)")
    $omp_t      = (GetLast $lines "omp_threads=([0-9]+)")
    $workload_r = (GetLast $lines "workload=([A-Z_a-z]+)")
    $steps_r    = (GetLast $lines "steps=([0-9]+)")
    $warmup_r   = (GetLast $lines "warmup_enabled=(yes|no)")

    # Validation
    $det_ok     = (GetLast $lines "determinism_check=(pass|FAIL)")
    $int_ok     = (GetLast $lines "integration_ok=(yes|NO)")
    $stab_valid = (GetLast $lines "benchmark_stability_valid=(yes|no)")
    $det_valid  = (GetLast $lines "determinism_valid=(yes|no)")

    # Actual steps
    $actual_s   = (GetLast $lines "\[VERIFY_START\] actual_steps=([0-9]+)")

    [pscustomobject]@{
        np           = $np
        official_s   = $official
        rt_min       = $rt_min
        rt_max       = $rt_max
        rt_avg       = $rt_avg
        rt_med       = $rt_med
        rt_std       = $rt_std
        rt_cv        = $rt_cv
        stable       = $stable
        repetitions  = $reps
        metric       = $metric
        actual_steps = $actual_s
        omp_threads  = $omp_t
        workload     = $workload_r
        warmup       = $warmup_r
        det_ok       = $det_ok
        int_ok       = $int_ok
        stab_valid   = $stab_valid
        det_valid    = $det_valid
    }
}

Write-Host ""
Write-Host ("=" * 110)
Write-Host "PHASE 19A STABLE BENCHMARK — $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host "Exe:          $exe"
Write-Host "Workload:     $Workload"
Write-Host "Repetitions:  $Repetitions  (plus 1 warmup, warmup discarded)"
Write-Host "ExtraArgs:    $($ExtraArgs -join ' ')"
Write-Host "Ranks:        $($Ranks -join ', ')"
Write-Host ("=" * 110)

$results = @()
foreach ($np in $Ranks) {
    Write-Host "  Running np=$np  reps=$Repetitions ..." -NoNewline
    $r = Run-Stable $np
    $results += $r
    Write-Host ("  official=$($r.official_s)s  [min=$($r.rt_min) max=$($r.rt_max) cv=$($r.rt_cv)%]" +
                "  stable=$($r.stable)  det=$($r.det_ok)  int=$($r.int_ok)")
}

$first_official = if ($results.Count -gt 0 -and $results[0].official_s -gt 0) { $results[0].official_s } else { 1.0 }

Write-Host ""
Write-Host ("=" * 110)
Write-Host "TABLE 1: Official Runtimes (median wall-clock, warmup discarded)"
Write-Host ("-" * 110)
Write-Host ("{0,4} {1,14} {2,10} {3,10} {4,10} {5,12} {6,8} {7,6} {8,5}" -f `
    "PU","official(s)","min_s","max_s","avg_s","cv_percent","stable","reps","det")
Write-Host ("-" * 110)
foreach ($r in $results) {
    Write-Host ("{0,4} {1,14} {2,10} {3,10} {4,10} {5,12} {6,8} {7,6} {8,5}" -f `
        $r.np, $r.official_s, $r.rt_min, $r.rt_max, $r.rt_avg, $r.rt_cv, $r.stable, $r.repetitions, $r.det_ok)
}

Write-Host ""
Write-Host "TABLE 2: Speedup and Stability"
Write-Host ("-" * 110)
Write-Host ("{0,4} {1,14} {2,12} {3,10} {4,12} {5,8} {6,8}" -f `
    "PU","official(s)","vs_2PU_speedup","stddev_s","cv_percent","stable","int_ok")
Write-Host ("-" * 110)
foreach ($r in $results) {
    $speedup = if ($r.official_s -gt 0) { [math]::Round($first_official / $r.official_s, 3) } else { "?" }
    Write-Host ("{0,4} {1,14} {2,12} {3,10} {4,12} {5,8} {6,8}" -f `
        $r.np, $r.official_s, $speedup, $r.rt_std, $r.rt_cv, $r.stable, $r.int_ok)
}

Write-Host ""
Write-Host "TABLE 3: Benchmark Environment"
Write-Host ("-" * 110)
Write-Host ("{0,4} {1,8} {2,8} {3,10} {4,8} {5,6} {6,12} {7,12}" -f `
    "PU","omp_thr","workload","steps","warmup","reps","det_valid","stab_valid")
Write-Host ("-" * 110)
foreach ($r in $results) {
    Write-Host ("{0,4} {1,8} {2,8} {3,10} {4,8} {5,6} {6,12} {7,12}" -f `
        $r.np, $r.omp_threads, $r.workload, $r.actual_steps, $r.warmup, $r.repetitions, $r.det_valid, $r.stab_valid)
}

Write-Host ""
Write-Host ("=" * 110)
$all_stable = ($results | Where-Object { $_.stable -eq "yes" }).Count -eq $results.Count
$all_det    = ($results | Where-Object { $_.det_ok -eq "pass" }).Count -eq $results.Count
$all_int    = ($results | Where-Object { $_.int_ok -eq "yes" }).Count -eq $results.Count
Write-Host "SUMMARY: all_stable=$all_stable  all_determinism_pass=$all_det  all_integration_ok=$all_int"
Write-Host "OFFICIAL METRIC: median_wall_clock_runtime  (warmup discarded, slowest MPI rank)"
Write-Host ("=" * 110)
Write-Host "PHASE 19A STABLE BENCHMARK COMPLETE — $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host ("=" * 110)
