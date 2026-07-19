# ============================================================================
# run_ghost_safety_benchmark.ps1 -- 6-run ghost-safety-forced-send benchmark
# matrix at the official fixed configuration: 8 MPI PUs, 2 OMP threads/rank,
# --fixed-domains 513, heavy workload (50000 particles, 1000 steps), seed 42.
#
# Runs: A legacy baseline, B shadow, C/D/E improved x3, F AI-enabled regression.
# AI phases OFF for A-E (isolates the ghost-safety-mode effect); ON for F only.
# Designed to run DETACHED (Start-Process) so it survives independent of any
# interactive tool-call timeout; progress/completion tracked via log files.
# ============================================================================
param(
    [string]$ExePath = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe",
    [string]$MpiExec = "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe",
    [string]$ResultsDir = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ghost_safety_benchmark_results",
    [string]$WorkRoot = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release",
    [int]$TimeoutMinutes = 45
)

$ErrorActionPreference = "Continue"
$env:OMP_NUM_THREADS = "2"
$env:OMP_DYNAMIC = "FALSE"
$env:OMP_PROC_BIND = "TRUE"

$WorkDir = Join-Path $WorkRoot "bench_ghost_safety_513"
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
New-Item -ItemType Directory -Force -Path $ResultsDir | Out-Null

$statusFile = Join-Path $ResultsDir "status.txt"
"START $(Get-Date -Format o)" | Out-File -FilePath $statusFile -Encoding utf8

$commonArgs = @(
    "--fixed-domains", 513,
    "--workload", "heavy",
    "--seed", 42,
    "--determinism-check",
    "--summary-only",
    "--threads", 2
)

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

function Delete-WorkingMemory() {
    $dst = Join-Path $WorkDir "output_rank0"
    foreach ($f in @("ai_qtable.csv","ai_param_table.csv","ai_combo_table.csv","ai_run_history.csv")) {
        Remove-Item (Join-Path $dst $f) -Force -ErrorAction SilentlyContinue
    }
}

# ---- Run A: legacy baseline (ghost-safety-mode=legacy, AI phases OFF) ----
$rA = Run-Stage "A_legacy_baseline" ($baselinePhases + @("--ghost-safety-mode", "legacy"))
Copy-ToResults $rA.Log "ghost_safety_legacy_baseline.txt"

# ---- Run B: shadow mode (ghost-safety-mode=shadow, AI phases OFF) ----
$rB = Run-Stage "B_shadow" ($baselinePhases + @("--ghost-safety-mode", "shadow"))
Copy-ToResults $rB.Log "ghost_safety_shadow.txt"

# ---- Runs C/D/E: improved active x3 (ghost-safety-mode=improved, AI phases OFF) ----
$improvedResults = @()
for ($i = 1; $i -le 3; $i++) {
    $r = Run-Stage "CDE_improved_$i" ($baselinePhases + @("--ghost-safety-mode", "improved"))
    Copy-ToResults $r.Log "ghost_safety_improved_$i.txt"
    $improvedResults += $r
}

# ---- Run F: AI-enabled compatibility regression (ghost-safety-mode=improved, AI phases ON, cold memory) ----
Delete-WorkingMemory
$rF = Run-Stage "F_ai_regression" ($aiPhases + @("--ghost-safety-mode", "improved", "--reset-ai-memory","--reset-ai-param-memory","--reset-ai-combo-memory"))
Copy-ToResults $rF.Log "ghost_safety_ai_regression.txt"

Add-Content $statusFile "ALL STAGES DONE $(Get-Date -Format o)"
Add-Content $statusFile ("SUMMARY legacy={0} shadow={1} improved1={2} improved2={3} improved3={4} ai_regression={5}" -f `
    $rA.Completed, $rB.Completed, $improvedResults[0].Completed, $improvedResults[1].Completed, $improvedResults[2].Completed, $rF.Completed)
"DONE" | Out-File -FilePath (Join-Path $ResultsDir "DONE.txt") -Encoding utf8
