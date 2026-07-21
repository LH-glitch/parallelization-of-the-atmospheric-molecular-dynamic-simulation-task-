# ============================================================================
# run_quick_validation.ps1 -- short reviewer/teacher validation run.
# Uses a small workload (not the heavy 50000-particle/1000-step config) so a
# reviewer gets a PASS/FAIL answer in well under a minute, with the same
# validation markers the full benchmark suite checks.
# ============================================================================
. (Join-Path $PSScriptRoot "_common.ps1")

$root = Get-RepoRoot
$outDir = Join-Path $root "reproducibility\quick_validation"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$ts = Get-Date -Format "yyyyMMdd_HHmmss"
$isolationRoot = Join-Path $outDir $ts
New-Item -ItemType Directory -Force -Path $isolationRoot | Out-Null

$env:OMP_NUM_THREADS = "2"; $env:OMP_DYNAMIC = "FALSE"; $env:OMP_PROC_BIND = "TRUE"

$exeArgs = @(
    "--fixed-domains","16","--workload","debug",
    "--threads","2","--seed","42","--determinism-check","--summary-only"
)

Write-Host "Running a short (2 ranks x 2 threads, DEBUG workload = 1000 particles, 100 steps) validation..."
$run = Invoke-IsolatedRun -IsolationRoot $isolationRoot -RunLabel "quick_check" -Ranks 2 -ExeArgs $exeArgs

$outPath = Join-Path $outDir "quick_validation_$ts.txt"
Copy-Item $run.output_path $outPath -Force

$markers = @(
    "integration_ok","determinism_valid","runtime_ai_manager_validation",
    "rank_consistency_failures","physics_unchanged","illegal_runtime_flag_writes",
    "illegal_runtime_parameter_writes","duplicate_applications"
)
$results = [ordered]@{}
foreach ($m in $markers) {
    $results[$m] = Get-FieldFromOutput -Path $outPath -FieldName $m
}

$pass = $true
if ($run.exit_code -ne 0)                         { $pass = $false }
if ($results["integration_ok"] -ne "yes")         { $pass = $false }
if ($results["determinism_valid"] -ne "yes")      { $pass = $false }
if ($results["runtime_ai_manager_validation"] -and $results["runtime_ai_manager_validation"] -ne "yes") { $pass = $false }
if ($results["rank_consistency_failures"] -and [int]$results["rank_consistency_failures"] -ne 0) { $pass = $false }

$summary = @(
    "QUICK VALIDATION SUMMARY",
    "date_time=$(Get-Date -Format o)",
    "executable_sha256=$(Get-ExeSha256)",
    "git_commit=$((Get-GitCommitInfo).commit_hash)",
    "command=$($run.command)",
    "exit_code=$($run.exit_code)",
    "wallclock_s=$([math]::Round($run.wallclock_s,3))",
    "--- validation markers ---"
) + ($results.Keys | ForEach-Object { "$_=$($results[$_])" }) + @(
    "--- overall result ---",
    "PASS_FAIL=$(if ($pass) {'PASS'} else {'FAIL'})"
)

$summaryPath = Join-Path $outDir "quick_validation_summary_$ts.txt"
$summary | Set-Content $summaryPath -Encoding utf8
$summary | ForEach-Object { Write-Host $_ }
Write-Host ""
Write-Host "Full output saved to:    $outPath"
Write-Host "Summary saved to:        $summaryPath"
