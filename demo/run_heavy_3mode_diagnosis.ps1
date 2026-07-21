# ============================================================================
# run_heavy_3mode_diagnosis.ps1 -- Task 8, Part 2: controlled 3-mode
# reproduction of the heavy-demo AI regression.
#
# MODE A -- EVERYTHING OFF: no phase flags, no AI flags, default
#           migration/ghost behavior.
# MODE B -- MANUAL SOLUTIONS, NO AI: all validated manual phases +
#           migration-mode improved + ghost-comm-mode improved. No AI.
# MODE C -- MANUAL SOLUTIONS + FULL AI: Mode B plus Phase 33/34/36/37 and
#           all AI-memory flags.
#
# Particle count, step count, fixed-domain layout (512 -> 16x32, exact
# factorization, see fixed_domain.h), MPI ranks, OpenMP threads, seed,
# workload, and environment variables are IDENTICAL across every run in
# this script.
# ============================================================================
$ErrorActionPreference = "Stop"

$projectRoot = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $projectRoot "ConsoleApplication1\x64\Release\ConsoleApplication1.exe"
$workDir = Join-Path $projectRoot "ConsoleApplication1\x64\Release"
$resultsDir = Join-Path $PSScriptRoot "heavy_3mode_diagnosis"

if (-not (Test-Path $exe)) { throw "Release executable not found: $exe" }
New-Item -ItemType Directory -Force -Path $resultsDir | Out-Null

Set-Location $workDir
$env:OMP_NUM_THREADS = "4"
$env:OMP_DYNAMIC = "FALSE"
$env:OMP_PROC_BIND = "TRUE"

$statusFile = Join-Path $resultsDir "status.txt"
"START $(Get-Date -Format o)" | Out-File -FilePath $statusFile -Encoding utf8

# ---- Common configuration (identical across every mode/run) ----
$common = @("--fixed-domains","512","--workload","heavy","--threads","4","--seed","42","--determinism-check","--summary-only")

# MODE B phase/flag set (exact list from Task 8, Part 1)
$modeBFlags = @(
    "--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14",
    "--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32",
    "--phase35","--migration-mode","improved","--ghost-comm-mode","improved"
)

# MODE C adds these on top of Mode B
$modeCAiFlags = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory")
$resetFlags   = @("--reset-ai-memory","--reset-ai-param-memory","--reset-ai-combo-memory")

$memFiles = @("ai_qtable.csv", "ai_param_table.csv", "ai_combo_table.csv")
$snapshotDir = Join-Path $resultsDir "frozen_snapshot"

function Run-One([string]$Label, [string[]]$ExtraArgs, [string]$OutName) {
    $outPath = Join-Path $resultsDir $OutName
    $argLine = (@("-n", "4", "`"$exe`"") + $common + $ExtraArgs) -join " "
    Add-Content $statusFile "STAGE $Label START $(Get-Date -Format o)"
    Add-Content $statusFile "CMD mpiexec $argLine"

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = "mpiexec"
    $psi.Arguments = $argLine
    $psi.WorkingDirectory = $workDir
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.UseShellExecute = $false
    $proc = [System.Diagnostics.Process]::Start($psi)
    $stdoutTask = $proc.StandardOutput.ReadToEndAsync()
    $stderrTask = $proc.StandardError.ReadToEndAsync()
    $completed = $proc.WaitForExit(25 * 60 * 1000)
    if (-not $completed) {
        Add-Content $statusFile "STAGE $Label TIMEOUT -- killing"
        try { & taskkill /PID $proc.Id /T /F 2>&1 | Out-Null } catch {}
        Start-Sleep -Seconds 2
    }
    $sw.Stop()
    $stdout = ""; $stderr = ""
    try { $stdout = $stdoutTask.Result } catch {}
    try { $stderr = $stderrTask.Result } catch {}
    # utf8 (not the PowerShell Tee-Object default UTF-16) for straightforward
    # downstream grep/Select-String post-processing.
    ($stdout + "`n" + $stderr) | Out-File -FilePath $outPath -Encoding utf8
    $exitCode = -1
    try { $exitCode = $proc.ExitCode } catch {}
    $wallClockS = $sw.Elapsed.TotalSeconds
    Add-Content $statusFile "STAGE $Label END $(Get-Date -Format o) wall_clock_s=$wallClockS exit=$exitCode completed=$completed"
    "$Label wall_clock_s=$wallClockS" | Add-Content (Join-Path $resultsDir "wallclock_times.txt")
    return @{ Log = $outPath; ExitCode = $exitCode; Completed = $completed; WallClockS = $wallClockS }
}

# ============================================================================
# MODE A -- EVERYTHING OFF, 3 repetitions
# ============================================================================
for ($i = 1; $i -le 3; $i++) {
    Run-One "ModeA_rep$i" @() "modeA_rep$i.txt" | Out-Null
}

# ============================================================================
# MODE B -- MANUAL SOLUTIONS, NO AI, 3 repetitions
# ============================================================================
for ($i = 1; $i -le 3; $i++) {
    Run-One "ModeB_rep$i" $modeBFlags "modeB_rep$i.txt" | Out-Null
}

# ============================================================================
# MODE C -- MANUAL SOLUTIONS + FULL AI
# ============================================================================
# Cold: reset all persistent AI memory, single run.
Run-One "ModeC_cold" ($modeBFlags + $modeCAiFlags + $resetFlags) "modeC_cold.txt" | Out-Null

# Learned: continue from cold's on-disk memory state, no reset, single run.
Run-One "ModeC_learned" ($modeBFlags + $modeCAiFlags) "modeC_learned.txt" | Out-Null

# Snapshot the post-"learned" memory state -- this is the frozen baseline
# every frozen repetition restores BEFORE running, so one repeat cannot
# train the next.
New-Item -ItemType Directory -Force -Path $snapshotDir | Out-Null
foreach ($f in $memFiles) {
    $src = Join-Path $workDir $f
    if (Test-Path $src) { Copy-Item $src (Join-Path $snapshotDir $f) -Force }
}
Add-Content $statusFile "FROZEN_SNAPSHOT_TAKEN $(Get-Date -Format o)"

# Frozen: restore the identical snapshot before EVERY repetition.
for ($i = 1; $i -le 3; $i++) {
    foreach ($f in $memFiles) {
        $snap = Join-Path $snapshotDir $f
        if (Test-Path $snap) { Copy-Item $snap (Join-Path $workDir $f) -Force }
    }
    Add-Content $statusFile "FROZEN_SNAPSHOT_RESTORED before rep$i $(Get-Date -Format o)"
    Run-One "ModeC_frozen_rep$i" ($modeBFlags + $modeCAiFlags) "modeC_frozen_rep$i.txt" | Out-Null
}
# Restore snapshot one final time so this script leaves persistent memory in
# a known, reproducible state rather than whatever the last frozen rep wrote.
foreach ($f in $memFiles) {
    $snap = Join-Path $snapshotDir $f
    if (Test-Path $snap) { Copy-Item $snap (Join-Path $workDir $f) -Force }
}

Add-Content $statusFile "ALL STAGES DONE $(Get-Date -Format o)"
"DONE" | Out-File -FilePath (Join-Path $resultsDir "DONE.txt") -Encoding utf8
Write-Host "3-mode diagnosis complete. Results in $resultsDir"
