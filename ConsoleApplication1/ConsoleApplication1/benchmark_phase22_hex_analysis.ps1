# benchmark_phase22_hex_analysis.ps1
# Phase 22: Adaptive Hex Refinement / Coarsening Analysis
# Exercises the hex topology analyzer across 4 configs x N PU counts.
# Phase 22 is ANALYSIS ONLY - topology_unchanged=yes always.
# No topology mutation occurs regardless of the decision output.
#
# Usage:
#   .\benchmark_phase22_hex_analysis.ps1
#   .\benchmark_phase22_hex_analysis.ps1 -Ranks 1,2,4
#   .\benchmark_phase22_hex_analysis.ps1 -CheckHexOnly   # one debug run, show blocks
#   .\benchmark_phase22_hex_analysis.ps1 -Workload hotspot

param(
    [int[]]$Ranks        = @(1, 2, 4, 8),
    [string]$Workload    = "heavy",
    [switch]$CheckHexOnly = $false
)

$exe    = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe"
$kbFile = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\output_rank0\optimization_knowledge_base.csv"

if (-not (Test-Path $exe)) { Write-Error "Exe not found: $exe"; exit 1 }

function GetLast($lines, $pat) {
    for ($i = $lines.Count - 1; $i -ge 0; $i--) {
        if ($lines[$i] -match $pat) { return $Matches[1] }
    }
    return "?"
}

function GetBlock($lines, $blockTag) {
    $result = @()
    $inside = $false
    foreach ($ln in $lines) {
        if ($ln -match ('^\[' + $blockTag + '\]')) { $inside = $true; continue }
        if ($inside -and $ln -match '^\[') { break }
        if ($inside) { $result += $ln }
    }
    return $result
}

function Show-FileStatus {
    Write-Host "  KB: $(if (Test-Path $kbFile) { "$((Get-Content $kbFile).Count - 1) records" } else { 'not created' })"
}

# ─── Check-only mode ───────────────────────────────────────────────────────────

if ($CheckHexOnly) {
    Write-Host ""
    Write-Host "=== PHASE 22 HEX ANALYSIS - CHECK ONLY MODE ==="
    Show-FileStatus
    $lines = & mpiexec -n 1 $exe --workload debug --phase22 --summary-only 2>&1
    foreach ($bl in @('HEX_REFINEMENT_CANDIDATES','HEX_SPLIT_PLAN','HEX_COARSENING_CANDIDATES','HEX_MERGE_PLAN','HEX_TOPOLOGY_DECISION','PHASE22_VALIDATION')) {
        $block = GetBlock $lines $bl
        if ($block.Count -gt 0) {
            Write-Host ""
            Write-Host "[$bl]"
            $block | ForEach-Object { Write-Host "  $_" }
        } else {
            Write-Host ""
            Write-Host "[$bl] - block not found in output (may be load_ratio below threshold)"
        }
    }
    exit 0
}

# ─── Configs ───────────────────────────────────────────────────────────────────
# 4 configurations:
#   A: baseline (no phases) -- load_ratio likely 1.0, expect hold decision
#   B: with phase8+9       -- moderate tuning, intermediate load_ratio
#   C: full stack          -- all optimization phases, minimal residual imbalance
#   D: hotspot workload    -- high load_ratio to trigger refine decision

$configs = @(
    [pscustomobject]@{
        name = "A_baseline"
        args = @()
    },
    [pscustomobject]@{
        name = "B_p8_p9_p12"
        args = @("--phase8","--phase9","--phase12")
    },
    [pscustomobject]@{
        name = "C_full_stack"
        args = @("--phase8","--phase9","--phase12","--phase13","--phase17","--phase18")
    },
    [pscustomobject]@{
        name = "D_hotspot_p12_p14"
        workload_override = "hotspot"
        args = @("--phase12","--phase14")
    }
)

Write-Host ""
Write-Host ("=" * 120)
Write-Host "PHASE 22 ADAPTIVE HEX ANALYSIS BENCHMARK - $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host "Exe:          $exe"
Write-Host "Default workload: $Workload"
Write-Host "Ranks:        $($Ranks -join ', ')"
Write-Host "NOTE: topology_unchanged=yes is a hard invariant. No domains are mutated."
Write-Host ("=" * 120)
Write-Host ""
Write-Host "State before benchmark:"
Show-FileStatus

$results = @()

foreach ($cfg in $configs) {
    $wl = if ($cfg.workload_override) { $cfg.workload_override } else { $Workload }
    foreach ($np in $Ranks) {

        $run_args = $cfg.args + @(
            "--workload", $wl,
            "--auto-hex",
            "--summary-only",
            "--phase22"
        )

        Write-Host ""
        Write-Host "  Running cfg=$($cfg.name)  np=$np  workload=$wl ..."
        $lines = & mpiexec -n $np $exe @run_args 2>&1

        # KB fields
        $run_id       = GetLast $lines '^run_id=([0-9]+)'
        $rec_added    = GetLast $lines '^record_added=(yes|no)'
        $load_ratio   = GetLast $lines '^load_ratio=([0-9.]+)'

        # [HEX_TOPOLOGY_DECISION]
        $hex_decision = GetLast $lines '^decision=([a-z]+)'
        $hex_conf     = GetLast $lines '^confidence=([0-9.]+)'
        $hex_reason   = GetLast $lines '^reason=([a-z_]+)'
        $hex_benefit  = GetLast $lines '^expected_net_benefit_percent=([-0-9.]+)'
        $hex_rec      = GetLast $lines '^phase22_recommendation=([a-z_]+)'

        # [PHASE22_VALIDATION]
        $topo_ok      = GetLast $lines '^topology_unchanged=(yes|no)'
        $p22_valid    = GetLast $lines '^phase22_validation=(yes|no)'

        # [HEX_REFINEMENT_CANDIDATES]
        $cand_count   = GetLast $lines '^candidate_count=([0-9]+)'
        $refine_trig  = GetLast $lines '^refinement_triggered=(yes|no)'

        # [HEX_COARSENING_CANDIDATES]
        $coarsen_trig = GetLast $lines '^coarsening_triggered=(yes|no)'
        $cluster_cnt  = GetLast $lines '^cluster_count=([0-9]+)'

        Write-Host ("    run_id={0}  load_ratio={1}  decision={2}  conf={3}  candidates={4}  refine={5}  coarsen={6}  topo_ok={7}  valid={8}" -f `
            $run_id, $load_ratio, $hex_decision, $hex_conf, $cand_count, $refine_trig, $coarsen_trig, $topo_ok, $p22_valid)

        $results += [pscustomobject]@{
            cfg         = $cfg.name
            np          = $np
            workload    = $wl
            run_id      = [int]($run_id -replace '[^0-9]','0')
            rec_added   = $rec_added
            load_ratio  = [double]($load_ratio -replace '[^0-9.]','0')
            decision    = $hex_decision
            confidence  = [double]($hex_conf -replace '[^0-9.]','0')
            reason      = $hex_reason
            benefit     = [double]($hex_benefit -replace '[^0-9.-]','0')
            rec         = $hex_rec
            cand_count  = [int]($cand_count -replace '[^0-9]','0')
            refine_trig = $refine_trig
            cluster_cnt = [int]($cluster_cnt -replace '[^0-9]','0')
            coarsen_trig = $coarsen_trig
            topo_ok     = $topo_ok
            p22_valid   = $p22_valid
        }
    }
}

# ─── TABLE 1: Decision summary ────────────────────────────────────────────────

Write-Host ""
Write-Host ("=" * 130)
Write-Host "TABLE 1: Hex Topology Decision Summary"
Write-Host ("=" * 130)
$hdr = "{0,-28} {1,-4} {2,-9} {3,-10} {4,-8} {5,-8} {6,-5} {7,-7} {8,-14} {9,-8} {10,-8}" -f `
    "Config","NP","Workload","LoadRatio","Decision","Conf","Cands","Refine","Recommendation","TopoOk","P22Valid"
Write-Host $hdr
Write-Host ("-" * 115)
foreach ($r in $results) {
    Write-Host ("{0,-28} {1,-4} {2,-9} {3,-10} {4,-8} {5,-8} {6,-5} {7,-7} {8,-14} {9,-8} {10,-8}" -f `
        $r.cfg, $r.np, $r.workload, $r.load_ratio, $r.decision, $r.confidence,
        $r.cand_count, $r.refine_trig, $r.rec, $r.topo_ok, $r.p22_valid)
}

# ─── TABLE 2: Validation summary ──────────────────────────────────────────────

Write-Host ""
Write-Host ("=" * 130)
Write-Host "TABLE 2: Validation and Safety Summary"
Write-Host ("=" * 130)
$total       = $results.Count
$topo_pass   = ($results | Where-Object { $_.topo_ok   -eq "yes" }).Count
$valid_pass  = ($results | Where-Object { $_.p22_valid -eq "yes" }).Count
$refine_runs = ($results | Where-Object { $_.decision  -eq "refine"  }).Count
$coarsen_runs= ($results | Where-Object { $_.decision  -eq "coarsen" }).Count
$hold_runs   = ($results | Where-Object { $_.decision  -eq "hold"    }).Count

Write-Host "  Total runs:               $total"
Write-Host "  topology_unchanged=yes:   $topo_pass  (must equal total)"
Write-Host "  phase22_validation=yes:   $valid_pass"
Write-Host "  Decision=refine runs:     $refine_runs"
Write-Host "  Decision=coarsen runs:    $coarsen_runs"
Write-Host "  Decision=hold runs:       $hold_runs"

if ($topo_pass -ne $total) {
    Write-Host ""
    Write-Host "  ALERT: topology_unchanged != yes on $($total - $topo_pass) run(s). INVESTIGATE IMMEDIATELY."
}

# ─── TABLE 3: KB integration check ───────────────────────────────────────────

Write-Host ""
Write-Host ("=" * 130)
Write-Host "TABLE 3: Knowledge Base Phase 22 Field Integration"
Write-Host ("=" * 130)
$hdr3 = "{0,-28} {1,-4} {2,-8} {3,-12} {4,-5} {5,-8} {6,-16}" -f `
    "Config","NP","RecAdded","P22Decision","Cands","Benefit","P22Rec"
Write-Host $hdr3
Write-Host ("-" * 85)
foreach ($r in $results) {
    Write-Host ("{0,-28} {1,-4} {2,-8} {3,-12} {4,-5} {5,-8} {6,-16}" -f `
        $r.cfg, $r.np, $r.rec_added, $r.decision, $r.cand_count, $r.benefit, $r.rec)
}

# ─── Final full-detail pass ───────────────────────────────────────────────────

Write-Host ""
Write-Host ("=" * 130)
Write-Host "FINAL FULL HEX ANALYSIS REPORT (hotspot workload, last PU count)"
Write-Host ("=" * 130)

$hotspot_cfg  = $configs[-1]  # D_hotspot_p12_p14
$final_np     = $Ranks[-1]
$final_wl     = if ($hotspot_cfg.workload_override) { $hotspot_cfg.workload_override } else { $Workload }
$final_args   = $hotspot_cfg.args + @("--workload", $final_wl, "--auto-hex", "--summary-only", "--phase22")
$final_lines  = & mpiexec -n $final_np $exe @final_args 2>&1

foreach ($bl in @('HEX_REFINEMENT_CANDIDATES','HEX_SPLIT_PLAN','HEX_COARSENING_CANDIDATES','HEX_MERGE_PLAN','HEX_TOPOLOGY_DECISION','PHASE22_VALIDATION')) {
    $block = GetBlock $final_lines $bl
    if ($block.Count -gt 0) {
        Write-Host ""
        Write-Host "[$bl]"
        $block | ForEach-Object { Write-Host "  $_" }
    }
}

Write-Host ""
Write-Host "State after benchmark:"
Show-FileStatus

Write-Host ""
Write-Host ("=" * 130)
Write-Host "PHASE 22 BENCHMARK COMPLETE - $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host "topology_unchanged=yes on all runs: $($topo_pass -eq $total)"
Write-Host ("=" * 130)
