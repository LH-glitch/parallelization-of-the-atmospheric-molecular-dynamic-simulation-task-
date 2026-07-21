# ============================================================================
# run_heavy_3mode.ps1 -- parameterized, repeatable 3-mode (Off / Manual / AI)
# heavy benchmark. Every repetition runs in a FRESH, ISOLATED working
# directory (own copy of the executable, no shared checkpoint/AI-memory/
# knowledge-base files between repetitions) -- see Task 9 Part 2's finding
# that shared-file contamination is NOT the cause of Mode B's run-to-run
# variability, but isolation is still the correct, defensible default for
# any reproducibility claim.
#
# Results are written to a NEW timestamped directory every invocation --
# earlier runs are never overwritten.
# ============================================================================
param(
    [int]$PUs = 4,
    [int]$ThreadsPerRank = 4,
    [int]$Particles = 50000,   # informational only -- see NOTE below
    [int]$Steps = 1000,        # informational only -- see NOTE below
    [int]$Domains = 512,
    [int]$Seed = 42,
    [int]$Repetitions = 5
)

. (Join-Path $PSScriptRoot "_common.ps1")

# NOTE: the underlying executable ties particle/step count to a --workload
# preset (debug=1000p/100s, medium=10000p/500s, heavy=50000p/1000s,
# very_heavy=100000p/2000s), not to free-form --particles/--steps flags.
# This script maps the requested -Particles/-Steps to the closest matching
# preset and WARNS if they don't match one exactly, rather than silently
# reinterpreting the request.
function Resolve-Workload {
    param([int]$P, [int]$S)
    if ($P -eq 1000   -and $S -eq 100)  { return "debug" }
    if ($P -eq 10000  -and $S -eq 500)  { return "medium" }
    if ($P -eq 50000  -and $S -eq 1000) { return "heavy" }
    if ($P -eq 100000 -and $S -eq 2000) { return "very_heavy" }
    Write-Host "[WARN] Particles=$P/Steps=$S do not match a built-in workload preset exactly."
    Write-Host "       Falling back to the closest preset by particle count."
    if ($P -le 1000)   { return "debug" }
    if ($P -le 10000)  { return "medium" }
    if ($P -le 50000)  { return "heavy" }
    return "very_heavy"
}
$workload = Resolve-Workload -P $Particles -S $Steps

$root = Get-RepoRoot
$resultsRoot = Join-Path $root "reproducibility\results"
$isolationRoot = New-TimestampedDir -BaseDir $resultsRoot -Prefix "heavy_3mode_"

$env:OMP_NUM_THREADS = "$ThreadsPerRank"; $env:OMP_DYNAMIC = "FALSE"; $env:OMP_PROC_BIND = "TRUE"

$common = @("--fixed-domains","$Domains","--workload",$workload,"--threads","$ThreadsPerRank",
            "--seed","$Seed","--determinism-check","--summary-only")
$manualFlags = @(
    "--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14",
    "--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32",
    "--phase35","--migration-mode","improved","--ghost-comm-mode","improved"
)
$aiFlags = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory")

$logicalProcs = (Get-CimInstance -ClassName Win32_Processor | Select-Object -First 1).NumberOfLogicalProcessors
$requestedThreads = $PUs * $ThreadsPerRank
if ($requestedThreads -gt $logicalProcs) {
    Write-Host "[WARN] Requesting $PUs ranks x $ThreadsPerRank threads = $requestedThreads software threads,"
    Write-Host "       but this machine has only $logicalProcs logical processors. Oversubscription will occur."
}

function Run-Mode {
    param([string]$ModeName, [string[]]$ExtraArgs, [int]$N)
    $simTimes = New-Object System.Collections.Generic.List[double]
    $records = @()
    for ($i = 1; $i -le $N; $i++) {
        $label = "$ModeName`_rep$i"
        Write-Host "Running $label ..."
        $r = Invoke-IsolatedRun -IsolationRoot $isolationRoot -RunLabel $label -Ranks $PUs -ExeArgs ($common + $ExtraArgs)
        $simS = Get-SimulationSeconds -Path $r.output_path
        if ($null -ne $simS) { $simTimes.Add($simS) }
        $records += [ordered]@{
            label=$label; exit_code=$r.exit_code; wallclock_s=$r.wallclock_s; simulation_s=$simS
            command=$r.command; output_path=$r.output_path
        }
        Write-Host "  simulation_s=$simS wallclock_s=$([math]::Round($r.wallclock_s,3)) exit=$($r.exit_code)"
    }
    return @{ records = $records; stats = (Get-Statistics -Values $simTimes.ToArray()) }
}

Write-Host "========================================================"
Write-Host "HEAVY 3-MODE REPRODUCTION -- $PUs ranks x $ThreadsPerRank threads, workload=$workload, domains=$Domains, seed=$Seed, reps=$Repetitions"
Write-Host "Results directory: $isolationRoot"
Write-Host "========================================================"

$offResult    = Run-Mode -ModeName "Off"    -ExtraArgs @()                       -N $Repetitions
$manualResult = Run-Mode -ModeName "Manual" -ExtraArgs $manualFlags              -N $Repetitions
$aiResult     = Run-Mode -ModeName "AI"     -ExtraArgs ($manualFlags + $aiFlags) -N $Repetitions

$gitInfo = Get-GitCommitInfo
$summaryLines = @(
    "HEAVY 3-MODE REPRODUCTION SUMMARY",
    "date_time=$(Get-Date -Format o)",
    "executable_sha256=$(Get-ExeSha256)",
    "git_commit=$($gitInfo.commit_hash) dirty=$($gitInfo.is_dirty)",
    "PUs=$PUs ThreadsPerRank=$ThreadsPerRank workload=$workload domains=$Domains seed=$Seed repetitions=$Repetitions",
    ""
)
foreach ($pair in @(@("Off",$offResult), @("Manual",$manualResult), @("AI",$aiResult))) {
    $name = $pair[0]; $res = $pair[1]; $s = $res.stats
    $summaryLines += "--- Mode $name ---"
    $summaryLines += "n=$($s.n) mean=$([math]::Round($s.mean,3)) median=$([math]::Round($s.median,3)) min=$([math]::Round($s.min,3)) max=$([math]::Round($s.max,3)) stddev=$([math]::Round($s.stddev,3)) cv_pct=$([math]::Round($s.cv_pct,2)) ci95=[$([math]::Round($s.ci95_low,3)), $([math]::Round($s.ci95_high,3))]"
}
if ($offResult.stats.mean -gt 0) {
    $manualVsOff = 100.0 * ($offResult.stats.mean - $manualResult.stats.mean) / $offResult.stats.mean
    $aiVsOff     = 100.0 * ($offResult.stats.mean - $aiResult.stats.mean) / $offResult.stats.mean
    $aiVsManual  = if ($manualResult.stats.mean -gt 0) { 100.0 * ($manualResult.stats.mean - $aiResult.stats.mean) / $manualResult.stats.mean } else { 0 }
    $summaryLines += ""
    $summaryLines += "manual_vs_off_pct=$([math]::Round($manualVsOff,2))"
    $summaryLines += "ai_vs_manual_pct=$([math]::Round($aiVsManual,2))"
    $summaryLines += "ai_vs_off_pct=$([math]::Round($aiVsOff,2))"
}

$summaryPath = Join-Path $isolationRoot "summary.txt"
$summaryLines | Set-Content $summaryPath -Encoding utf8
$summaryLines | ForEach-Object { Write-Host $_ }
Write-Host ""
Write-Host "Full results directory: $isolationRoot"
Write-Host "Summary: $summaryPath"
