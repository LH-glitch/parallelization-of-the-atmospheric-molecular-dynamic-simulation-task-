# benchmark_phase19b_kb.ps1
# Phase 19B: Optimization Knowledge Base
# Runs multiple phase-combination configs and verifies KB appends correctly.
# Parses [KNOWLEDGE_BASE], [BOTTLENECK_CLASSIFICATION], [AI_INTERFACE], [KNOWLEDGE_BASE_VALIDATION] blocks.
# DO NOT RUN AUTOMATICALLY — for manual benchmarking only.
#
# Usage:
#   .\benchmark_phase19b_kb.ps1
#   .\benchmark_phase19b_kb.ps1 -Ranks 2,4 -Workload heavy
#   .\benchmark_phase19b_kb.ps1 -CheckKBOnly   # print existing KB without running simulations

param(
    [int[]]$Ranks      = @(2, 4, 8),
    [string]$Workload  = "heavy",
    [switch]$CheckKBOnly = $false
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

# Print the current KB contents
function Show-KB {
    if (Test-Path $kbFile) {
        $rows = Get-Content $kbFile
        Write-Host ""
        Write-Host "=== CURRENT KNOWLEDGE BASE ($kbFile) ==="
        Write-Host "  Rows (including header): $($rows.Count)"
        $rows | Select-Object -First 3 | ForEach-Object { Write-Host "  $_" }
        if ($rows.Count -gt 3) { Write-Host "  ... ($(($rows.Count - 3)) more rows)" }
    } else {
        Write-Host "  KB file not yet created: $kbFile"
    }
}

if ($CheckKBOnly) {
    Show-KB
    exit 0
}

# Phase-combination configs:
# A = baseline (no phases)           — establishes per-rank performance floor
# B = p8+p9                          — adaptive ghost zones + strategy controller
# C = p8+p9+p12+p13                  — adds redistribution + event sync
# D = p8+p9+p12+p13+p17+p18         — all comm optimizations
# E = p8+p9+p12+p13+p17+p18 +p10   — Phase 10 automation on top
$configs = @(
    [pscustomobject]@{ name = "A_baseline";            args = @() },
    [pscustomobject]@{ name = "B_p8_p9";               args = @("--phase8","--phase9") },
    [pscustomobject]@{ name = "C_p8_p9_p12_p13";       args = @("--phase8","--phase9","--phase12","--phase13") },
    [pscustomobject]@{ name = "D_p8_p9_p12_p13_p17_p18"; args = @("--phase8","--phase9","--phase12","--phase13","--phase17","--phase18") },
    [pscustomobject]@{ name = "E_full_auto";           args = @("--phase8","--phase9","--phase10","--phase12","--phase13","--phase17","--phase18") }
)

Write-Host ""
Write-Host ("=" * 120)
Write-Host "PHASE 19B KNOWLEDGE BASE BENCHMARK - $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host "Exe:      $exe"
Write-Host "Workload: $Workload"
Write-Host "Ranks:    $($Ranks -join ', ')"
Write-Host "Configs:  A=baseline  B=p8+p9  C=+p12+p13  D=+p17+p18  E=+p10(auto)"
Write-Host ("=" * 120)

Show-KB

$results = @()

foreach ($cfg in $configs) {
    foreach ($np in $Ranks) {
        $base_args = @(
            "--workload", $Workload,
            "--auto-hex",
            "--determinism-check",
            "--summary-only"
        ) + $cfg.args

        Write-Host ""
        Write-Host "  Running cfg=$($cfg.name)  np=$np  args=$($cfg.args -join ' ') ..."

        $out   = & mpiexec -n $np $exe @base_args 2>&1
        $lines = $out -split "`n"

        # [KNOWLEDGE_BASE] fields
        $kb_before   = GetLast $lines '^records_before=([0-9]+)'
        $kb_after    = GetLast $lines '^records_after=([0-9]+)'
        $run_id      = GetLast $lines '^run_id=([0-9]+)'
        $rec_added   = GetLast $lines '^record_added=(yes|no)'
        $workload_t  = GetLast $lines '^workload_type=([A-Z_a-z0-9]+)'
        $runtime_s   = [double](GetLast $lines '^runtime_seconds=([0-9.]+)')
        $ghost_t     = [double](GetLast $lines '^ghost_exchange_time=([0-9.]+)')
        $mig_t       = [double](GetLast $lines '^migration_time=([0-9.]+)')
        $sync_t      = [double](GetLast $lines '^sync_time=([0-9.]+)')
        $force_t     = [double](GetLast $lines '^force_time=([0-9.]+)')
        $load_r      = [double](GetLast $lines '^load_ratio=([0-9.]+)')
        $net12       = [double](GetLast $lines '^net_phase12=([-0-9.]+)')
        $net13       = [double](GetLast $lines '^net_phase13=([-0-9.]+)')
        $net17       = [double](GetLast $lines '^net_phase17=([-0-9.]+)')
        $net18       = [double](GetLast $lines '^net_phase18=([-0-9.]+)')

        # [BOTTLENECK_CLASSIFICATION]
        $primary_bn  = GetLast $lines '^primary_bottleneck=([a-z_]+)'
        $primary_pct = [double](GetLast $lines '^bottleneck_fraction_percent=([0-9.]+)')
        $secondary   = GetLast $lines '^secondary_bottleneck=([a-z_]+)'

        # [AI_INTERFACE]
        $top_phase   = GetLast $lines '^top_benefit_phase=([a-z0-9]+)'
        $top_benefit = [double](GetLast $lines '^top_benefit_s=([-0-9.]+)')
        $rec12       = GetLast $lines '^phase12_recommendation=([a-z_]+)'
        $rec13       = GetLast $lines '^phase13_recommendation=([a-z_]+)'
        $rec17       = GetLast $lines '^phase17_recommendation=([a-z_]+)'
        $rec18       = GetLast $lines '^phase18_recommendation=([a-z_]+)'

        # [KNOWLEDGE_BASE_VALIDATION]
        $append_safe = GetLast $lines '^csv_append_safe=(yes|no)'
        $det_v       = GetLast $lines '^determinism_valid=(yes|no)'
        $int_ok      = GetLast $lines '^integration_ok=(yes|no)'
        $count_v     = GetLast $lines '^record_count_valid=(yes|no)'
        $kb_val      = GetLast $lines '^kb_validation=(yes|no)'

        # [VERIFY_START]
        $actual_s    = GetLast $lines '^\[VERIFY_START\] actual_steps=([0-9]+)'

        $r = [pscustomobject]@{
            config       = $cfg.name
            np           = $np
            run_id       = $run_id
            rec_added    = $rec_added
            kb_before    = $kb_before
            kb_after     = $kb_after
            workload_t   = $workload_t
            runtime_s    = $runtime_s
            ghost_t      = $ghost_t
            mig_t        = $mig_t
            sync_t       = $sync_t
            force_t      = $force_t
            load_r       = $load_r
            net12        = $net12
            net13        = $net13
            net17        = $net17
            net18        = $net18
            primary_bn   = $primary_bn
            primary_pct  = $primary_pct
            secondary    = $secondary
            top_phase    = $top_phase
            top_benefit  = $top_benefit
            rec12        = $rec12
            rec13        = $rec13
            rec17        = $rec17
            rec18        = $rec18
            append_safe  = $append_safe
            det_v        = $det_v
            int_ok       = $int_ok
            count_v      = $count_v
            kb_val       = $kb_val
            actual_steps = $actual_s
        }
        $results += $r

        $bn_pct_r = [math]::Round($primary_pct, 1)
        $tb_r     = [math]::Round($top_benefit, 4)
        Write-Host "    record_added=$rec_added  run_id=$run_id  before=$kb_before -> after=$kb_after  bottleneck=$primary_bn ($bn_pct_r percent)  top_phase=$top_phase ($tb_r s)  kb_val=$kb_val"
    }
}

# ─── TABLE 1: Runtime and Timing Breakdown ─────────────────────────────────────
Write-Host ""
Write-Host ("=" * 120)
Write-Host "TABLE 1: Runtime and Per-Component Timing (seconds, MPI-max)"
Write-Host ("-" * 120)
Write-Host ("{0,-30} {1,4} {2,10} {3,10} {4,10} {5,10} {6,10} {7,10}" -f `
    "config","PU","runtime_s","ghost_s","migration_s","sync_s","force_s","load_r")
Write-Host ("-" * 120)
foreach ($r in $results) {
    Write-Host ("{0,-30} {1,4} {2,10} {3,10} {4,10} {5,10} {6,10} {7,10}" -f `
        $r.config, $r.np, $r.runtime_s, $r.ghost_t, $r.mig_t, $r.sync_t, $r.force_t, $r.load_r)
}

# ─── TABLE 2: Knowledge Base Records ──────────────────────────────────────────
Write-Host ""
Write-Host "TABLE 2: Knowledge Base Record Status"
Write-Host ("-" * 120)
Write-Host ("{0,-30} {1,4} {2,8} {3,12} {4,8} {5,8} {6,10}" -f `
    "config","PU","run_id","rec_added","count_v","kb_val","det_valid")
Write-Host ("-" * 120)
foreach ($r in $results) {
    Write-Host ("{0,-30} {1,4} {2,8} {3,12} {4,8} {5,8} {6,10}" -f `
        $r.config, $r.np, $r.run_id, $r.rec_added, $r.count_v, $r.kb_val, $r.det_v)
}

# ─── TABLE 3: Bottleneck Classification ────────────────────────────────────────
Write-Host ""
Write-Host "TABLE 3: Bottleneck Classification (primary / secondary)"
Write-Host ("-" * 120)
Write-Host ("{0,-30} {1,4} {2,20} {3,12} {4,20} {5,8}" -f `
    "config","PU","primary_bottleneck","pct_%","secondary_bottleneck","top_phase")
Write-Host ("-" * 120)
foreach ($r in $results) {
    Write-Host ("{0,-30} {1,4} {2,20} {3,12} {4,20} {5,8}" -f `
        $r.config, $r.np, $r.primary_bn, ([math]::Round($r.primary_pct,1)), $r.secondary, $r.top_phase)
}

# ─── TABLE 4: AI Recommendations ──────────────────────────────────────────────
Write-Host ""
Write-Host "TABLE 4: AI Interface Recommendations"
Write-Host ("-" * 120)
Write-Host ("{0,-30} {1,4} {2,14} {3,14} {4,14} {5,14} {6,12} {7,10}" -f `
    "config","PU","rec_p12","rec_p13","rec_p17","rec_p18","top_phase","top_s")
Write-Host ("-" * 120)
foreach ($r in $results) {
    Write-Host ("{0,-30} {1,4} {2,14} {3,14} {4,14} {5,14} {6,12} {7,10}" -f `
        $r.config, $r.np, $r.rec12, $r.rec13, $r.rec17, $r.rec18, $r.top_phase, ([math]::Round($r.top_benefit,4)))
}

# ─── TABLE 5: Net Phase Benefits ───────────────────────────────────────────────
Write-Host ""
Write-Host "TABLE 5: Net Phase Benefits (seconds saved; negative = overhead dominates)"
Write-Host ("-" * 120)
Write-Host ("{0,-30} {1,4} {2,12} {3,12} {4,12} {5,12}" -f `
    "config","PU","net_p12_s","net_p13_s","net_p17_s","net_p18_s")
Write-Host ("-" * 120)
foreach ($r in $results) {
    Write-Host ("{0,-30} {1,4} {2,12} {3,12} {4,12} {5,12}" -f `
        $r.config, $r.np, ([math]::Round($r.net12,4)), ([math]::Round($r.net13,4)),
        ([math]::Round($r.net17,4)), ([math]::Round($r.net18,4)))
}

# ─── FINAL KB CONTENTS ─────────────────────────────────────────────────────────
Write-Host ""
Show-KB

# ─── SUMMARY ──────────────────────────────────────────────────────────────────
Write-Host ""
Write-Host ("=" * 120)
$all_added  = ($results | Where-Object { $_.rec_added  -eq "yes" }).Count -eq $results.Count
$all_valid  = ($results | Where-Object { $_.kb_val     -eq "yes" }).Count -eq $results.Count
$all_det    = ($results | Where-Object { $_.det_v      -eq "yes" }).Count -eq $results.Count
$all_int    = ($results | Where-Object { $_.int_ok     -eq "yes" }).Count -eq $results.Count
$total_recs = $results.Count

Write-Host "SUMMARY:"
Write-Host "  Total configs run   : $($results.Count)"
Write-Host "  Records added       : $(($results | Where-Object { $_.rec_added -eq 'yes' }).Count) / $total_recs"
Write-Host "  KB validation pass  : $(($results | Where-Object { $_.kb_val -eq 'yes' }).Count) / $total_recs"
Write-Host "  Determinism valid   : $(($results | Where-Object { $_.det_v -eq 'yes' }).Count) / $total_recs"
Write-Host "  Integration ok      : $(($results | Where-Object { $_.int_ok -eq 'yes' }).Count) / $total_recs"
Write-Host "  all_records_added   : $all_added"
Write-Host "  all_kb_valid        : $all_valid"
Write-Host "  all_determinism_ok  : $all_det"
Write-Host "  all_integration_ok  : $all_int"
Write-Host ""
Write-Host "KB FILE: $kbFile"
if (Test-Path $kbFile) {
    $total_rows = (Get-Content $kbFile).Count
    Write-Host "  Total rows (incl. header): $total_rows  (= $($total_rows - 1) records)"
}
Write-Host ("=" * 120)
Write-Host "PHASE 19B BENCHMARK COMPLETE - $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host ("=" * 120)
