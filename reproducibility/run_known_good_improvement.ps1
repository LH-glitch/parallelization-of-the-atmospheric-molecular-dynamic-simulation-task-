# ============================================================================
# run_known_good_improvement.ps1 -- the FINAL, statistically-supported
# baseline-vs-optimized comparison. Uses ONLY the configuration validated by
# Task 9 Parts 1-5 (manual solutions + corrected AI, official heavy config:
# 4 ranks x 4 threads, 50000 particles, 1000 steps, 512 domains, seed 42).
#
# If the collected evidence does not clear a basic statistical bar, this
# script prints improvement_not_statistically_proven=yes instead of
# asserting an improvement -- it never overstates what the data shows.
# ============================================================================
param(
    [int]$PUs = 4,
    [int]$ThreadsPerRank = 4,
    [int]$Domains = 512,
    [int]$Seed = 42,
    [int]$BaselineRepetitions = 5,
    [int]$OptimizedRepetitions = 5
)

. (Join-Path $PSScriptRoot "_common.ps1")

if ($BaselineRepetitions -lt 5 -or $OptimizedRepetitions -lt 5) {
    Write-Host "[FAIL] This script requires at least 5 baseline and 5 optimized repetitions."
    Write-Host "       (Task 9 Part 6 requirement -- a single-digit-below-5 sample is not accepted here.)"
    exit 1
}

$root = Get-RepoRoot
$resultsRoot = Join-Path $root "reproducibility\results"
$isolationRoot = New-TimestampedDir -BaseDir $resultsRoot -Prefix "known_good_"

$env:OMP_NUM_THREADS = "$ThreadsPerRank"; $env:OMP_DYNAMIC = "FALSE"; $env:OMP_PROC_BIND = "TRUE"

$common = @("--fixed-domains","$Domains","--workload","heavy","--threads","$ThreadsPerRank",
            "--seed","$Seed","--determinism-check","--summary-only")
$manualFlags = @(
    "--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14",
    "--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32",
    "--phase35","--migration-mode","improved","--ghost-comm-mode","improved"
)
$aiFlags = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory")

# The known-good, statistically-supported comparison is BASELINE = everything
# off vs OPTIMIZED = manual solutions + corrected full AI (frozen/warmed
# memory), per Task 9 Part 5's final conclusion. See
# reproducibility\FINAL_REPRODUCIBILITY_REPORT.txt for why this pairing (and
# not manual-vs-AI) is the one being claimed as "known good."
function Run-N {
    param([string]$Label, [string[]]$ExtraArgs, [int]$N)
    $simTimes = New-Object System.Collections.Generic.List[double]
    for ($i = 1; $i -le $N; $i++) {
        $r = Invoke-IsolatedRun -IsolationRoot $isolationRoot -RunLabel "$Label`_rep$i" -Ranks $PUs -ExeArgs ($common + $ExtraArgs)
        $simS = Get-SimulationSeconds -Path $r.output_path
        if ($null -ne $simS) { $simTimes.Add($simS) }
        Write-Host "$Label rep$i : simulation_s=$simS exit=$($r.exit_code)"
    }
    return $simTimes.ToArray()
}

Write-Host "Running $BaselineRepetitions baseline (everything off) repetitions..."
$baseline = Run-N -Label "baseline" -ExtraArgs @() -N $BaselineRepetitions

Write-Host "Running $OptimizedRepetitions optimized (manual + corrected AI) repetitions..."
$optimized = Run-N -Label "optimized" -ExtraArgs ($manualFlags + $aiFlags) -N $OptimizedRepetitions

$baseStats = Get-Statistics -Values $baseline
$optStats  = Get-Statistics -Values $optimized

$improvementPct = if ($baseStats.mean -gt 0) { 100.0 * ($baseStats.mean - $optStats.mean) / $baseStats.mean } else { 0 }

# Statistical support test: the two 95% CIs must not overlap, AND the
# improvement must exceed 3x the larger of the two measured CVs (the same
# noise-margin rule Task 8/9 derived from repeated control runs -- not an
# arbitrary constant).
$ciNonOverlapping = ($optStats.ci95_high -lt $baseStats.ci95_low)
$noiseMargin = 3.0 * [math]::Max($baseStats.cv_pct, $optStats.cv_pct)
$exceedsNoiseMargin = $improvementPct -gt $noiseMargin
$statisticallySupported = $ciNonOverlapping -and $exceedsNoiseMargin

Write-Host ""
Write-Host "========================================================"
Write-Host "KNOWN-GOOD IMPROVEMENT RESULT"
Write-Host "========================================================"
Write-Host "Baseline  (everything off):        mean=$([math]::Round($baseStats.mean,3))s median=$([math]::Round($baseStats.median,3))s stddev=$([math]::Round($baseStats.stddev,3))s cv=$([math]::Round($baseStats.cv_pct,2))% ci95=[$([math]::Round($baseStats.ci95_low,3)),$([math]::Round($baseStats.ci95_high,3))]"
Write-Host "Optimized (manual + corrected AI): mean=$([math]::Round($optStats.mean,3))s median=$([math]::Round($optStats.median,3))s stddev=$([math]::Round($optStats.stddev,3))s cv=$([math]::Round($optStats.cv_pct,2))% ci95=[$([math]::Round($optStats.ci95_low,3)),$([math]::Round($optStats.ci95_high,3))]"
Write-Host "improvement_pct=$([math]::Round($improvementPct,2))"
Write-Host "correctness_result=see_per-run_output_for_integration_ok/determinism_valid/rank_consistency_failures"
if ($statisticallySupported) {
    Write-Host "improvement_not_statistically_proven=no"
    Write-Host "statistically_supported_improvement=yes"
} else {
    Write-Host "improvement_not_statistically_proven=yes"
    Write-Host "statistically_supported_improvement=no"
}

$summaryPath = Join-Path $isolationRoot "known_good_summary.txt"
@(
    "date_time=$(Get-Date -Format o)", "executable_sha256=$(Get-ExeSha256)",
    "git_commit=$((Get-GitCommitInfo).commit_hash)",
    "PUs=$PUs ThreadsPerRank=$ThreadsPerRank Domains=$Domains Seed=$Seed",
    "baseline_n=$($baseStats.n) baseline_mean=$($baseStats.mean) baseline_stddev=$($baseStats.stddev) baseline_cv_pct=$($baseStats.cv_pct)",
    "optimized_n=$($optStats.n) optimized_mean=$($optStats.mean) optimized_stddev=$($optStats.stddev) optimized_cv_pct=$($optStats.cv_pct)",
    "improvement_pct=$improvementPct",
    "statistically_supported_improvement=$(if($statisticallySupported){'yes'}else{'no'})",
    "improvement_not_statistically_proven=$(if($statisticallySupported){'no'}else{'yes'})"
) | Set-Content $summaryPath -Encoding utf8
Write-Host ""
Write-Host "Summary saved to: $summaryPath"
