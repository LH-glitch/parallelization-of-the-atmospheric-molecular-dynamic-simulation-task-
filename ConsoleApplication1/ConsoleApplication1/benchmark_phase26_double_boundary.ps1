# benchmark_phase26_double_boundary.ps1
# Phase 26: Double Boundary Evaluation -- benchmark script
# 4 configs x 4 PU counts.  DO NOT RUN automatically.
# Usage:
#   .\benchmark_phase26_double_boundary.ps1
#   .\benchmark_phase26_double_boundary.ps1 -Ranks 1,2,4,8
#   .\benchmark_phase26_double_boundary.ps1 -Workload hotspot
#   .\benchmark_phase26_double_boundary.ps1 -CheckP26Only

param(
    [int[]]  $Ranks    = @(2, 4, 8, 16),
    [string] $Workload = "uniform",
    [switch] $CheckP26Only
)

$ErrorActionPreference = 'Stop'
$exe    = ".\x64\Release\ConsoleApplication1.exe"
$mpiexe = "mpiexec"

function GetBlock {
    param([string]$output, [string]$blockName)
    $escaped = [regex]::Escape($blockName)
    if ($output -match "(?s)\[$escaped\](.*?)(?=\n\[|\z)") { return $Matches[1].Trim() }
    return ""
}

function GetField {
    param([string]$block, [string]$field)
    $escaped = [regex]::Escape($field)
    if ($block -match "(?m)^$escaped=(.*)$") { return $Matches[1].Trim() }
    return "N/A"
}

$configs = [ordered]@{
    "A_baseline"       = ""
    "B_phase26_only"   = "--phase26"
    "C_fullstack_no26" = "--phase8 --phase9 --phase10 --phase12 --phase13 --phase14 --phase16 --phase17 --phase18 --phase20 --phase21"
    "D_fullstack_p26"  = "--phase8 --phase9 --phase10 --phase12 --phase13 --phase14 --phase16 --phase17 --phase18 --phase20 --phase21 --phase26"
}

if ($Workload -ne "uniform") {
    foreach ($k in @($configs.Keys)) {
        $configs[$k] = ($configs[$k] + " --workload $Workload").Trim()
    }
}

if ($CheckP26Only) {
    Write-Host "`n=== Phase 26 quick check (2 PU, B_phase26_only) ===" -ForegroundColor Cyan
    $out = & $mpiexe -n 2 $exe "--phase26" "--benchmark-repetitions" "1" 2>&1 | Out-String
    foreach ($blk in @("BOUNDARY_ANALYSIS","BOUNDARY_COST_MODEL","BOUNDARY_DECISION","BOUNDARY_HOTSPOTS","DOUBLE_EVAL_EFFECTIVENESS","DOUBLE_EVAL_VALIDATION","DOUBLE_EVAL_SAFETY","PHASE26_VALIDATION")) {
        $content = GetBlock $out $blk
        if ($content) { Write-Host "`n--- [$blk] ---"; Write-Host $content }
    }
    return
}

$results = [System.Collections.Generic.List[PSCustomObject]]::new()

foreach ($cfg in $configs.GetEnumerator()) {
    foreach ($np in $Ranks) {
        Write-Host "Running $($cfg.Key) at $np PU ..." -ForegroundColor Yellow
        $runArgs = ($cfg.Value + " --benchmark-repetitions 3").Trim() -split '\s+'
        try { $out = & $mpiexe -n $np $exe @runArgs 2>&1 | Out-String }
        catch { Write-Warning "Run failed: $($_.Exception.Message)"; continue }

        $blkTime = GetBlock $out "OFFICIAL_RUNTIME"
        $blkBA   = GetBlock $out "BOUNDARY_ANALYSIS"
        $blkCM   = GetBlock $out "BOUNDARY_COST_MODEL"
        $blkBD   = GetBlock $out "BOUNDARY_DECISION"
        $blkHS   = GetBlock $out "BOUNDARY_HOTSPOTS"
        $blkEff  = GetBlock $out "DOUBLE_EVAL_EFFECTIVENESS"
        $blkVal  = GetBlock $out "DOUBLE_EVAL_VALIDATION"
        $blkSafe = GetBlock $out "DOUBLE_EVAL_SAFETY"
        $blkP26V = GetBlock $out "PHASE26_VALIDATION"
        $blkKB   = GetBlock $out "KNOWLEDGE_BASE_VALIDATION"

        $results.Add([PSCustomObject]@{
            Config         = $cfg.Key
            PU             = $np
            Runtime_s      = GetField $blkTime "median_runtime_s"
            Boundaries     = GetField $blkBA   "total_boundaries"
            GhostTotal     = GetField $blkBA   "ghost_particles_total"
            CostRatio      = GetField $blkCM   "cost_ratio"
            Decision       = GetField $blkBD   "decision"
            DoubleEvalBnd  = GetField $blkBD   "double_eval_boundaries"
            Reason         = GetField $blkBD   "reason"
            BytesBefore    = GetField $blkEff  "ghost_bytes_before"
            BytesSaved     = GetField $blkEff  "ghost_bytes_saved"
            MsgsSaved      = GetField $blkEff  "ghost_messages_saved"
            CommRedPct     = GetField $blkEff  "communication_reduction_percent"
            MsgRedPct      = GetField $blkEff  "ghost_message_reduction_percent"
            BenefPct       = GetField $blkEff  "expected_runtime_benefit_percent"
            Rec            = GetField $blkEff  "recommendation"
            PosMatch       = GetField $blkVal  "position_match"
            ForceMatch     = GetField $blkVal  "force_match"
            DetValid       = GetField $blkVal  "determinism_valid"
            DupForceErr    = GetField $blkSafe "duplicate_force_errors"
            OwnErrors      = GetField $blkSafe "ownership_errors"
            GhostErrors    = GetField $blkSafe "ghost_errors"
            Safe           = GetField $blkSafe "double_eval_safe"
            Validation     = GetField $blkP26V "validation"
            IntOk          = GetField $blkP26V "integration_ok"
            KB_Count       = GetField $blkKB   "total_records"
        })
    }
}

Write-Host "`n========== PHASE 26 BENCHMARK RESULTS ==========" -ForegroundColor Green

Write-Host "`n--- Boundary Analysis Summary ---"
$results | Format-Table Config, PU, Runtime_s, Boundaries, GhostTotal, DoubleEvalBnd -AutoSize

Write-Host "`n--- Cost Model and Decision ---"
$results | Format-Table Config, PU, CostRatio, Decision, Reason -AutoSize

Write-Host "`n--- Communication Reduction ---"
$results | Format-Table Config, PU, BytesBefore, BytesSaved, MsgsSaved, CommRedPct, MsgRedPct, BenefPct, Rec -AutoSize

Write-Host "`n--- Safety and Validation ---"
$results | Format-Table Config, PU, PosMatch, ForceMatch, DetValid, DupForceErr, OwnErrors, GhostErrors, Safe, Validation -AutoSize

Write-Host "`n--- KB Integration ---"
$results | Format-Table Config, PU, IntOk, KB_Count -AutoSize

if ($Workload -eq "hotspot" -or $Workload -eq "storm") {
    Write-Host "`n========== $($Workload.ToUpper()) FULL-DETAIL PASS (D_fullstack_p26, 8 PU) ==========" -ForegroundColor Cyan
    $hotArgs = "--phase8","--phase9","--phase10","--phase12","--phase13","--phase14","--phase16","--phase17","--phase18","--phase20","--phase21","--phase26","--workload",$Workload,"--benchmark-repetitions","3"
    $outHot = & $mpiexe -n 8 $exe @hotArgs 2>&1 | Out-String
    foreach ($blk in @("BOUNDARY_ANALYSIS","BOUNDARY_COST_MODEL","BOUNDARY_DECISION","BOUNDARY_HOTSPOTS","DOUBLE_EVAL_EFFECTIVENESS","DOUBLE_EVAL_VALIDATION","DOUBLE_EVAL_SAFETY","PHASE26_VALIDATION")) {
        $content = GetBlock $outHot $blk
        if ($content) { Write-Host "`n--- [$blk] ---"; Write-Host $content }
    }
}

Write-Host "`nDone." -ForegroundColor Green
