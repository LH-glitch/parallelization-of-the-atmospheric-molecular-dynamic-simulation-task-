# benchmark_phase21_controller.ps1
# Phase 21: Self-Optimizing Strategy Engine
# Runs multiple configs with --phase21 to exercise the controller,
# accumulate decision history, and validate rollback tracking.
#
# Usage:
#   .\benchmark_phase21_controller.ps1
#   .\benchmark_phase21_controller.ps1 -Ranks 2,4
#   .\benchmark_phase21_controller.ps1 -CheckControllerOnly   # show engine output without new runs

param(
    [int[]]$Ranks               = @(2, 4, 8, 16),
    [string]$Workload           = "heavy",
    [switch]$CheckControllerOnly = $false
)

$exe      = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe"
$kbFile   = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\output_rank0\optimization_knowledge_base.csv"
$histFile = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\output_rank0\strategy_decision_history.csv"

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
        if ($ln -match ('^\\[' + $blockTag + '\\]')) { $inside = $true; continue }
        if ($inside -and $ln -match '^\\[') { break }
        if ($inside) { $result += $ln }
    }
    return $result
}

function Show-FileStatus {
    Write-Host "  KB:   $(if (Test-Path $kbFile)   { "$((Get-Content $kbFile).Count - 1) records" } else { 'not created' })"
    Write-Host "  HIST: $(if (Test-Path $histFile) { "$((Get-Content $histFile).Count - 1) decisions" } else { 'not created' })"
}

if ($CheckControllerOnly) {
    Write-Host ""
    Write-Host "=== PHASE 21 CONTROLLER - CHECK ONLY MODE ==="
    Show-FileStatus
    if (-not (Test-Path $kbFile)) {
        Write-Host "  No KB records. Run benchmark first."
        exit 0
    }
    $lines = & mpiexec -n 1 $exe --workload debug --phase20 --phase21 --summary-only 2>&1
    foreach ($bl in @('SELF_OPTIMIZING_ENGINE','STRATEGY_STATE','STRATEGY_DECISION','CONTROLLER_CONFIDENCE','CONTROLLER_SAFETY','PHASE21_VALIDATION')) {
        $block = GetBlock $lines $bl
        if ($block.Count -gt 0) {
            Write-Host ""
            Write-Host "[$bl]"
            $block | ForEach-Object { Write-Host "  $_" }
        }
    }
    exit 0
}

# Configs: same as Phase 19B/20 (phases 12-18 vary so the engine has contrast data).
$configs = @(
    [pscustomobject]@{ name = "A_baseline";              args = @() },
    [pscustomobject]@{ name = "B_p8_p9";                 args = @("--phase8","--phase9") },
    [pscustomobject]@{ name = "C_p8_p9_p12_p13";         args = @("--phase8","--phase9","--phase12","--phase13") },
    [pscustomobject]@{ name = "D_p8_p9_p12_p13_p17_p18"; args = @("--phase8","--phase9","--phase12","--phase13","--phase17","--phase18") },
    [pscustomobject]@{ name = "E_full_auto";             args = @("--phase8","--phase9","--phase10","--phase12","--phase13","--phase17","--phase18") }
)

Write-Host ""
Write-Host ("=" * 120)
Write-Host "PHASE 21 SELF-OPTIMIZING STRATEGY ENGINE BENCHMARK - $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host "Exe:      $exe"
Write-Host "Workload: $Workload"
Write-Host "Ranks:    $($Ranks -join ', ')"
Write-Host ("=" * 120)
Write-Host ""
Write-Host "State before benchmark:"
Show-FileStatus

$results = @()

foreach ($cfg in $configs) {
    foreach ($np in $Ranks) {

        $run_args = $cfg.args + @(
            "--workload", $Workload,
            "--auto-hex",
            "--summary-only",
            "--phase20",
            "--phase21"
        )

        Write-Host ""
        Write-Host "  Running cfg=$($cfg.name)  np=$np  args=$($cfg.args -join ' ') ..."
        $lines = & mpiexec -n $np $exe @run_args 2>&1

        # [KNOWLEDGE_BASE]
        $run_id    = GetLast $lines '^run_id=([0-9]+)'
        $rec_added = GetLast $lines '^record_added=(yes|no)'

        # [SELF_OPTIMIZING_ENGINE]
        $adv_rec   = GetLast $lines '^advisor_recommendation=([a-z0-9]+)'
        $adv_conf  = GetLast $lines '^advisor_confidence=([0-9.]+)'
        $ctrl_dec  = GetLast $lines '^controller_decision=([a-z_]+)'
        $dec_appl  = GetLast $lines '^decision_applied=(yes|no)'
        $exp_ben   = GetLast $lines '^expected_benefit=([-0-9.]+)'
        $ctrl_safe = GetLast $lines '^controller_safe=(yes|no)'

        # [CONTROLLER_CONFIDENCE]
        $ctrl_conf = GetLast $lines '^controller_confidence=([0-9.]+)'

        # [PHASE21_VALIDATION]
        $p21_val   = GetLast $lines '^validation=(yes|no)'
        $dec_log   = GetLast $lines '^decision_logged=(yes|no)'
        $hist_recs = GetLast $lines '^history_records_loaded=([0-9]+)'

        Write-Host ("    run_id={0}  rec={1}  adv={2}  adv_conf={3}  ctrl_dec={4}  applied={5}  safe={6}  p21_val={7}" -f `
            $run_id, $rec_added, $adv_rec, $adv_conf, $ctrl_dec, $dec_appl, $ctrl_safe, $p21_val)

        $results += [pscustomobject]@{
            cfg       = $cfg.name
            np        = $np
            run_id    = [int]$run_id
            rec_added = $rec_added
            adv_rec   = $adv_rec
            adv_conf  = [double]$adv_conf
            ctrl_dec  = $ctrl_dec
            ctrl_conf = [double]$ctrl_conf
            dec_appl  = $dec_appl
            exp_ben   = [double]$exp_ben
            ctrl_safe = $ctrl_safe
            dec_log   = $dec_log
            hist_recs = [int]$hist_recs
            p21_val   = $p21_val
        }
    }
}

# ─── TABLES ──────────────────────────────────────────────────────────────────────

Write-Host ""
Write-Host ("=" * 120)
Write-Host "TABLE 1: Controller Decision Summary"
Write-Host ("=" * 120)
$hdr = "{0,-35} {1,-4} {2,-6} {3,-10} {4,-8} {5,-12} {6,-8} {7,-8} {8,-8}" -f `
    "Config","NP","RunID","AdvPhase","AdvConf","CtrlDecision","Applied","Safe","P21Val"
Write-Host $hdr
Write-Host ("-" * 100)
foreach ($r in $results) {
    Write-Host ("{0,-35} {1,-4} {2,-6} {3,-10} {4,-8} {5,-12} {6,-8} {7,-8} {8,-8}" -f `
        $r.cfg, $r.np, $r.run_id, $r.adv_rec, $r.adv_conf, $r.ctrl_dec, $r.dec_appl, $r.ctrl_safe, $r.p21_val)
}

Write-Host ""
Write-Host ("=" * 120)
Write-Host "TABLE 2: Confidence Tracking"
Write-Host ("=" * 120)
$hdr2 = "{0,-35} {1,-4} {2,-10} {3,-14} {4,-12} {5,-12} {6,-10}" -f `
    "Config","NP","AdvConf","CtrlConf","ExpBenefit","HistRecords","DecLogged"
Write-Host $hdr2
Write-Host ("-" * 90)
foreach ($r in $results) {
    Write-Host ("{0,-35} {1,-4} {2,-10} {3,-14} {4,-12} {5,-12} {6,-10}" -f `
        $r.cfg, $r.np, $r.adv_conf, $r.ctrl_conf, $r.exp_ben, $r.hist_recs, $r.dec_log)
}

Write-Host ""
Write-Host ("=" * 120)
Write-Host "TABLE 3: Validation Summary"
Write-Host ("=" * 120)
$pass = ($results | Where-Object { $_.p21_val -eq "yes" }).Count
$fail = ($results | Where-Object { $_.p21_val -ne "yes" }).Count
$appl = ($results | Where-Object { $_.dec_appl -eq "yes" }).Count
$safe = ($results | Where-Object { $_.ctrl_safe -eq "yes" }).Count
Write-Host "  Total runs:           $($results.Count)"
Write-Host "  Phase21 valid:        $pass"
Write-Host "  Phase21 invalid:      $fail"
Write-Host "  Decisions applied:    $appl"
Write-Host "  Controller safe:      $safe"

# ─── Final full-detail pass ──────────────────────────────────────────────────────

Write-Host ""
Write-Host ("=" * 120)
Write-Host "FINAL FULL CONTROLLER REPORT (last config + --phase21)"
Write-Host ("=" * 120)
$last_cfg  = $configs[-1]
$last_np   = $Ranks[-1]
$final_args = $last_cfg.args + @("--workload", $Workload, "--auto-hex", "--summary-only", "--phase20", "--phase21")
$final_lines = & mpiexec -n $last_np $exe @final_args 2>&1

foreach ($bl in @('SELF_OPTIMIZING_ENGINE','STRATEGY_STATE','STRATEGY_DECISION','CONTROLLER_CONFIDENCE','CONTROLLER_SAFETY','PHASE21_VALIDATION')) {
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

if (Test-Path $histFile) {
    Write-Host ""
    Write-Host "Decision history (first 5 rows):"
    $hist = Get-Content $histFile
    $hist | Select-Object -First 6 | ForEach-Object { Write-Host "  $_" }
    if ($hist.Count -gt 6) { Write-Host "  ... ($($hist.Count - 6) more rows)" }
}

Write-Host ""
Write-Host ("=" * 120)
Write-Host "PHASE 21 BENCHMARK COMPLETE - $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host ("=" * 120)
