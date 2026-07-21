# ============================================================================
# run_scaling_matrix.ps1 -- run a workload across a list of MPI rank counts.
# Supports rank counts well above 16 (this script does not artificially cap
# PUs -- see Task 9 Part 7's audit of the codebase for any OTHER place that
# might). Warns, but does not block, when the requested rank count exceeds
# the machine's logical processors (use -AllowOversubscription to proceed
# without the warning turning into a hard stop for automated use).
#
# IMPORTANT: this script performs REAL mpiexec runs. On a single development
# workstation, rank counts above the number of logical processors are
# oversubscribed and results at those counts are NOT representative of true
# multi-node scaling -- see reproducibility\run_multi_node.ps1 and
# reproducibility\VALIDATION_STATUS.md for what has and has not actually
# been executed.
# ============================================================================
param(
    [int[]]$PUs = @(2,4,8,16),
    [int]$ThreadsPerRank = 1,
    [int]$Particles = 50000,
    [int]$Steps = 1000,
    [int]$Domains = 512,
    [int]$Seed = 42,
    [int]$Repetitions = 3,
    [ValidateSet("Off","Manual","AI")][string]$Mode = "Manual",
    [switch]$AllowOversubscription
)

. (Join-Path $PSScriptRoot "_common.ps1")

function Resolve-Workload {
    param([int]$P, [int]$S)
    if ($P -le 1000)   { return "debug" }
    if ($P -le 10000)  { return "medium" }
    if ($P -le 50000)  { return "heavy" }
    return "very_heavy"
}
$workload = Resolve-Workload -P $Particles -S $Steps

$root = Get-RepoRoot
$resultsRoot = Join-Path $root "reproducibility\results"
$isolationRoot = New-TimestampedDir -BaseDir $resultsRoot -Prefix "scaling_matrix_"

$logicalProcs = (Get-CimInstance -ClassName Win32_Processor | Select-Object -First 1).NumberOfLogicalProcessors

$common = @("--fixed-domains","$Domains","--workload",$workload,"--threads","$ThreadsPerRank",
            "--seed","$Seed","--determinism-check","--summary-only")
$manualFlags = @(
    "--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14",
    "--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32",
    "--phase35","--migration-mode","improved","--ghost-comm-mode","improved"
)
$aiFlags = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory")
$modeArgs = switch ($Mode) {
    "Off"    { @() }
    "Manual" { $manualFlags }
    "AI"     { $manualFlags + $aiFlags }
}

Write-Host "========================================================"
Write-Host "SCALING MATRIX -- Mode=$Mode, workload=$workload, domains=$Domains, threads/rank=$ThreadsPerRank"
Write-Host "PU list: $($PUs -join ', ')"
Write-Host "Logical processors on this machine: $logicalProcs"
Write-Host "Results directory: $isolationRoot"
Write-Host "========================================================"

$allSummaryLines = @("SCALING MATRIX SUMMARY", "date_time=$(Get-Date -Format o)",
    "executable_sha256=$(Get-ExeSha256)", "git_commit=$((Get-GitCommitInfo).commit_hash)",
    "Mode=$Mode workload=$workload domains=$Domains threads_per_rank=$ThreadsPerRank seed=$Seed repetitions=$Repetitions",
    "logical_processors=$logicalProcs", "")

foreach ($pu in $PUs) {
    $requestedThreads = $pu * $ThreadsPerRank
    if ($requestedThreads -gt $logicalProcs) {
        Write-Host "[WARN] PUs=$pu x ThreadsPerRank=$ThreadsPerRank = $requestedThreads software threads > $logicalProcs logical processors on this machine."
        if (-not $AllowOversubscription) {
            Write-Host "        Proceeding anyway (oversubscribed) -- pass -AllowOversubscription to silence this warning."
        }
    }
    $simTimes = New-Object System.Collections.Generic.List[double]
    for ($i = 1; $i -le $Repetitions; $i++) {
        $label = "PU${pu}_rep$i"
        Write-Host "Running $label ($pu ranks x $ThreadsPerRank threads) ..."
        $r = Invoke-IsolatedRun -IsolationRoot $isolationRoot -RunLabel $label -Ranks $pu -ExeArgs ($common + $modeArgs)
        $simS = Get-SimulationSeconds -Path $r.output_path
        if ($null -ne $simS) { $simTimes.Add($simS) }
        Write-Host "  simulation_s=$simS exit=$($r.exit_code) completed=$($r.completed)"
        if (-not $r.completed) {
            Write-Host "  [WARN] Run did not complete within the timeout -- process was killed. Treat this PU count as UNVALIDATED, not failed-fast."
        }
    }
    $s = Get-Statistics -Values $simTimes.ToArray()
    $line = "PUs=$pu n=$($s.n) mean=$([math]::Round($s.mean,3)) median=$([math]::Round($s.median,3)) min=$([math]::Round($s.min,3)) max=$([math]::Round($s.max,3)) stddev=$([math]::Round($s.stddev,3)) cv_pct=$([math]::Round($s.cv_pct,2)) oversubscribed=$($requestedThreads -gt $logicalProcs)"
    $allSummaryLines += $line
    Write-Host $line
}

$summaryPath = Join-Path $isolationRoot "scaling_summary.txt"
$allSummaryLines | Set-Content $summaryPath -Encoding utf8
Write-Host ""
Write-Host "Summary saved to: $summaryPath"
Write-Host ""
Write-Host "NOTE: PU counts above this machine's logical processor count ($logicalProcs)"
Write-Host "were executed but are OVERSUBSCRIBED single-node runs, not true distributed"
Write-Host "multi-node scaling. See reproducibility\run_multi_node.ps1 for real multi-node"
Write-Host "templates and reproducibility\VALIDATION_STATUS.md for what has actually been run."
