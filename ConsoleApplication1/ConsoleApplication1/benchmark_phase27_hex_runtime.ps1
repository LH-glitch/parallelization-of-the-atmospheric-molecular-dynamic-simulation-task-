# benchmark_phase27_hex_runtime.ps1
# Phase 27: Real Adaptive Hex Topology -- benchmark script
# 4 configs x 4 PU counts.  DO NOT RUN automatically.
# Usage:
#   .\benchmark_phase27_hex_runtime.ps1
#   .\benchmark_phase27_hex_runtime.ps1 -Ranks 1,2,4,8
#   .\benchmark_phase27_hex_runtime.ps1 -Workload hotspot
#   .\benchmark_phase27_hex_runtime.ps1 -CheckP27Only

param(
    [int[]]  $Ranks    = @(2, 4, 8, 16),
    [string] $Workload = "uniform",
    [switch] $CheckP27Only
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

$configs = [ordered]@{
    "A_baseline"     = ""
    "B_p27_only"     = "--phase27"
    "C_fullstack_no27" = "--phase8 --phase9 --phase10 --phase12 --phase13 --phase14 --phase16 --phase17 --phase18 --phase20"
    "D_fullstack_p27"  = "--phase8 --phase9 --phase10 --phase12 --phase13 --phase14 --phase16 --phase17 --phase18 --phase20 --phase27"
}

$commonArgs = "--workload", $Workload, "--benchmark-repetitions", "3"

$results = @{}

if ($CheckP27Only) {
    Write-Host "=== Phase 27 smoke test (1 rank, debug workload) ===" -ForegroundColor Cyan
    $args27 = @("-n","1",$exe,"--workload","debug","--phase27","--benchmark-repetitions","1","--summary-only")
    $out27  = & $mpiexe @args27 2>&1 | Out-String
    $ctrl   = GetBlock $out27 "HEX_TOPOLOGY_CONTROLLER"
    $eff    = GetBlock $out27 "HEX_ADAPTATION_EFFECTIVENESS"
    $val    = GetBlock $out27 "HEX_TOPOLOGY_VALIDATION"
    $p27v   = GetBlock $out27 "PHASE27_VALIDATION"
    $rb     = GetBlock $out27 "HEX_ROLLBACK"
    $planner = GetBlock $out27 "PU_TRANSFER_PLANNER"
    $dxfer   = GetBlock $out27 "DIRECT_PU_TRANSFER"
    $topcomm = GetBlock $out27 "HEX_TOPOLOGY_COMMUNICATION"
    $overlap = GetBlock $out27 "COMM_COMPUTE_OVERLAP"
    $commval = GetBlock $out27 "HEX_COMM_VALIDATION"
    Write-Host "--- HEX_TOPOLOGY_CONTROLLER ---"  -ForegroundColor Yellow ; Write-Host $ctrl
    Write-Host "--- HEX_ADAPTATION_EFFECTIVENESS ---" -ForegroundColor Yellow ; Write-Host $eff
    Write-Host "--- HEX_TOPOLOGY_VALIDATION ---"  -ForegroundColor Yellow ; Write-Host $val
    Write-Host "--- HEX_ROLLBACK ---"              -ForegroundColor Yellow ; Write-Host $rb
    Write-Host "--- PHASE27_VALIDATION ---"        -ForegroundColor Yellow ; Write-Host $p27v
    Write-Host "--- PU_TRANSFER_PLANNER ---"       -ForegroundColor Yellow ; Write-Host $planner
    Write-Host "--- DIRECT_PU_TRANSFER ---"        -ForegroundColor Yellow ; Write-Host $dxfer
    Write-Host "--- HEX_TOPOLOGY_COMMUNICATION ---" -ForegroundColor Yellow ; Write-Host $topcomm
    Write-Host "--- COMM_COMPUTE_OVERLAP ---"      -ForegroundColor Yellow ; Write-Host $overlap
    Write-Host "--- HEX_COMM_VALIDATION ---"       -ForegroundColor Yellow ; Write-Host $commval
    $safe = GetField $p27v "phase27_safe"
    Write-Host ""
    $p27bCommSafe = GetField $commval "communication_safe"
    if ($safe -eq "yes" -and $p27bCommSafe -ne "no") {
        Write-Host "SMOKE TEST PASSED -- phase27_safe=yes  comm_safe=$p27bCommSafe" -ForegroundColor Green
    } else {
        Write-Host "SMOKE TEST FAILED -- phase27_safe=$safe  comm_safe=$p27bCommSafe" -ForegroundColor Red
    }
    exit 0
}

Write-Host "=== Phase 27 Benchmark: Real Adaptive Hex Topology ===" -ForegroundColor Cyan
Write-Host "Workload: $Workload  |  Ranks: $($Ranks -join ',')" -ForegroundColor Cyan
Write-Host ""

foreach ($cfgName in $configs.Keys) {
    $cfgArgs = $configs[$cfgName]
    Write-Host "--- Config: $cfgName ---" -ForegroundColor Yellow
    $rowData = @{}
    foreach ($r in $Ranks) {
        $runArgs = @("-n","$r",$exe) + ($cfgArgs -split ' ' | Where-Object {$_}) + $commonArgs
        Write-Host "  Ranks=$r  args: $($runArgs -join ' ')" -ForegroundColor DarkGray
        try {
            $out = & $mpiexe @runArgs 2>&1 | Out-String
            $rt  = ParseRuntime $out
            $p27valid = GetBlock $out "PHASE27_VALIDATION"
            $safe27   = GetField $p27valid "phase27_safe"
            $p27ctrl  = GetBlock $out "HEX_TOPOLOGY_CONTROLLER"
            $splits   = GetField $p27ctrl "splits"
            $merges   = GetField $p27ctrl "merges"
            $confid   = GetField $p27ctrl "confidence"
            $p27eff   = GetBlock $out "HEX_ADAPTATION_EFFECTIVENESS"
            $lbImprv  = GetField $p27eff "load_balance_improvement"
            $benefit  = GetField $p27eff "expected_runtime_benefit"
            $p27bPlanner = GetBlock $out "PU_TRANSFER_PLANNER"
            $p27bScore   = GetField $p27bPlanner "score"
            $p27bSelPU   = GetField $p27bPlanner "selected_pu"
            $p27bComm    = GetBlock $out "HEX_TOPOLOGY_COMMUNICATION"
            $p27bLocal   = GetField $p27bComm "local_reassignments"
            $p27bOvhd    = GetField $p27bComm "communication_overhead_s"
            $p27bBudget  = GetField $p27bComm "communication_budget_exceeded"
            $p27bDecision= GetField $p27bComm "decision_after_comm_check"
            $p27bOverlap = GetBlock $out "COMM_COMPUTE_OVERLAP"
            $p27bOvPct   = GetField $p27bOverlap "overlap_efficiency_percent"
            $p27bCV      = GetBlock $out "HEX_COMM_VALIDATION"
            $p27bCS      = GetField $p27bCV "communication_safe"
            $rowData[$r] = @{
                rt         = $rt
                safe27     = $safe27
                splits     = $splits
                merges     = $merges
                confidence = $confid
                lb_imprv   = $lbImprv
                benefit_s  = $benefit
                score      = $p27bScore
                local_moves= $p27bLocal
                comm_ohd   = $p27bOvhd
                budget_exc = $p27bBudget
                decision   = $p27bDecision
                overlap_pct= $p27bOvPct
                comm_safe  = $p27bCS
            }
            Write-Host ("    rt={0:F3}s  splits={1}  merges={2}  lb%={3}  budget_exc={4}  decision={5}  overlap%={6}  safe={7}" -f `
                $rt, $splits, $merges, $lbImprv, $p27bBudget, $p27bDecision, $p27bOvPct, $safe27)
        } catch {
            Write-Host "    ERROR: $_" -ForegroundColor Red
            $rowData[$r] = @{ rt = 0.0; safe27 = "error" }
        }
    }
    $results[$cfgName] = $rowData
    Write-Host ""
}

# Summary table
Write-Host "=== RUNTIME SUMMARY (seconds) ===" -ForegroundColor Cyan
$hdr = "Config".PadRight(24)
foreach ($r in $Ranks) { $hdr += " | Rank$r".PadLeft(10) }
Write-Host $hdr
Write-Host ("-" * ($hdr.Length))
foreach ($cfgName in $configs.Keys) {
    $row = $cfgName.PadRight(24)
    foreach ($r in $Ranks) {
        $rt = if ($results[$cfgName][$r]) { $results[$cfgName][$r].rt } else { 0.0 }
        $row += " | $("{0:F3}" -f $rt)".PadLeft(10)
    }
    Write-Host $row
}

# Speedup table (D vs C)
Write-Host ""
Write-Host "=== SPEEDUP: D_fullstack_p27 vs C_fullstack_no27 ===" -ForegroundColor Cyan
foreach ($r in $Ranks) {
    $rtC = if ($results["C_fullstack_no27"][$r]) { $results["C_fullstack_no27"][$r].rt } else { 0.0 }
    $rtD = if ($results["D_fullstack_p27"][$r])  { $results["D_fullstack_p27"][$r].rt  } else { 0.0 }
    if ($rtC -gt 0 -and $rtD -gt 0) {
        $spd = [math]::Round(($rtC - $rtD) / $rtC * 100, 2)
        $label = if ($spd -ge 0) { "improvement" } else { "regression" }
        Write-Host ("  Ranks={0}: {1}% {2}  (C={3:F3}s  D={4:F3}s)" -f $r, [math]::Abs($spd), $label, $rtC, $rtD)
    }
}

# Hotspot workload validation run
Write-Host ""
Write-Host "=== Hotspot workload (expected: splits > 0 or merges > 0) ===" -ForegroundColor Cyan
$hotArgs = "--phase8","--phase9","--phase10","--phase12","--phase13","--phase14","--phase16","--phase17","--phase18","--phase20","--phase27","--workload","hotspot","--benchmark-repetitions","3"
$hotRank = if ($Ranks -contains 4) { 4 } else { $Ranks[0] }
$hotOut = & $mpiexe -n $hotRank $exe @hotArgs 2>&1 | Out-String
$hotCtrl = GetBlock $hotOut "HEX_TOPOLOGY_CONTROLLER"
$hotEff  = GetBlock $hotOut "HEX_ADAPTATION_EFFECTIVENESS"
$hotVal  = GetBlock $hotOut "HEX_TOPOLOGY_VALIDATION"
$hotRB   = GetBlock $hotOut "HEX_ROLLBACK"
$hotP27V = GetBlock $hotOut "PHASE27_VALIDATION"
Write-Host "HEX_TOPOLOGY_CONTROLLER:"      ; Write-Host $hotCtrl
Write-Host "HEX_ADAPTATION_EFFECTIVENESS:" ; Write-Host $hotEff
Write-Host "HEX_TOPOLOGY_VALIDATION:"      ; Write-Host $hotVal
Write-Host "HEX_ROLLBACK:"                 ; Write-Host $hotRB
Write-Host "PHASE27_VALIDATION:"           ; Write-Host $hotP27V

$hotSafe = GetField $hotP27V "phase27_safe"
$hotSplits = GetField $hotCtrl "splits"
$hotMerges = GetField $hotCtrl "merges"
Write-Host ""
Write-Host ("Hotspot result: splits={0}  merges={1}  phase27_safe={2}" -f $hotSplits, $hotMerges, $hotSafe)
if ($hotSafe -eq "yes") {
    Write-Host "HOTSPOT TEST PASSED" -ForegroundColor Green
} else {
    Write-Host "HOTSPOT TEST FAILED (safe=$hotSafe)" -ForegroundColor Red
}
