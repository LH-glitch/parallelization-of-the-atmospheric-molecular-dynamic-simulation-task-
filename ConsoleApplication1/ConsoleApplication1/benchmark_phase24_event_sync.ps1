# benchmark_phase24_event_sync.ps1
# Phase 24: Event-Based Synchronization -- benchmark script
# 4 configs x 4 PU counts.  DO NOT RUN automatically.
# Usage:
#   .\benchmark_phase24_event_sync.ps1
#   .\benchmark_phase24_event_sync.ps1 -Ranks 1,2,4,8
#   .\benchmark_phase24_event_sync.ps1 -Workload hotspot
#   .\benchmark_phase24_event_sync.ps1 -CheckP24Only
#
# Configs:
#   A_baseline         -- no optional phases
#   B_phase24_only     -- --phase24 only
#   C_fullstack_no24   -- full stack without Phase 24
#   D_fullstack_p24    -- full stack + Phase 24

param(
    [int[]]   $Ranks     = @(2, 4, 8, 16),
    [string]  $Workload  = "uniform",
    [switch]  $CheckP24Only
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
    "B_phase24_only"   = "--phase24"
    "C_fullstack_no24" = "--phase8 --phase9 --phase10 --phase12 --phase13 --phase14 --phase16 --phase17 --phase18 --phase20 --phase21"
    "D_fullstack_p24"  = "--phase8 --phase9 --phase10 --phase12 --phase13 --phase14 --phase16 --phase17 --phase18 --phase20 --phase21 --phase24"
}

if ($Workload -ne "uniform") {
    foreach ($k in @($configs.Keys)) {
        $configs[$k] = ($configs[$k] + " --workload $Workload").Trim()
    }
}

if ($CheckP24Only) {
    Write-Host "`n=== Phase 24 quick check (2 PU, debug workload, B_phase24_only) ===" -ForegroundColor Cyan
    $out = & $mpiexe -n 2 $exe "--phase24" "--benchmark-repetitions" "1" 2>&1 | Out-String
    foreach ($blk in @("EVENT_DETECTION","EVENT_CLASSIFICATION","EVENT_SYNC_TRIGGER","EVENT_SYNC_EFFECTIVENESS","EVENT_SYNC_SAFETY","EVENT_HISTORY","PHASE24_VALIDATION")) {
        $content = GetBlock $out $blk
        if ($content) {
            Write-Host "`n--- [$blk] ---"
            Write-Host $content
        }
    }
    return
}

# ── Results accumulator ────────────────────────────────────────────────────────
$results = [System.Collections.Generic.List[PSCustomObject]]::new()

foreach ($cfg in $configs.GetEnumerator()) {
    foreach ($np in $Ranks) {
        Write-Host "Running $($cfg.Key) at $np PU ..." -ForegroundColor Yellow
        $runArgs = ($cfg.Value + " --benchmark-repetitions 3").Trim() -split '\s+'
        try {
            $out = & $mpiexe -n $np $exe @runArgs 2>&1 | Out-String
        } catch {
            Write-Warning "Run failed: $($_.Exception.Message)"
            continue
        }

        $blkTime  = GetBlock $out "OFFICIAL_RUNTIME"
        $blkDet   = GetBlock $out "EVENT_DETECTION"
        $blkCls   = GetBlock $out "EVENT_CLASSIFICATION"
        $blkTrg   = GetBlock $out "EVENT_SYNC_TRIGGER"
        $blkEff   = GetBlock $out "EVENT_SYNC_EFFECTIVENESS"
        $blkSafe  = GetBlock $out "EVENT_SYNC_SAFETY"
        $blkHist  = GetBlock $out "EVENT_HISTORY"
        $blkVal   = GetBlock $out "PHASE24_VALIDATION"
        $blkKB    = GetBlock $out "KNOWLEDGE_BASE_VALIDATION"

        $results.Add([PSCustomObject]@{
            Config        = $cfg.Key
            PU            = $np
            Runtime_s     = GetField $blkTime "median_runtime_s"
            EventType     = GetField $blkCls  "event_type"
            Severity      = GetField $blkCls  "severity"
            EventScore    = GetField $blkCls  "event_score"
            TriggerSync   = GetField $blkTrg  "trigger_sync"
            SyncsBefore   = GetField $blkEff  "sync_calls_before"
            SyncsAfter    = GetField $blkEff  "sync_calls_after"
            RedPct        = GetField $blkEff  "sync_reduction_percent"
            BenefPct      = GetField $blkEff  "expected_benefit_percent"
            Rec           = GetField $blkEff  "recommendation"
            MissedSyncs   = GetField $blkSafe "missed_required_syncs"
            ConsistErr    = GetField $blkSafe "consistency_errors"
            OwnErr        = GetField $blkSafe "ownership_errors"
            DetFail       = GetField $blkSafe "determinism_failures"
            Safe          = GetField $blkSafe "event_sync_safe"
            MajorEvt      = GetField $blkHist "major_events"
            CritEvt       = GetField $blkHist "critical_events"
            SyncsTriggered= GetField $blkHist "syncs_triggered"
            P24Valid      = GetField $blkVal  "validation"
            DetValid      = GetField $blkVal  "determinism_valid"
            IntOk         = GetField $blkVal  "integration_ok"
            KB_Count      = GetField $blkKB   "total_records"
        })
    }
}

# ── Summary tables ─────────────────────────────────────────────────────────────
Write-Host "`n========== PHASE 24 BENCHMARK RESULTS ==========" -ForegroundColor Green

Write-Host "`n--- Event Detection Summary ---"
$results | Format-Table Config, PU, Runtime_s, EventType, EventScore, TriggerSync -AutoSize

Write-Host "`n--- Sync Reduction and Benefit ---"
$results | Format-Table Config, PU, SyncsBefore, SyncsAfter, RedPct, BenefPct, Rec -AutoSize

Write-Host "`n--- Safety Validation ---"
$results | Format-Table Config, PU, MissedSyncs, ConsistErr, OwnErr, DetFail, Safe, P24Valid -AutoSize

Write-Host "`n--- Event History ---"
$results | Format-Table Config, PU, MajorEvt, CritEvt, SyncsTriggered, DetValid, IntOk -AutoSize

Write-Host "`n--- KB Integration ---"
$results | Format-Table Config, PU, KB_Count -AutoSize

# ── Hotspot full-detail pass ───────────────────────────────────────────────────
if ($Workload -eq "hotspot") {
    Write-Host "`n========== HOTSPOT FULL-DETAIL PASS (D_fullstack_p24, 8 PU) ==========" -ForegroundColor Cyan
    $hotArgs = "--phase8","--phase9","--phase10","--phase12","--phase13","--phase14","--phase16","--phase17","--phase18","--phase20","--phase21","--phase24","--workload","hotspot","--benchmark-repetitions","3"
    $outHot = & $mpiexe -n 8 $exe @hotArgs 2>&1 | Out-String
    foreach ($blk in @("EVENT_DETECTION","EVENT_CLASSIFICATION","EVENT_SYNC_TRIGGER","EVENT_SYNC_EFFECTIVENESS","EVENT_SYNC_SAFETY","EVENT_HISTORY","PHASE24_VALIDATION")) {
        $content = GetBlock $outHot $blk
        if ($content) {
            Write-Host "`n--- [$blk] ---"
            Write-Host $content
        }
    }
}

Write-Host "`nDone." -ForegroundColor Green
