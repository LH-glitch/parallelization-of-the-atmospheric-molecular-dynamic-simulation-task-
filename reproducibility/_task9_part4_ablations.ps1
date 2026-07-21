# ============================================================================
# _task9_part4_ablations.ps1 -- Task 9 Part 4: 6 controlled ablations x 3
# repetitions each, to decompose the corrected-AI speedup into Phase 29's
# and Phase 35's measured contributions.
# ============================================================================
. (Join-Path $PSScriptRoot "_common.ps1")

$root = Get-RepoRoot
$isolationRoot = New-TimestampedDir -BaseDir (Join-Path $root "reproducibility\results") -Prefix "part4_ablations_"
$env:OMP_NUM_THREADS = "4"; $env:OMP_DYNAMIC = "FALSE"; $env:OMP_PROC_BIND = "TRUE"

$common = @("--fixed-domains","512","--workload","heavy","--threads","4","--seed","42","--determinism-check","--summary-only")

$manualNo29No35 = @("--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14",
                     "--phase16","--phase17","--phase18","--phase23","--phase30","--phase31","--phase31b","--phase32",
                     "--migration-mode","improved","--ghost-comm-mode","improved")
$manualWith29No35 = $manualNo29No35 + @("--phase29")
$manualWith29And35 = $manualWith29No35 + @("--phase35")   # standard Mode B
$aiFlags = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory")

# Reuse the warmed/frozen AI memory snapshot already produced by Part 3's
# learned+frozen validation, so configs 4/5/6 all start from the SAME
# validated-good AI state rather than a cold one.
$snapshotSrc = Get-ChildItem (Join-Path $root "reproducibility\results") -Directory -Filter "modeC_learned_frozen_*" |
    Sort-Object Name -Descending | Select-Object -First 1
$seedPaths = @()
if ($snapshotSrc) {
    $snapDir = Join-Path $snapshotSrc.FullName "frozen_snapshot"
    $seedPaths = @("ai_qtable.csv","ai_param_table.csv","ai_combo_table.csv") |
        ForEach-Object { Join-Path $snapDir $_ } | Where-Object { Test-Path $_ }
}
Write-Host "Using AI memory snapshot: $($snapshotSrc.FullName)"

function Run-Ablation {
    param([string]$Label, [string[]]$ExtraArgs, [string[]]$Seeds = @())
    $simTimes = New-Object System.Collections.Generic.List[double]
    $checks = @()
    for ($i = 1; $i -le 3; $i++) {
        $r = Invoke-IsolatedRun -IsolationRoot $isolationRoot -RunLabel "$Label`_rep$i" -Ranks 4 -ExeArgs ($common + $ExtraArgs) -SeedFiles $Seeds
        $s = Get-SimulationSeconds -Path $r.output_path
        if ($null -ne $s) { $simTimes.Add($s) }
        $intOk   = Get-FieldFromOutput -Path $r.output_path -FieldName "integration_ok"
        $physOk  = Get-FieldFromOutput -Path $r.output_path -FieldName "physics_unchanged"
        $rankFail= Get-FieldFromOutput -Path $r.output_path -FieldName "rank_consistency_failures"
        $avgInt  = Get-FieldFromOutput -Path $r.output_path -FieldName "avg_interval"
        $ghostPath = Get-FieldFromOutput -Path $r.output_path -FieldName "active_ghost_path"
        Write-Host "$Label`_rep$i : simulation_s=$s integration_ok=$intOk physics_unchanged=$physOk rank_consistency_failures=$rankFail avg_interval=$avgInt active_ghost_path=$ghostPath"
        $checks += "$Label`_rep$i integration_ok=$intOk physics_unchanged=$physOk rank_consistency_failures=$rankFail"
    }
    $s = Get-Statistics -Values $simTimes.ToArray()
    return @{ stats = $s; checks = $checks }
}

Write-Host "=== 1. Mode B without Phase 29 ==="
$r1 = Run-Ablation -Label "B_no29" -ExtraArgs $manualNo29No35

Write-Host "=== 2. Mode B with Phase 29 (no Phase 35) ==="
$r2 = Run-Ablation -Label "B_with29_no35" -ExtraArgs $manualWith29No35

Write-Host "=== 3. Mode B with Phase 29 and Phase 35 (standard Mode B) ==="
$r3 = Run-Ablation -Label "B_with29and35" -ExtraArgs $manualWith29And35

Write-Host "=== 4. Corrected full AI (baseline for ablations 5/6) ==="
$r4 = Run-Ablation -Label "AI_full" -ExtraArgs ($manualWith29And35 + $aiFlags) -Seeds $seedPaths

Write-Host "=== 5. Corrected full AI with Phase 29 held at interval 1 ==="
$r5 = Run-Ablation -Label "AI_p29held1" -ExtraArgs ($manualWith29And35 + $aiFlags + @("--phase29-hold-interval","1")) -Seeds $seedPaths

Write-Host "=== 6. Corrected full AI with Phase 35 disabled ==="
$r6 = Run-Ablation -Label "AI_no35" -ExtraArgs ($manualWith29No35 + $aiFlags) -Seeds $seedPaths

$summary = @("PART 4 ABLATION SUMMARY", "date_time=$(Get-Date -Format o)",
    "executable_sha256=$(Get-ExeSha256)", "git_commit=$((Get-GitCommitInfo).commit_hash)", "")
foreach ($pair in @(
    @("1_B_no29", $r1), @("2_B_with29_no35", $r2), @("3_B_with29and35", $r3),
    @("4_AI_full", $r4), @("5_AI_p29held1", $r5), @("6_AI_no35", $r6))) {
    $name = $pair[0]; $res = $pair[1]; $s = $res.stats
    $summary += "--- $name ---"
    $summary += "n=$($s.n) mean=$([math]::Round($s.mean,3)) median=$([math]::Round($s.median,3)) min=$([math]::Round($s.min,3)) max=$([math]::Round($s.max,3)) stddev=$([math]::Round($s.stddev,3)) cv_pct=$([math]::Round($s.cv_pct,2))"
    $summary += $res.checks
}

$summaryPath = Join-Path $isolationRoot "ablation_summary.txt"
$summary | Set-Content $summaryPath -Encoding utf8
$summary | ForEach-Object { Write-Host $_ }
Write-Host ""
Write-Host "Results directory: $isolationRoot"
