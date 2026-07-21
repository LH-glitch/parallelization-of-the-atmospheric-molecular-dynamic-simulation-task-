# ============================================================================
# _task9_modeC_learned_frozen.ps1 -- Task 9 Part 3's Mode C learned (3-rep
# controlled sequence) and frozen (7 reps, identical restored snapshot)
# validation. Not part of the general-purpose reproducibility\ package
# (that's run_heavy_3mode.ps1) -- this is the specific, larger-N validation
# Part 3 asks for, kept alongside it for provenance.
# ============================================================================
. (Join-Path $PSScriptRoot "_common.ps1")

$root = Get-RepoRoot
$resultsRoot = Join-Path $root "reproducibility\results"
$isolationRoot = New-TimestampedDir -BaseDir $resultsRoot -Prefix "modeC_learned_frozen_"

$env:OMP_NUM_THREADS = "4"; $env:OMP_DYNAMIC = "FALSE"; $env:OMP_PROC_BIND = "TRUE"

$common = @("--fixed-domains","512","--workload","heavy","--threads","4","--seed","42","--determinism-check","--summary-only")
$manualFlags = @(
    "--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14",
    "--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32",
    "--phase35","--migration-mode","improved","--ghost-comm-mode","improved"
)
$aiFlags = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory")
$resetFlags = @("--reset-ai-memory","--reset-ai-param-memory","--reset-ai-combo-memory")

# ---- Mode C cold: 3 independent cold repetitions (fresh isolated dir + reset flags each time) ----
Write-Host "=== Mode C cold (3 independent repetitions) ==="
$coldSim = New-Object System.Collections.Generic.List[double]
for ($i = 1; $i -le 3; $i++) {
    $r = Invoke-IsolatedRun -IsolationRoot $isolationRoot -RunLabel "cold_rep$i" -Ranks 4 -ExeArgs ($common + $manualFlags + $aiFlags + $resetFlags)
    $s = Get-SimulationSeconds -Path $r.output_path
    if ($null -ne $s) { $coldSim.Add($s) }
    Write-Host "cold_rep$i simulation_s=$s exit=$($r.exit_code)"
}

# ---- Mode C learned: ONE dedicated directory, 3 reps in sequence, no reset between them ----
Write-Host "=== Mode C learned (controlled 3-rep sequence, same directory, memory persists) ==="
$learnedDir = Join-Path $isolationRoot "learned_sequence"
New-Item -ItemType Directory -Force -Path $learnedDir | Out-Null
$learnedExe = Join-Path $learnedDir "ConsoleApplication1.exe"
Copy-Item (Get-ReleaseExePath) $learnedExe -Force
$learnedSim = New-Object System.Collections.Generic.List[double]
for ($i = 1; $i -le 3; $i++) {
    $extra = if ($i -eq 1) { $resetFlags } else { @() }  # only the FIRST of the sequence starts cold
    $argLine = (@("-n","4","`"$learnedExe`"") + $common + $manualFlags + $aiFlags + $extra) -join " "
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = "mpiexec"; $psi.Arguments = $argLine; $psi.WorkingDirectory = $learnedDir
    $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.UseShellExecute = $false
    $proc = [System.Diagnostics.Process]::Start($psi)
    $stdoutTask = $proc.StandardOutput.ReadToEndAsync(); $stderrTask = $proc.StandardError.ReadToEndAsync()
    $proc.WaitForExit(30*60*1000) | Out-Null
    $sw.Stop()
    $stdoutStr = ""; $stderrStr = ""
    try { $stdoutStr = $stdoutTask.Result } catch {}
    try { $stderrStr = $stderrTask.Result } catch {}
    $out = $stdoutStr + "`n" + $stderrStr
    $outPath = Join-Path $learnedDir "output_rep$i.txt"
    $out | Set-Content $outPath -Encoding utf8
    $s = Get-SimulationSeconds -Path $outPath
    if ($null -ne $s) { $learnedSim.Add($s) }
    Write-Host "learned_rep$i simulation_s=$s exit=$($proc.ExitCode) (memory carried over from previous rep in this sequence)"
}

# ---- Snapshot the learned-sequence's final AI memory state, to restore before each frozen rep ----
$snapshotDir = Join-Path $isolationRoot "frozen_snapshot"
New-Item -ItemType Directory -Force -Path $snapshotDir | Out-Null
$memFiles = @("ai_qtable.csv","ai_param_table.csv","ai_combo_table.csv")
foreach ($f in $memFiles) {
    $src = Join-Path $learnedDir "output_rank0\$f"
    if (Test-Path $src) { Copy-Item $src (Join-Path $snapshotDir $f) -Force }
}

# ---- Mode C frozen: 7 reps, identical restored snapshot before every run, fresh isolated dir each time ----
Write-Host "=== Mode C frozen (7 repetitions, identical restored snapshot each time) ==="
$frozenSim = New-Object System.Collections.Generic.List[double]
$seedPaths = $memFiles | ForEach-Object { Join-Path $snapshotDir $_ } | Where-Object { Test-Path $_ }
for ($i = 1; $i -le 7; $i++) {
    $r = Invoke-IsolatedRun -IsolationRoot $isolationRoot -RunLabel "frozen_rep$i" -Ranks 4 `
         -ExeArgs ($common + $manualFlags + $aiFlags) -SeedFiles $seedPaths
    $s = Get-SimulationSeconds -Path $r.output_path
    if ($null -ne $s) { $frozenSim.Add($s) }
    Write-Host "frozen_rep$i simulation_s=$s exit=$($r.exit_code)"
}

$coldStats    = Get-Statistics -Values $coldSim.ToArray()
$learnedStats = Get-Statistics -Values $learnedSim.ToArray()
$frozenStats  = Get-Statistics -Values $frozenSim.ToArray()

$summary = @(
    "MODE C COLD/LEARNED/FROZEN SUMMARY", "date_time=$(Get-Date -Format o)",
    "executable_sha256=$(Get-ExeSha256)", "git_commit=$((Get-GitCommitInfo).commit_hash)",
    "--- cold (n=$($coldStats.n)) ---",
    "mean=$($coldStats.mean) median=$($coldStats.median) min=$($coldStats.min) max=$($coldStats.max) stddev=$($coldStats.stddev) cv_pct=$($coldStats.cv_pct) ci95=[$($coldStats.ci95_low),$($coldStats.ci95_high)]",
    "--- learned (n=$($learnedStats.n), sequence, not independent samples) ---",
    "mean=$($learnedStats.mean) median=$($learnedStats.median) min=$($learnedStats.min) max=$($learnedStats.max) stddev=$($learnedStats.stddev) cv_pct=$($learnedStats.cv_pct)",
    "--- frozen (n=$($frozenStats.n)) ---",
    "mean=$($frozenStats.mean) median=$($frozenStats.median) min=$($frozenStats.min) max=$($frozenStats.max) stddev=$($frozenStats.stddev) cv_pct=$($frozenStats.cv_pct) ci95=[$($frozenStats.ci95_low),$($frozenStats.ci95_high)]"
)
$summaryPath = Join-Path $isolationRoot "summary.txt"
$summary | Set-Content $summaryPath -Encoding utf8
$summary | ForEach-Object { Write-Host $_ }
Write-Host ""
Write-Host "Results directory: $isolationRoot"
