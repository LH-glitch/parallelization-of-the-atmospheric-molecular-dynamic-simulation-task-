# benchmark_phase25_receiver_migration.ps1
# Phase 25: Receiver-Side Predictive Migration -- benchmark script
# 4 configs x 4 PU counts.  DO NOT RUN automatically.
# Usage:
#   .\benchmark_phase25_receiver_migration.ps1
#   .\benchmark_phase25_receiver_migration.ps1 -Ranks 1,2,4,8
#   .\benchmark_phase25_receiver_migration.ps1 -Workload hotspot
#   .\benchmark_phase25_receiver_migration.ps1 -CheckP25Only

param(
    [int[]]  $Ranks    = @(2, 4, 8, 16),
    [string] $Workload = "uniform",
    [switch] $CheckP25Only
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
    "B_phase25_only"   = "--phase25"
    "C_fullstack_no25" = "--phase8 --phase9 --phase10 --phase12 --phase13 --phase14 --phase16 --phase17 --phase18 --phase20 --phase21"
    "D_fullstack_p25"  = "--phase8 --phase9 --phase10 --phase12 --phase13 --phase14 --phase16 --phase17 --phase18 --phase20 --phase21 --phase25"
}

if ($Workload -ne "uniform") {
    foreach ($k in @($configs.Keys)) {
        $configs[$k] = ($configs[$k] + " --workload $Workload").Trim()
    }
}

if ($CheckP25Only) {
    Write-Host "`n=== Phase 25 quick check (2 PU, B_phase25_only) ===" -ForegroundColor Cyan
    $out = & $mpiexe -n 2 $exe "--phase25" "--benchmark-repetitions" "1" 2>&1 | Out-String
    foreach ($blk in @("RECEIVER_GHOST_STATUS","RECEIVER_MIGRATION_DECISION","RECEIVER_GHOST_VALIDATION","RECEIVER_FALLBACK","RECEIVER_MIGRATION_EFFECTIVENESS","RECEIVER_MIGRATION_SAFETY","PHASE25_VALIDATION")) {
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
        $blkGS   = GetBlock $out "RECEIVER_GHOST_STATUS"
        $blkDec  = GetBlock $out "RECEIVER_MIGRATION_DECISION"
        $blkVal  = GetBlock $out "RECEIVER_GHOST_VALIDATION"
        $blkFB   = GetBlock $out "RECEIVER_FALLBACK"
        $blkEff  = GetBlock $out "RECEIVER_MIGRATION_EFFECTIVENESS"
        $blkSafe = GetBlock $out "RECEIVER_MIGRATION_SAFETY"
        $blkP25V = GetBlock $out "PHASE25_VALIDATION"
        $blkKB   = GetBlock $out "KNOWLEDGE_BASE_VALIDATION"

        $results.Add([PSCustomObject]@{
            Config         = $cfg.Key
            PU             = $np
            Runtime_s      = GetField $blkTime "median_runtime_s"
            GhostExists    = GetField $blkGS   "ghost_exists"
            GhostValid     = GetField $blkGS   "ghost_valid"
            Candidates     = GetField $blkGS   "candidates_analyzed"
            OwnEligible    = GetField $blkGS   "ownership_eligible"
            TransferMode   = GetField $blkDec  "transfer_mode"
            OwnTransfers   = GetField $blkEff  "ownership_transfers"
            FullSaved      = GetField $blkEff  "full_transfers_saved"
            BytesBefore    = GetField $blkEff  "bytes_sent_before"
            BytesSaved     = GetField $blkEff  "bytes_saved"
            CommRedPct     = GetField $blkEff  "communication_reduction_percent"
            BenefPct       = GetField $blkEff  "expected_runtime_benefit_percent"
            Rec            = GetField $blkEff  "recommendation"
            FallbackCount  = GetField $blkFB   "fallback_count"
            OwnErrors      = GetField $blkSafe "ownership_errors"
            DupPart        = GetField $blkSafe "duplicate_particles"
            MissPart       = GetField $blkSafe "missing_particles"
            GhostValFails  = GetField $blkSafe "ghost_validation_failures"
            Safe           = GetField $blkSafe "receiver_migration_safe"
            Validation     = GetField $blkP25V "validation"
            DetValid       = GetField $blkP25V "determinism_valid"
            IntOk          = GetField $blkP25V "integration_ok"
            KB_Count       = GetField $blkKB   "total_records"
        })
    }
}

Write-Host "`n========== PHASE 25 BENCHMARK RESULTS ==========" -ForegroundColor Green

Write-Host "`n--- Ghost Analysis Summary ---"
$results | Format-Table Config, PU, Runtime_s, GhostExists, GhostValid, Candidates, OwnEligible -AutoSize

Write-Host "`n--- Migration Effectiveness ---"
$results | Format-Table Config, PU, OwnTransfers, FullSaved, BytesSaved, CommRedPct, BenefPct, Rec -AutoSize

Write-Host "`n--- Safety Validation ---"
$results | Format-Table Config, PU, FallbackCount, OwnErrors, DupPart, MissPart, GhostValFails, Safe, Validation -AutoSize

Write-Host "`n--- KB Integration ---"
$results | Format-Table Config, PU, DetValid, IntOk, KB_Count -AutoSize

if ($Workload -eq "hotspot") {
    Write-Host "`n========== HOTSPOT FULL-DETAIL PASS (D_fullstack_p25, 8 PU) ==========" -ForegroundColor Cyan
    $hotArgs = "--phase8","--phase9","--phase10","--phase12","--phase13","--phase14","--phase16","--phase17","--phase18","--phase20","--phase21","--phase25","--workload","hotspot","--benchmark-repetitions","3"
    $outHot = & $mpiexe -n 8 $exe @hotArgs 2>&1 | Out-String
    foreach ($blk in @("RECEIVER_GHOST_STATUS","RECEIVER_MIGRATION_DECISION","RECEIVER_GHOST_VALIDATION","RECEIVER_FALLBACK","RECEIVER_MIGRATION_EFFECTIVENESS","RECEIVER_MIGRATION_SAFETY","PHASE25_VALIDATION")) {
        $content = GetBlock $outHot $blk
        if ($content) { Write-Host "`n--- [$blk] ---"; Write-Host $content }
    }
}

Write-Host "`nDone." -ForegroundColor Green
