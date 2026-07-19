# benchmark_phase20_ai_advisor.ps1
# Phase 20: AI Performance Advisor
# Runs multiple phase configs with --phase20 to populate the Knowledge Base,
# then displays all advisor output blocks from the final run.
#
# Usage:
#   .\benchmark_phase20_ai_advisor.ps1                     # full run (2/4/8/16 PU x 5 configs)
#   .\benchmark_phase20_ai_advisor.ps1 -Ranks 2,4          # specific ranks
#   .\benchmark_phase20_ai_advisor.ps1 -CheckAdvisorOnly   # show advisor output without running sims

param(
    [int[]]$Ranks           = @(2, 4, 8, 16),
    [string]$Workload       = "heavy",
    [switch]$CheckAdvisorOnly = $false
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

function Show-KBStatus {
    if (Test-Path $kbFile) {
        $rows = Get-Content $kbFile
        Write-Host "  KB rows (including header): $($rows.Count)  ($($rows.Count - 1) records)"
    } else {
        Write-Host "  KB file not yet created."
    }
}

if ($CheckAdvisorOnly) {
    Write-Host ""
    Write-Host "=== PHASE 20 AI ADVISOR - CHECK ONLY MODE ==="
    Show-KBStatus
    if (-not (Test-Path $kbFile)) {
        Write-Host "  No KB records to analyze. Run benchmark first."
        exit 0
    }
    # Run with --phase20 and 1 PU (minimum), debug workload, to trigger advisor output only.
    $lines = & mpiexec -n 1 $exe --workload debug --phase20 --summary-only 2>&1
    Write-Host ""
    foreach ($bl in @('AI_PERFORMANCE_ADVISOR','AI_OPTIMIZATION_RANKING','AI_WORKLOAD_ADVICE','AI_PU_ADVICE','STRATEGY_HEALTH','AI_CONTROLLER_INTERFACE','AI_ADVISOR_VALIDATION')) {
        $block = GetBlock $lines $bl
        if ($block.Count -gt 0) {
            Write-Host "[$bl]"
            $block | ForEach-Object { Write-Host "  $_" }
            Write-Host ""
        }
    }
    exit 0
}

# Phase-combination configs.
# Each config accumulates records in the KB; later runs see more history.
$configs = @(
    [pscustomobject]@{ name = "A_baseline";              args = @() },
    [pscustomobject]@{ name = "B_p8_p9";                 args = @("--phase8","--phase9") },
    [pscustomobject]@{ name = "C_p8_p9_p12_p13";         args = @("--phase8","--phase9","--phase12","--phase13") },
    [pscustomobject]@{ name = "D_p8_p9_p12_p13_p17_p18"; args = @("--phase8","--phase9","--phase12","--phase13","--phase17","--phase18") },
    [pscustomobject]@{ name = "E_full_auto";             args = @("--phase8","--phase9","--phase10","--phase12","--phase13","--phase17","--phase18") }
)

Write-Host ""
Write-Host ("=" * 120)
Write-Host "PHASE 20 AI PERFORMANCE ADVISOR BENCHMARK - $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host "Exe:      $exe"
Write-Host "Workload: $Workload"
Write-Host "Ranks:    $($Ranks -join ', ')"
Write-Host "Configs:  A=baseline  B=p8+p9  C=+p12+p13  D=+p17+p18  E=+p10(auto)"
Write-Host ("=" * 120)
Write-Host ""
Write-Host "KB before benchmark:"
Show-KBStatus

$results = @()

foreach ($cfg in $configs) {
    foreach ($np in $Ranks) {

        $run_args = $cfg.args + @(
            "--workload", $Workload,
            "--auto-hex",
            "--summary-only",
            "--phase20"
        )

        Write-Host ""
        Write-Host "  Running cfg=$($cfg.name)  np=$np  args=$($cfg.args -join ' ') ..."
        $lines = & mpiexec -n $np $exe @run_args 2>&1

        # Extract [KNOWLEDGE_BASE] fields
        $rec_added = GetLast $lines '^record_added=(yes|no)'
        $run_id    = GetLast $lines '^run_id=([0-9]+)'
        $kb_before = GetLast $lines '^records_before=([0-9]+)'
        $kb_after  = GetLast $lines '^records_after=([0-9]+)'
        $kb_val    = GetLast $lines '^kb_validation=(yes|no)'

        # Extract [AI_PERFORMANCE_ADVISOR] fields
        $ai_action  = GetLast $lines '^recommended_action=([a-z_]+)'
        $ai_phase   = GetLast $lines '^recommended_phase=([a-z0-9]+)'
        $ai_conf    = GetLast $lines '^confidence=([0-9.]+)'
        $ai_reason  = GetLast $lines '^reason=(.+)'
        $ai_records = GetLast $lines '^supporting_records=([0-9]+)'
        $ai_pct     = GetLast $lines '^expected_benefit_percent=([-0-9.]+)'

        # Extract [AI_ADVISOR_VALIDATION]
        $adv_val    = GetLast $lines '^validation=(yes|no)'

        $bn_pct_r = [math]::Round([double]$ai_conf, 4)
        Write-Host "    record=$rec_added  run_id=$run_id  kb=$kb_before->$kb_after  kb_val=$kb_val"
        Write-Host "    advisor: action=$ai_action  phase=$ai_phase  conf=$bn_pct_r  records=$ai_records  pct=$ai_pct  reason=$ai_reason  adv_val=$adv_val"

        $results += [pscustomobject]@{
            cfg        = $cfg.name
            np         = $np
            rec_added  = $rec_added
            run_id     = [int]$run_id
            kb_val     = $kb_val
            ai_action  = $ai_action
            ai_phase   = $ai_phase
            ai_conf    = [double]$ai_conf
            ai_records = [int]$ai_records
            ai_pct     = [double]$ai_pct
            ai_reason  = $ai_reason
            adv_val    = $adv_val
        }
    }
}

# ─── TABLES ──────────────────────────────────────────────────────────────────────

Write-Host ""
Write-Host ("=" * 120)
Write-Host "TABLE 1: KB Record Insertion Results"
Write-Host ("=" * 120)
$hdr = "{0,-35} {1,-4} {2,-6} {3,-6} {4,-6}" -f "Config","NP","RunID","RecAdd","KB_Val"
Write-Host $hdr
Write-Host ("-" * 60)
foreach ($r in $results) {
    Write-Host ("{0,-35} {1,-4} {2,-6} {3,-6} {4,-6}" -f $r.cfg, $r.np, $r.run_id, $r.rec_added, $r.kb_val)
}

Write-Host ""
Write-Host ("=" * 120)
Write-Host "TABLE 2: AI Advisor Primary Recommendation per Run"
Write-Host ("=" * 120)
$hdr2 = "{0,-35} {1,-4} {2,-12} {3,-10} {4,-6} {5,-6} {6}" -f "Config","NP","Action","Phase","Conf","Pct","Reason"
Write-Host $hdr2
Write-Host ("-" * 100)
foreach ($r in $results) {
    Write-Host ("{0,-35} {1,-4} {2,-12} {3,-10} {4,-6} {5,-6} {6}" -f `
        $r.cfg, $r.np, $r.ai_action, $r.ai_phase, $r.ai_conf, $r.ai_pct, $r.ai_reason)
}

Write-Host ""
Write-Host ("=" * 120)
Write-Host "TABLE 3: Advisor Validation"
Write-Host ("=" * 120)
$pass = ($results | Where-Object { $_.adv_val -eq "yes" }).Count
$fail = ($results | Where-Object { $_.adv_val -ne "yes" }).Count
Write-Host "  Total runs:       $($results.Count)"
Write-Host "  Advisor valid:    $pass"
Write-Host "  Advisor invalid:  $fail"
Write-Host "  KB records added: $(($results | Where-Object { $_.rec_added -eq 'yes' }).Count)"

# ─── Run final pass with --phase20 only to show full advisor detail ──────────────

Write-Host ""
Write-Host ("=" * 120)
Write-Host "FINAL FULL ADVISOR REPORT (last run config repeated with --phase20)"
Write-Host ("=" * 120)
$last_cfg = $configs[-1]
$last_np  = $Ranks[-1]
$final_args = $last_cfg.args + @("--workload", $Workload, "--auto-hex", "--summary-only", "--phase20")
$final_lines = & mpiexec -n $last_np $exe @final_args 2>&1

foreach ($bl in @('AI_PERFORMANCE_ADVISOR','AI_OPTIMIZATION_RANKING','AI_WORKLOAD_ADVICE','AI_PU_ADVICE','STRATEGY_HEALTH','AI_CONTROLLER_INTERFACE','AI_ADVISOR_VALIDATION')) {
    $block = GetBlock $final_lines $bl
    if ($block.Count -gt 0) {
        Write-Host ""
        Write-Host "[$bl]"
        $block | ForEach-Object { Write-Host "  $_" }
    }
}

Write-Host ""
Write-Host "KB after benchmark:"
Show-KBStatus

Write-Host ""
Write-Host ("=" * 120)
Write-Host "PHASE 20 BENCHMARK COMPLETE - $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host ("=" * 120)
