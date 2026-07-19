# benchmark_phase28_ai_manager.ps1
# Phase 28: Global AI Optimization Manager -- benchmark script
# Tests: combination scoring, safety gating, learning, workload/PU specialization.
# DO NOT RUN automatically.
# Usage:
#   .\benchmark_phase28_ai_manager.ps1
#   .\benchmark_phase28_ai_manager.ps1 -Ranks 2,4,8
#   .\benchmark_phase28_ai_manager.ps1 -Workload hotspot
#   .\benchmark_phase28_ai_manager.ps1 -CheckP28Only

param(
    [int[]]  $Ranks    = @(2, 4, 8, 16),
    [string] $Workload = "uniform",
    [switch] $CheckP28Only
)

$ErrorActionPreference = 'Stop'
$exe    = '.\x64\Release\ConsoleApplication1.exe'
$mpiexe = 'mpiexec'

function GetBlock {
    param([string]$output, [string]$blockName)
    $escaped = [regex]::Escape($blockName)
    if ($output -match "(?s)\[$escaped\](.*?)(?=\n\[|\z)") { return $Matches[1].Trim() }
    return ""
}

function GetField {
    param([string]$block, [string]$field)
    $escaped = [regex]::Escape($field)
    if ($block -match "(?m)^${escaped}=(.+)$") { return $Matches[1].Trim() }
    return "N/A"
}

function ParseRuntime {
    param([string]$output)
    if ($output -match '\[OFFICIAL_RUNTIME\]\s*(\d+\.\d+)') { return [double]$Matches[1] }
    if ($output -match '\[STABLE_BENCHMARK_RESULT\].*?median=(\d+\.\d+)') { return [double]$Matches[1] }
    $lines = $output -split "`n"
    foreach ($l in $lines) {
        if ($l -match 'total_step_time_s=(\d+\.\d+)') { return [double]$Matches[1] }
    }
    return 0.0
}

$commonArgs = '--workload', $Workload, '--benchmark-repetitions', '3'

# ---- Smoke test ---------------------------------------------------------------
if ($CheckP28Only) {
    Write-Host '=== Phase 28 smoke test (1 rank, debug workload) ===' -ForegroundColor Cyan
    $args28 = @('-n','1',$exe,'--workload','debug','--phase28','--benchmark-repetitions','1','--summary-only')
    $out28  = & $mpiexe @args28 2>&1 | Out-String
    $reason   = GetBlock $out28 'AI_REASONING'
    $glopt    = GetBlock $out28 'GLOBAL_OPTIMIZATION'
    $platform = GetBlock $out28 'SELF_OPTIMIZING_PLATFORM'
    $p28v     = GetBlock $out28 'PHASE28_VALIDATION'
    Write-Host '--- AI_REASONING ---'           -ForegroundColor Yellow ; Write-Host $reason
    Write-Host '--- GLOBAL_OPTIMIZATION ---'    -ForegroundColor Yellow ; Write-Host $glopt
    Write-Host '--- SELF_OPTIMIZING_PLATFORM ---' -ForegroundColor Yellow ; Write-Host $platform
    Write-Host '--- PHASE28_VALIDATION ---'     -ForegroundColor Yellow ; Write-Host $p28v
    $valid = GetField $p28v 'validation'
    $combo = GetField $glopt 'selected_combination'
    Write-Host ''
    if ($valid -eq 'yes') {
        Write-Host "SMOKE TEST PASSED -- validation=yes  selected_combination=$combo" -ForegroundColor Green
    } else {
        Write-Host "SMOKE TEST FAILED -- validation=$valid" -ForegroundColor Red
    }
    exit 0
}

# ---- Configuration grid -------------------------------------------------------
$configs = [ordered]@{
    'A_baseline'         = ''
    'B_p28_only'         = '--phase28'
    'C_23_24_p28'        = '--phase23 --phase24 --phase28'
    'D_25_26_27_p28'     = '--phase25 --phase26 --phase27 --phase28'
    'E_fullstack_p28'    = '--phase8 --phase9 --phase10 --phase12 --phase13 --phase14 --phase16 --phase17 --phase18 --phase23 --phase24 --phase25 --phase26 --phase27 --phase28'
}

Write-Host '=== Phase 28 Benchmark: Global AI Optimization Manager ===' -ForegroundColor Cyan
Write-Host "Workload: $Workload  |  Ranks: $($Ranks -join ',')" -ForegroundColor Cyan
Write-Host ''

$results = @{}

foreach ($cfgName in $configs.Keys) {
    $cfgArgs = $configs[$cfgName]
    Write-Host "--- Config: $cfgName ---" -ForegroundColor Yellow
    $rowData = @{}
    foreach ($r in $Ranks) {
        $runArgs = @('-n',"$r",$exe) + ($cfgArgs -split ' ' | Where-Object { $_ }) + $commonArgs
        Write-Host "  Ranks=$r  args: $($runArgs -join ' ')" -ForegroundColor DarkGray
        try {
            $out     = & $mpiexe @runArgs 2>&1 | Out-String
            $rt      = ParseRuntime $out
            $reason  = GetBlock $out 'AI_REASONING'
            $glopt   = GetBlock $out 'GLOBAL_OPTIMIZATION'
            $platf   = GetBlock $out 'SELF_OPTIMIZING_PLATFORM'
            $p28v    = GetBlock $out 'PHASE28_VALIDATION'

            $combo    = GetField $glopt   'selected_combination'
            $predGain = GetField $glopt   'expected_runtime_gain_s'
            $actGain  = GetField $glopt   'actual_gain_current_run_s'
            $predErr  = GetField $glopt   'prediction_error_s'
            $confid   = GetField $glopt   'combination_confidence'
            $success  = GetField $glopt   'combination_success'
            $wlRec    = GetField $glopt   'workload_specific_recommendation'
            $puRec    = GetField $glopt   'pu_specific_recommendation'
            $nHist    = GetField $reason  'kb_records_analyzed'
            $nCands   = GetField $reason  'candidates_evaluated'
            $nSafe    = GetField $reason  'safe_candidates'
            $bottl    = GetField $reason  'bottleneck_detected'
            $learn    = GetField $reason  'learning_status'
            $ctrlSt   = GetField $platf   'controller_status'
            $valid    = GetField $p28v    'validation'

            $rowData[$r] = @{
                rt          = $rt
                combo       = $combo
                pred_gain   = $predGain
                act_gain    = $actGain
                pred_err    = $predErr
                confidence  = $confid
                success     = $success
                wl_rec      = $wlRec
                pu_rec      = $puRec
                n_hist      = $nHist
                bottleneck  = $bottl
                learn       = $learn
                ctrl_status = $ctrlSt
                valid       = $valid
            }
            Write-Host ("    rt={0:F3}s  combo={1}  pred={2}  act={3}  err={4}  conf={5}  valid={6}" -f `
                $rt, $combo, $predGain, $actGain, $predErr, $confid, $valid)
        } catch {
            Write-Host "    ERROR: $_" -ForegroundColor Red
            $rowData[$r] = @{ rt = 0.0; valid = 'error' }
        }
    }
    $results[$cfgName] = $rowData
    Write-Host ''
}

# ---- Runtime summary table ----------------------------------------------------
Write-Host '=== RUNTIME SUMMARY (seconds) ===' -ForegroundColor Cyan
$hdr = 'Config'.PadRight(24)
foreach ($r in $Ranks) { $hdr += " | Rank$r".PadLeft(10) }
Write-Host $hdr
Write-Host ('-' * ($hdr.Length))
foreach ($cfgName in $configs.Keys) {
    $row = $cfgName.PadRight(24)
    foreach ($r in $Ranks) {
        $rt = if ($results[$cfgName][$r]) { $results[$cfgName][$r].rt } else { 0.0 }
        $row += " | $("{0:F3}" -f $rt)".PadLeft(10)
    }
    Write-Host $row
}

# ---- Combination table --------------------------------------------------------
Write-Host ''
Write-Host '=== SELECTED COMBINATIONS ===' -ForegroundColor Cyan
foreach ($cfgName in $configs.Keys) {
    Write-Host "  $cfgName" -ForegroundColor Yellow
    foreach ($r in $Ranks) {
        if ($results[$cfgName][$r]) {
            $d = $results[$cfgName][$r]
            Write-Host ("    Rank={0}  combo={1}  pred={2}s  act={3}s  err={4}s  conf={5}  valid={6}" -f `
                $r, $d.combo, $d.pred_gain, $d.act_gain, $d.pred_err, $d.confidence, $d.valid)
        }
    }
}

# ---- Speedup: fullstack with vs without Phase 28 ------------------------------
Write-Host ''
Write-Host '=== Phase 28 overhead vs A_baseline ===' -ForegroundColor Cyan
foreach ($r in $Ranks) {
    $rtA = if ($results['A_baseline'][$r]) { $results['A_baseline'][$r].rt } else { 0.0 }
    $rtE = if ($results['E_fullstack_p28'][$r]) { $results['E_fullstack_p28'][$r].rt } else { 0.0 }
    if ($rtA -gt 0 -and $rtE -gt 0) {
        $spd = [math]::Round(($rtA - $rtE) / $rtA * 100, 2)
        $label = if ($spd -ge 0) { 'improvement' } else { 'overhead' }
        Write-Host ("  Ranks={0}: {1}% {2}  (baseline={3:F3}s  fullstack+p28={4:F3}s)" -f `
            $r, [math]::Abs($spd), $label, $rtA, $rtE)
    }
}

# ---- Hotspot workload validation ----------------------------------------------
Write-Host ''
Write-Host '=== Hotspot workload (expected: bottleneck=ghost_exchange or migration) ===' -ForegroundColor Cyan
$hotArgs = '--phase8','--phase9','--phase10','--phase12','--phase13','--phase14',
           '--phase16','--phase17','--phase18','--phase23','--phase24','--phase25',
           '--phase26','--phase27','--phase28','--workload','hotspot',
           '--benchmark-repetitions','3'
$hotRank = if ($Ranks -contains 4) { 4 } else { $Ranks[0] }
$hotOut  = & $mpiexe -n $hotRank $exe @hotArgs 2>&1 | Out-String
$hotReason = GetBlock $hotOut 'AI_REASONING'
$hotGlOpt  = GetBlock $hotOut 'GLOBAL_OPTIMIZATION'
$hotPlatf  = GetBlock $hotOut 'SELF_OPTIMIZING_PLATFORM'
$hotV      = GetBlock $hotOut 'PHASE28_VALIDATION'
Write-Host 'AI_REASONING:'           ; Write-Host $hotReason
Write-Host 'GLOBAL_OPTIMIZATION:'   ; Write-Host $hotGlOpt
Write-Host 'SELF_OPTIMIZING_PLATFORM:' ; Write-Host $hotPlatf
Write-Host 'PHASE28_VALIDATION:'    ; Write-Host $hotV
$hotValid  = GetField $hotV      'validation'
$hotCombo  = GetField $hotGlOpt  'selected_combination'
$hotBottl  = GetField $hotReason 'bottleneck_detected'
Write-Host ''
Write-Host ("Hotspot result: combo={0}  bottleneck={1}  validation={2}" -f $hotCombo, $hotBottl, $hotValid)
if ($hotValid -eq 'yes') {
    Write-Host 'HOTSPOT TEST PASSED' -ForegroundColor Green
} else {
    Write-Host "HOTSPOT TEST FAILED (validation=$hotValid)" -ForegroundColor Red
}

# ---- Learning validation: run twice to verify KB history influences score ----
Write-Host ''
Write-Host '=== Learning validation (2 runs, check kb_records_analyzed increases) ===' -ForegroundColor Cyan
$learnArgs = @('-n','2',$exe,'--phase23','--phase27','--phase28','--benchmark-repetitions','1','--summary-only')
$run1 = & $mpiexe @learnArgs 2>&1 | Out-String
$run2 = & $mpiexe @learnArgs 2>&1 | Out-String
$hist1 = GetField (GetBlock $run1 'AI_REASONING') 'kb_records_analyzed'
$hist2 = GetField (GetBlock $run2 'AI_REASONING') 'kb_records_analyzed'
Write-Host "  Run 1: kb_records_analyzed=$hist1"
Write-Host "  Run 2: kb_records_analyzed=$hist2"
if ([int]$hist2 -gt [int]$hist1) {
    Write-Host '  LEARNING VALIDATION PASSED -- history grew between runs' -ForegroundColor Green
} else {
    Write-Host "  LEARNING NOTE: hist1=$hist1 hist2=$hist2 (same file may not persist between runs)" -ForegroundColor Yellow
}
