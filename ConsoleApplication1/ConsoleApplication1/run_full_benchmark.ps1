# ============================================================================
# run_full_benchmark.ps1 -- runs the full 6-stage controlled benchmark
# sequence (baseline, ai_cold, ai_learned, frozen x3) for ONE fixed domain
# count, at 8 PU x 2 OMP threads, HEAVY workload, 50000 particles, 1000
# steps, seed 42. Designed to run DETACHED (Start-Process) so it survives
# independent of any interactive tool-call timeout; progress and completion
# are tracked via the log files it writes.
#
# Usage: powershell -File run_full_benchmark.ps1 -Domains 256 -ResultsDir <path> -TimeoutMinutes 45
# ============================================================================
param(
    [Parameter(Mandatory=$true)][int]$Domains,
    [string]$ExePath = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe",
    [string]$MpiExec = "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe",
    [string]$ResultsDir = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\controlled_benchmark_results",
    [string]$WorkRoot = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release",
    [int]$TimeoutMinutes = 45
)

$ErrorActionPreference = "Continue"
$env:OMP_NUM_THREADS = "2"
$env:OMP_DYNAMIC = "FALSE"
$env:OMP_PROC_BIND = "TRUE"

$WorkDir = Join-Path $WorkRoot "bench_$($Domains)domains"
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
New-Item -ItemType Directory -Force -Path $ResultsDir | Out-Null

$statusFile = Join-Path $ResultsDir "status_$Domains.txt"
"START $(Get-Date -Format o)" | Out-File -FilePath $statusFile -Encoding utf8

# --particles / --steps are NOT separate CLI flags in this project: particle
# count and step count come from the --workload preset (heavy = N=50000,
# steps=1000 -- exactly the task's requested values already).
$commonArgs = @(
    "--fixed-domains", $Domains,
    "--workload", "heavy",
    "--seed", 42,
    "--determinism-check",
    "--summary-only",
    "--threads", 2
)

# Baseline: every EXISTING underlying optimization phase ON (phase10/16/17/18
# are the pre-AI legacy rule-based automation -- distinct from the Q-learning/
# RuntimeAIManager decision phases 33/34/36/37 that the task explicitly says
# to disable), with 33/34/36/37 OFF and no AI memory flags -> no AI memory is
# ever loaded (only Phase 33B/34/37 read ai_*.csv, and all three are off).
$baselinePhases = @("--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14","--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32","--phase35")
$aiPhases       = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory") + $baselinePhases

function Run-Stage([string]$StageName, [string[]]$ExtraArgs) {
    $logPath = Join-Path $WorkDir "$StageName.log"
    $allArgs = @("-n", "8", "`"$ExePath`"") + $commonArgs + $ExtraArgs
    $argLine = $allArgs -join " "

    Add-Content $statusFile "STAGE $StageName START $(Get-Date -Format o)"
    Add-Content $statusFile "CMD mpiexec $argLine"

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $MpiExec
    $psi.Arguments = $argLine
    $psi.WorkingDirectory = $WorkDir
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.UseShellExecute = $false
    $proc = [System.Diagnostics.Process]::Start($psi)

    $stdoutTask = $proc.StandardOutput.ReadToEndAsync()
    $stderrTask = $proc.StandardError.ReadToEndAsync()

    $completed = $proc.WaitForExit($TimeoutMinutes * 60 * 1000)
    if (-not $completed) {
        Add-Content $statusFile "STAGE $StageName TIMEOUT after $TimeoutMinutes minutes -- killing process tree"
        try { & taskkill /PID $proc.Id /T /F 2>&1 | Out-Null } catch {}
        Start-Sleep -Seconds 2
    }
    $sw.Stop()

    $stdout = ""; $stderr = ""
    try { $stdout = $stdoutTask.Result } catch {}
    try { $stderr = $stderrTask.Result } catch {}
    ($stdout + "`n" + $stderr) | Out-File -FilePath $logPath -Encoding utf8

    $exitCode = -1
    try { $exitCode = $proc.ExitCode } catch {}

    Add-Content $statusFile "STAGE $StageName END $(Get-Date -Format o) elapsed_s=$($sw.Elapsed.TotalSeconds) exit=$exitCode completed=$completed"
    return @{ Log = $logPath; ExitCode = $exitCode; Completed = $completed; ElapsedS = $sw.Elapsed.TotalSeconds }
}

function Copy-ToResults([string]$SrcLog, [string]$DestName) {
    $dest = Join-Path $ResultsDir $DestName
    Copy-Item $SrcLog $dest -Force
}

function Snapshot-Memory([string]$SnapshotDir) {
    New-Item -ItemType Directory -Force -Path $SnapshotDir | Out-Null
    foreach ($f in @("ai_qtable.csv","ai_param_table.csv","ai_combo_table.csv","ai_run_history.csv")) {
        $src = Join-Path $WorkDir "output_rank0\$f"
        if (Test-Path $src) { Copy-Item $src (Join-Path $SnapshotDir $f) -Force }
    }
}
function Restore-Memory([string]$SnapshotDir) {
    $dst = Join-Path $WorkDir "output_rank0"
    New-Item -ItemType Directory -Force -Path $dst | Out-Null
    foreach ($f in @("ai_qtable.csv","ai_param_table.csv","ai_combo_table.csv","ai_run_history.csv")) {
        $src = Join-Path $SnapshotDir $f
        if (Test-Path $src) { Copy-Item $src (Join-Path $dst $f) -Force }
        else { Remove-Item (Join-Path $dst $f) -Force -ErrorAction SilentlyContinue }
    }
}
function Delete-WorkingMemory() {
    $dst = Join-Path $WorkDir "output_rank0"
    foreach ($f in @("ai_qtable.csv","ai_param_table.csv","ai_combo_table.csv","ai_run_history.csv")) {
        Remove-Item (Join-Path $dst $f) -Force -ErrorAction SilentlyContinue
    }
}

# ---- Stage 1: baseline (AI phases off, no AI memory loaded) ----
$r1 = Run-Stage "01_baseline" $baselinePhases
Copy-ToResults $r1.Log "controlled_fixed_$($Domains)_baseline.txt"

# ---- Stage 2: cold AI (isolate/remove memory first, since this is a fresh WorkDir there is none yet; explicit reset flags for safety/clarity anyway) ----
Delete-WorkingMemory
$r2 = Run-Stage "02_ai_cold" ($aiPhases + @("--reset-ai-memory","--reset-ai-param-memory","--reset-ai-combo-memory"))
Copy-ToResults $r2.Log "controlled_fixed_$($Domains)_ai_cold.txt"

# ---- Stage 3: learned AI (same command, no reset -- continues from cold's save) ----
$r3 = Run-Stage "03_ai_learned" $aiPhases
Copy-ToResults $r3.Log "controlled_fixed_$($Domains)_ai_learned.txt"

# ---- Snapshot memory exactly as ai_learned left it ----
$snapshotDir = Join-Path $WorkDir "frozen_snapshot"
Snapshot-Memory $snapshotDir

# ---- Stage 4: 3 frozen repeats, each restoring the SAME snapshot first ----
$frozenResults = @()
for ($i = 1; $i -le 3; $i++) {
    Delete-WorkingMemory
    Restore-Memory $snapshotDir
    $rf = Run-Stage "0$($i+3)_frozen_repeat_$i" $aiPhases
    Copy-ToResults $rf.Log "controlled_fixed_$($Domains)_frozen_$i.txt"
    $frozenResults += $rf
}

Add-Content $statusFile "ALL STAGES DONE $(Get-Date -Format o)"
Add-Content $statusFile ("SUMMARY baseline_completed={0} cold_completed={1} learned_completed={2} frozen1={3} frozen2={4} frozen3={5}" -f `
    $r1.Completed, $r2.Completed, $r3.Completed, $frozenResults[0].Completed, $frozenResults[1].Completed, $frozenResults[2].Completed)
"DONE" | Out-File -FilePath (Join-Path $ResultsDir "DONE_$Domains.txt") -Encoding utf8
