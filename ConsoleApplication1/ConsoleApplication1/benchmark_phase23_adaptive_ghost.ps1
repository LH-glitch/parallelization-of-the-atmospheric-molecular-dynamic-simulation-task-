# benchmark_phase23_adaptive_ghost.ps1
# Phase 23: Adaptive Dynamic Ghost Regions -- benchmark script
# 4 configs x 4 PU counts.  DO NOT RUN automatically.
# Usage:
#   .\benchmark_phase23_adaptive_ghost.ps1
#   .\benchmark_phase23_adaptive_ghost.ps1 -Ranks 1,2,4,8
#   .\benchmark_phase23_adaptive_ghost.ps1 -Workload hotspot
#   .\benchmark_phase23_adaptive_ghost.ps1 -CheckP23Only
#
# Configs:
#   A_baseline        -- no optional phases
#   B_phase23_only    -- --phase23 only
#   C_fullstack_no23  -- full stack without Phase 23
#   D_fullstack_p23   -- full stack + Phase 23

param(
    [int[]]   $Ranks      = @(2, 4, 8, 16),
    [string]  $Workload   = "uniform",
    [switch]  $CheckP23Only
)

$ErrorActionPreference = 'Stop'
$exe    = ".\x64\Release\ConsoleApplication1.exe"
$mpiexe = "mpiexec"

# ── Helper: extract a named block from captured output ─────────────────────────
function GetBlock {
    param([string]$output, [string]$blockName)
    $escaped = [regex]::Escape($blockName)
    if ($output -match "(?s)\[$escaped\](.*?)(?=\n\[|\z)") {
        return $Matches[1].Trim()
    }
    return ""
}

function GetField {
    param([string]$block, [string]$field)
    $escaped = [regex]::Escape($field)
    if ($block -match "(?m)^$escaped=(.*)$") {
        return $Matches[1].Trim()
    }
    return "N/A"
}

# ── Configuration table ────────────────────────────────────────────────────────
$configs = [ordered]@{
    "A_baseline"       = ""
    "B_phase23_only"   = "--phase8 --phase23"
    "C_fullstack_no23" = "--phase8 --phase9 --phase10 --phase12 --phase13 --phase14 --phase16 --phase17 --phase18 --phase20 --phase21"
    "D_fullstack_p23"  = "--phase8 --phase9 --phase10 --phase12 --phase13 --phase14 --phase16 --phase17 --phase18 --phase20 --phase21 --phase23"
}

if ($Workload -ne "uniform") {
    foreach ($k in @($configs.Keys)) {
        $configs[$k] = $configs[$k] + " --workload $Workload"
    }
}

if ($CheckP23Only) {
    Write-Host "`n=== Phase 23 quick check (2 PU, debug workload, B_phase23_only) ===" -ForegroundColor Cyan
    $args23 = "--phase8 --phase23 --benchmark-repetitions 1"
    $out = & $mpiexe -n 2 $exe $args23 2>&1 | Out-String
    Write-Host "`n--- [ADAPTIVE_GHOST_ANALYSIS] ---"
    Write-Host (GetBlock $out "ADAPTIVE_GHOST_ANALYSIS")
    Write-Host "`n--- [ADAPTIVE_GHOST_REGION] ---"
    Write-Host (GetBlock $out "ADAPTIVE_GHOST_REGION")
    Write-Host "`n--- [ADAPTIVE_GHOST_SAFETY] ---"
    Write-Host (GetBlock $out "ADAPTIVE_GHOST_SAFETY")
    Write-Host "`n--- [ADAPTIVE_GHOST_EFFECTIVENESS] ---"
    Write-Host (GetBlock $out "ADAPTIVE_GHOST_EFFECTIVENESS")
    Write-Host "`n--- [PHASE23_VALIDATION] ---"
    Write-Host (GetBlock $out "PHASE23_VALIDATION")
    return
}

# ── Results accumulator ────────────────────────────────────────────────────────
$results = [System.Collections.Generic.List[PSCustomObject]]::new()

foreach ($cfg in $configs.GetEnumerator()) {
    foreach ($np in $Ranks) {
        Write-Host "Running $($cfg.Key) at $np PU ..." -ForegroundColor Yellow
        $runArgs = $cfg.Value + " --benchmark-repetitions 3"
        try {
            $out = & $mpiexe -n $np $exe $runArgs 2>&1 | Out-String
        } catch {
            Write-Warning "Run failed: $($_.Exception.Message)"
            continue
        }

        # Extract blocks
        $blkTime  = GetBlock $out "OFFICIAL_RUNTIME"
        $blkAna   = GetBlock $out "ADAPTIVE_GHOST_ANALYSIS"
        $blkReg   = GetBlock $out "ADAPTIVE_GHOST_REGION"
        $blkSafe  = GetBlock $out "ADAPTIVE_GHOST_SAFETY"
        $blkEff   = GetBlock $out "ADAPTIVE_GHOST_EFFECTIVENESS"
        $blkVal   = GetBlock $out "PHASE23_VALIDATION"
        $blkKB    = GetBlock $out "KNOWLEDGE_BASE_VALIDATION"

        $runtime    = GetField $blkTime "median_runtime_s"
        $action     = GetField $blkReg  "action"
        $oldSize    = GetField $blkReg  "old_size"
        $newSize    = GetField $blkReg  "new_size"
        $shrinkEvt  = GetField $blkReg  "shrink_events"
        $expandEvt  = GetField $blkReg  "expand_events"
        $redPct     = GetField $blkEff  "ghost_reduction_percent"
        $benefPct   = GetField $blkEff  "expected_benefit_percent"
        $rec        = GetField $blkEff  "recommendation"
        $fnNbr      = GetField $blkSafe "false_negative_neighbors"
        $missGhost  = GetField $blkSafe "missing_ghosts"
        $ownErr     = GetField $blkSafe "ownership_errors"
        $safeFlag   = GetField $blkSafe "adaptive_ghost_safe"
        $p23Valid   = GetField $blkVal  "phase23_validation"
        $detValid   = GetField $blkVal  "determinism_valid"
        $intOk      = GetField $blkVal  "integration_ok"
        $kbCount    = GetField $blkKB   "total_records"

        $results.Add([PSCustomObject]@{
            Config      = $cfg.Key
            PU          = $np
            Runtime_s   = $runtime
            Action      = $action
            OldSize     = $oldSize
            NewSize     = $newSize
            ShrinkEvt   = $shrinkEvt
            ExpandEvt   = $expandEvt
            RedPct      = $redPct
            BenefPct    = $benefPct
            Rec         = $rec
            FN_Nbr      = $fnNbr
            MissGhost   = $missGhost
            OwnErr      = $ownErr
            Safe        = $safeFlag
            P23Valid    = $p23Valid
            DetValid    = $detValid
            IntOk       = $intOk
            KB_Count    = $kbCount
        })
    }
}

# ── Summary tables ─────────────────────────────────────────────────────────────
Write-Host "`n========== PHASE 23 BENCHMARK RESULTS ==========" -ForegroundColor Green
Write-Host "`n--- Runtime Summary ---"
$results | Format-Table Config, PU, Runtime_s, Action, ShrinkEvt, ExpandEvt, RedPct -AutoSize

Write-Host "`n--- Ghost Reduction and Recommendation ---"
$results | Format-Table Config, PU, OldSize, NewSize, RedPct, BenefPct, Rec -AutoSize

Write-Host "`n--- Safety Validation ---"
$results | Format-Table Config, PU, FN_Nbr, MissGhost, OwnErr, Safe, P23Valid, DetValid, IntOk -AutoSize

Write-Host "`n--- KB Integration ---"
$results | Format-Table Config, PU, KB_Count -AutoSize

# ── Hotspot full-detail pass ───────────────────────────────────────────────────
if ($Workload -eq "hotspot") {
    Write-Host "`n========== HOTSPOT FULL-DETAIL PASS (D_fullstack_p23, 8 PU) ==========" -ForegroundColor Cyan
    $hotArgs = "--phase8 --phase9 --phase10 --phase12 --phase13 --phase14 --phase16 --phase17 --phase18 --phase20 --phase21 --phase23 --workload hotspot --benchmark-repetitions 3"
    $outHot = & $mpiexe -n 8 $exe $hotArgs 2>&1 | Out-String

    foreach ($blk in @("ADAPTIVE_GHOST_ANALYSIS","STABLE_DOMAIN","ACTIVE_DOMAIN","ADAPTIVE_GHOST_REGION","ADAPTIVE_GHOST_SAFETY","ADAPTIVE_GHOST_EFFECTIVENESS","PHASE23_VALIDATION")) {
        $content = GetBlock $outHot $blk
        if ($content) {
            Write-Host "`n--- [$blk] ---"
            Write-Host $content
        }
    }
}

Write-Host "`nDone." -ForegroundColor Green
