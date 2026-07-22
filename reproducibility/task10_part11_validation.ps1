# ============================================================================
# task10_part11_validation.ps1 -- Task 10, Part 11: controlled validation at
# the exact heavy 4x4x512 configuration. Manual/SAFE/FROZEN, 5 reps each,
# isolated working directories, identical conditions.
# ============================================================================
. (Join-Path $PSScriptRoot "_common.ps1")

$root = Get-RepoRoot
$isolationRoot = New-TimestampedDir -BaseDir (Join-Path $root "reproducibility\results") -Prefix "task10_part11_"
$env:OMP_NUM_THREADS = "4"; $env:OMP_DYNAMIC = "FALSE"; $env:OMP_PROC_BIND = "TRUE"

$common = @("--fixed-domains","512","--workload","heavy","--threads","4","--seed","42","--determinism-check","--summary-only")
$manualFlags = @(
    "--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14",
    "--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32",
    "--phase35","--migration-mode","improved","--ghost-comm-mode","improved"
)
$aiFlagsBase = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory")

function Run-N {
    param([string]$Label, [string[]]$ExtraArgs, [int]$N, [string[]]$Seeds = @())
    $rows = @()
    for ($i = 1; $i -le $N; $i++) {
        $r = Invoke-IsolatedRun -IsolationRoot $isolationRoot -RunLabel "$Label`_rep$i" -Ranks 4 -ExeArgs ($common + $ExtraArgs) -SeedFiles $Seeds
        $simS      = Get-SimulationSeconds -Path $r.output_path
        $ghostT    = Get-FieldFromOutput -Path $r.output_path -FieldName "ghost_exchange_time"
        $avgInt    = Get-FieldFromOutput -Path $r.output_path -FieldName "avg_interval"
        $commSaved = Get-FieldFromOutput -Path $r.output_path -FieldName "comm_saved_pct"
        $rollbacks = Get-FieldFromOutput -Path $r.output_path -FieldName "p34_rollbacks_created"
        $noops     = Get-FieldFromOutput -Path $r.output_path -FieldName "p34_noop_count"
        $intOk     = Get-FieldFromOutput -Path $r.output_path -FieldName "integration_ok"
        $detOk     = Get-FieldFromOutput -Path $r.output_path -FieldName "determinism_valid"
        $rankFail  = Get-FieldFromOutput -Path $r.output_path -FieldName "rank_consistency_failures"
        Write-Host "$Label`_rep$i : simulation_s=$simS ghost_time=$ghostT avg_interval=$avgInt comm_saved_pct=$commSaved rollbacks=$rollbacks noops=$noops integration_ok=$intOk determinism_valid=$detOk rank_consistency_failures=$rankFail"
        $rows += [ordered]@{ sim=$simS; ghost=$ghostT; avgInt=$avgInt; commSaved=$commSaved; rollbacks=$rollbacks; noops=$noops; intOk=$intOk; detOk=$detOk; rankFail=$rankFail }
    }
    return $rows
}

Write-Host "=== Manual: 5 repetitions ==="
$manualRows = Run-N -Label "Manual" -ExtraArgs $manualFlags -N 5

Write-Host "=== SAFE AI: 5 repetitions ==="
$safeRows = Run-N -Label "SafeAI" -ExtraArgs ($manualFlags + $aiFlagsBase + @("--ai-mode","safe")) -N 5

Write-Host "=== FROZEN AI: preparing a validated snapshot ==="
$snapDir = Join-Path $isolationRoot "frozen_snapshot_source"
New-Item -ItemType Directory -Force -Path $snapDir | Out-Null
$snapExe = Join-Path $snapDir "ConsoleApplication1.exe"
Copy-Item (Get-ReleaseExePath) $snapExe -Force
$snapArgLine = (@("-n","4","`"$snapExe`"") + $common + $manualFlags + $aiFlagsBase + @("--ai-mode","safe","--reset-ai-param-memory","--reset-ai-combo-memory","--reset-ai-memory")) -join " "
$snapPsi = New-Object System.Diagnostics.ProcessStartInfo
$snapPsi.FileName = "mpiexec"; $snapPsi.Arguments = $snapArgLine; $snapPsi.WorkingDirectory = $snapDir
$snapPsi.RedirectStandardOutput = $true; $snapPsi.RedirectStandardError = $true; $snapPsi.UseShellExecute = $false
$snapProc = [System.Diagnostics.Process]::Start($snapPsi)
$so = $snapProc.StandardOutput.ReadToEndAsync(); $se = $snapProc.StandardError.ReadToEndAsync()
$snapProc.WaitForExit(20*60*1000) | Out-Null
Write-Host "Snapshot-source run exit=$($snapProc.ExitCode)"
$snapshotDir = Join-Path $isolationRoot "frozen_snapshot"
New-Item -ItemType Directory -Force -Path $snapshotDir | Out-Null
foreach ($f in @("ai_qtable.csv","ai_param_table.csv","ai_combo_table.csv")) {
    $src = Join-Path $snapDir "output_rank0\$f"
    if (Test-Path $src) { Copy-Item $src (Join-Path $snapshotDir $f) -Force }
}
$seedPaths = Get-ChildItem $snapshotDir -File | ForEach-Object { $_.FullName }

Write-Host "=== FROZEN AI: 5 repetitions (identical restored snapshot each time) ==="
$frozenRows = Run-N -Label "FrozenAI" -ExtraArgs ($manualFlags + $aiFlagsBase + @("--ai-mode","frozen")) -N 5 -Seeds $seedPaths

function Summarize([string]$Name, $Rows) {
    $sims = $Rows | ForEach-Object { [double]$_.sim }
    $s = Get-Statistics -Values $sims
    $rollbackTotal = ($Rows | ForEach-Object { [int]$_.rollbacks } | Measure-Object -Sum).Sum
    $allIntOk = -not ($Rows | Where-Object { $_.intOk -ne "yes" })
    $allDetOk = -not ($Rows | Where-Object { $_.detOk -ne "yes" })
    $allRankOk = -not ($Rows | Where-Object { $_.rankFail -ne "0" })
    return @(
        "--- $Name ---",
        "n=$($s.n) mean=$([math]::Round($s.mean,3)) median=$([math]::Round($s.median,3)) stddev=$([math]::Round($s.stddev,3)) cv_pct=$([math]::Round($s.cv_pct,2)) ci95=[$([math]::Round($s.ci95_low,3)),$([math]::Round($s.ci95_high,3))]",
        "total_rollbacks=$rollbackTotal all_integration_ok=$allIntOk all_determinism_valid=$allDetOk all_rank_consistency_ok=$allRankOk"
    )
}

$summary = @("TASK 10 PART 11 CONTROLLED VALIDATION", "date_time=$(Get-Date -Format o)",
    "executable_sha256=$(Get-ExeSha256)", "git_commit=$((Get-GitCommitInfo).commit_hash)", "")
$summary += Summarize "Manual" $manualRows
$summary += Summarize "SAFE AI" $safeRows
$summary += Summarize "FROZEN AI" $frozenRows

$manualMean = (Get-Statistics -Values ($manualRows | ForEach-Object { [double]$_.sim })).mean
$safeMean   = (Get-Statistics -Values ($safeRows   | ForEach-Object { [double]$_.sim })).mean
$frozenMean = (Get-Statistics -Values ($frozenRows | ForEach-Object { [double]$_.sim })).mean
$safeCv     = (Get-Statistics -Values ($safeRows   | ForEach-Object { [double]$_.sim })).cv_pct
$frozenCv   = (Get-Statistics -Values ($frozenRows | ForEach-Object { [double]$_.sim })).cv_pct
$noiseMarginSafe   = 3.0 * [math]::Max($safeCv, 3.0)
$noiseMarginFrozen = 3.0 * [math]::Max($frozenCv, 3.0)
$safeVsManualPct   = if ($manualMean -gt 0) { 100.0 * ($manualMean - $safeMean) / $manualMean } else { 0 }
$frozenVsManualPct = if ($manualMean -gt 0) { 100.0 * ($manualMean - $frozenMean) / $manualMean } else { 0 }

$summary += ""
$summary += "safe_vs_manual_pct=$([math]::Round($safeVsManualPct,2)) (noise_margin_pct=$([math]::Round($noiseMarginSafe,2)))"
$summary += "frozen_vs_manual_pct=$([math]::Round($frozenVsManualPct,2)) (noise_margin_pct=$([math]::Round($noiseMarginFrozen,2)))"
$summary += "safe_ai_not_measurably_worse_than_manual=$(if (-$safeVsManualPct -le $noiseMarginSafe) {'yes'} else {'no'})"
$summary += "frozen_ai_not_measurably_worse_than_manual=$(if (-$frozenVsManualPct -le $noiseMarginFrozen) {'yes'} else {'no'})"

$summaryPath = Join-Path $isolationRoot "part11_summary.txt"
$summary | Set-Content $summaryPath -Encoding utf8
$summary | ForEach-Object { Write-Host $_ }
Write-Host ""
Write-Host "Results directory: $isolationRoot"
