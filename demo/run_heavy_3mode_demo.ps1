# ============================================================================
# run_heavy_3mode_demo.ps1 -- Task 8/10: corrected, honest 3-mode demo.
#
# Task 10 update: Mode 3 now uses SAFE-mode AI starting from Mode 2's
# validated manual configuration (--ai-mode safe, memory flags WITHOUT any
# --reset-* flag) instead of a reset/cold TRAIN run. This is a direct
# consequence of Task 10's finding: a reset/cold TRAIN run exercises Phase
# 34's bandit selection from an untrained context, and even after Task 10's
# root-cause fix (cold contexts now correctly retain the validated default
# instead of drifting to array index 0), SAFE mode is the intended, no-
# exploration, auto-rollback-enabled mode for a PUBLIC demo -- TRAIN mode
# (exploration enabled) must never be used here (Task 10, Part 8).
#
#   1. EVERYTHING OFF          -- no phase flags, no AI flags (the TRUE baseline)
#   2. MANUAL OPTIMIZED, NO AI  -- all validated manual solutions, AI disabled
#   3. SAFE AI FROM MODE 2      -- Mode 2's config + RuntimeAIManager in SAFE
#                                  mode, memory loaded (not reset), automatic
#                                  rollback enabled, NOOP by default
#
# and reports three separate, clearly-attributed benefit/cost numbers
# instead of one conflated "improvement" percentage:
#   - benefit of manual solutions vs everything off (Mode 2 vs Mode 1)
#   - benefit or cost of AI vs manual solutions      (Mode 3 vs Mode 2)
#   - total benefit of full AI vs everything off      (Mode 3 vs Mode 1)
# ============================================================================
$ErrorActionPreference = "Stop"

$projectRoot = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $projectRoot "ConsoleApplication1\x64\Release\ConsoleApplication1.exe"

$mode1Output  = Join-Path $PSScriptRoot "mode1_everything_off_output.txt"
$mode2Output  = Join-Path $PSScriptRoot "mode2_manual_no_ai_output.txt"
$mode3Output  = Join-Path $PSScriptRoot "mode3_manual_plus_ai_output.txt"
$summaryOutput = Join-Path $PSScriptRoot "comparison_summary_3mode.txt"

if (-not (Test-Path $exe)) { throw "Release executable not found: $exe" }

Set-Location $PSScriptRoot
$env:OMP_NUM_THREADS = "4"; $env:OMP_DYNAMIC = "FALSE"; $env:OMP_PROC_BIND = "TRUE"

function Get-SimulationTime([string]$FilePath) {
    $match = Get-Content $FilePath -Encoding UTF8 |
        Select-String -Pattern "^simulation_s=([0-9.]+)$" | Select-Object -Last 1
    if ($match -and $match.Line -match "^simulation_s=([0-9.]+)$") { return [double]$Matches[1] }
    return 0.0
}
function Get-Field([string]$FilePath, [string]$FieldName) {
    $match = Get-Content $FilePath -Encoding UTF8 |
        Select-String -Pattern "^$FieldName=(.+)$" | Select-Object -Last 1
    if ($match -and $match.Line -match "^$FieldName=(.+)$") { return $Matches[1] }
    return "n/a"
}

$common = @("--fixed-domains","512","--workload","heavy","--threads","4","--seed","42","--determinism-check","--summary-only")
$manualFlags = @(
    "--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14",
    "--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32",
    "--phase35","--migration-mode","improved","--ghost-comm-mode","improved"
)
# Task 10, Part 8/9: SAFE mode, memory flags present but WITHOUT any
# --reset-* flag -- Mode 3 starts from whatever memory exists (or, on a
# fresh checkout with no prior memory, from the validated manual defaults
# Task 10's fix guarantees a cold context retains) and can only move away
# from Mode 2's configuration if a real, measured, rollback-protected
# improvement is found.
$aiFlags = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory","--ai-mode","safe")

Write-Host ""
Write-Host "========================================================"
Write-Host "MODE 1: EVERYTHING OFF (the true baseline)"
Write-Host "No manual optimization phases. No AI. Default migration"
Write-Host "and ghost-exchange behavior. This is NOT a 'manual"
Write-Host "solutions without AI' configuration -- it has none of the"
Write-Host "manual solutions enabled either."
Write-Host "========================================================"
$t1 = [System.Diagnostics.Stopwatch]::StartNew()
& mpiexec -n 4 $exe $common 2>&1 | Tee-Object -FilePath $mode1Output
$exit1 = $LASTEXITCODE; $t1.Stop()
if ($exit1 -ne 0) { throw "Mode 1 run failed with exit code $exit1." }

Write-Host ""
Write-Host "========================================================"
Write-Host "MODE 2: MANUAL OPTIMIZED, NO AI"
Write-Host "All validated manual solutions (Phase 6b-35, migration-mode"
Write-Host "improved, ghost-comm-mode improved) enabled. RuntimeAIManager"
Write-Host "and all AI-memory flags OFF. This run's configuration is"
Write-Host "Mode 3's starting point and performance floor."
Write-Host "========================================================"
$t2 = [System.Diagnostics.Stopwatch]::StartNew()
& mpiexec -n 4 $exe ($common + $manualFlags) 2>&1 | Tee-Object -FilePath $mode2Output
$exit2 = $LASTEXITCODE; $t2.Stop()
if ($exit2 -ne 0) { throw "Mode 2 run failed with exit code $exit2." }

Write-Host ""
Write-Host "========================================================"
Write-Host "MODE 3: SAFE-MODE AI STARTING FROM MODE 2'S CONFIGURATION"
Write-Host "Mode 2's full manual configuration plus Phase 33/34/36/37"
Write-Host "and RuntimeAIManager in SAFE mode (--ai-mode safe): no"
Write-Host "exploration, starts from the validated best-known"
Write-Host "configuration, automatic rollback enabled, NOOP by default."
Write-Host "NO --reset-* flags are passed -- this is NOT a cold/TRAIN run."
Write-Host "========================================================"
$t3 = [System.Diagnostics.Stopwatch]::StartNew()
& mpiexec -n 4 $exe ($common + $manualFlags + $aiFlags) 2>&1 | Tee-Object -FilePath $mode3Output
$exit3 = $LASTEXITCODE; $t3.Stop()
if ($exit3 -ne 0) { throw "Mode 3 run failed with exit code $exit3." }

$sim1 = Get-SimulationTime $mode1Output
$sim2 = Get-SimulationTime $mode2Output
$sim3 = Get-SimulationTime $mode3Output

$aiMode          = Get-Field $mode3Output "ai_operating_mode"
$memLoaded       = Get-Field $mode3Output "loaded_existing_memory"
$candidateOutcome = Get-Field $mode3Output "candidate_outcome"
$noopCount       = Get-Field $mode3Output "p34_noop_count"
$rollbackCount   = Get-Field $mode3Output "p34_rollbacks_created"
$noRegressionOk  = Get-Field $mode3Output "performance_no_regression_validation"
$retainedManual  = ($candidateOutcome -eq "noop") -or ($candidateOutcome -eq "rollback")
$foundImprovement = ($candidateOutcome -eq "accepted") -and ($sim3 -lt $sim2)

function PctFaster($from, $to) {
    if ($from -le 0) { return 0.0 }
    return 100.0 * ($from - $to) / $from
}
$manualVsOff   = PctFaster $sim1 $sim2   # benefit of manual solutions vs everything off
$aiVsManual    = PctFaster $sim2 $sim3   # benefit (or cost, if negative) of AI vs manual solutions
$totalVsOff    = PctFaster $sim1 $sim3   # total benefit of full AI vs everything off

$result = @(
    "SELF-OPTIMIZING DISTRIBUTED SIMULATION PLATFORM",
    "THREE-MODE COMPARISON DEMO (Task 10: Mode 3 is now SAFE-mode AI,",
    "not a reset/cold TRAIN run -- see Task 8/9/10 final reports)",
    "",
    "Configuration (identical across all 3 modes):",
    "MPI processes=4  OpenMP threads per process=4  Total software threads=16",
    "Particles=50000  Steps=1000  Fixed domains=512 (16 x 32)  Seed=42",
    "",
    "Mode 1 (everything off)          simulation_s=$([math]::Round($sim1,3))  wall_clock_s=$([math]::Round($t1.Elapsed.TotalSeconds,3))",
    "Mode 2 (manual, no AI)           simulation_s=$([math]::Round($sim2,3))  wall_clock_s=$([math]::Round($t2.Elapsed.TotalSeconds,3))",
    "Mode 3 (SAFE AI from Mode 2)     simulation_s=$([math]::Round($sim3,3))  wall_clock_s=$([math]::Round($t3.Elapsed.TotalSeconds,3))",
    "",
    "--- Mode 3 AI operating detail ---",
    "ai_operating_mode=$aiMode",
    "memory_loaded_status(phase34_mem_loaded)=$memLoaded",
    "best_known_baseline_runtime_s=$([math]::Round($sim2,3))",
    "candidate_runtime_s=$([math]::Round($sim3,3))",
    "noop_count=$noopCount",
    "rollback_count=$rollbackCount",
    "ai_retained_manual_configuration=$(if ($retainedManual) {'yes'} else {'no'})",
    "ai_found_proven_improvement=$(if ($foundImprovement) {'yes'} else {'no'})",
    "performance_no_regression_validation=$noRegressionOk",
    "",
    "Benefit of manual solutions vs everything off (Mode 2 vs Mode 1):",
    "  $([math]::Round($manualVsOff,2))% (positive = manual solutions faster)",
    "Benefit/cost of AI vs manual solutions (Mode 3 vs Mode 2):",
    "  $([math]::Round($aiVsManual,2))% (positive = AI faster than manual-only)",
    "Total benefit of full AI vs everything off (Mode 3 vs Mode 1):",
    "  $([math]::Round($totalVsOff,2))% (positive = full AI faster than baseline)",
    "",
    "If candidate_outcome is 'noop' or 'rollback', Mode 3 retained Mode 2's",
    "configuration and is EXPECTED to be approximately equal to Mode 2 within",
    "measured noise -- a small positive or negative aiVsManual percentage in",
    "that case reflects run-to-run noise, not a proven AI effect either way.",
    "",
    "NOTE: this is a SINGLE run per mode, for demo purposes only. Do not",
    "treat these exact percentages as statistically proven -- see",
    "reproducibility\AI_NO_REGRESSION_FINAL_REPORT.txt for the repeated-",
    "measurement (n>=5 per mode) statistics this project's actual",
    "performance claims are based on.",
    "",
    "Exit codes: mode1=$exit1 mode2=$exit2 mode3=$exit3"
)

$result | Set-Content $summaryOutput -Encoding UTF8
Write-Host ""
Write-Host "========================================================"
Write-Host "COMPARISON RESULT"
Write-Host "========================================================"
$result | ForEach-Object { Write-Host $_ }
Write-Host ""
Write-Host "Saved files:"
Write-Host $mode1Output
Write-Host $mode2Output
Write-Host $mode3Output
Write-Host $summaryOutput
