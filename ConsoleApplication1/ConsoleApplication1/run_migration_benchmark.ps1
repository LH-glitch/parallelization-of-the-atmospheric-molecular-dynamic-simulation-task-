# ============================================================================
# run_migration_benchmark.ps1 -- official controlled validation matrix for the
# migration communication improvement (static peer-set discovery replacing
# per-step MPI_Allgather-based discovery). Official configuration: 16 MPI PUs
# x 1 OpenMP thread, --fixed-domains 513, heavy workload (50000/1000), seed 42.
#
# Runs: A legacy(16pu) B instrumented-legacy-repeat(16pu) C/D/E improved(16pu)x3
#       F 8pu-regression(improved) G AI-regression(16pu improved+AI)
# ============================================================================
param(
    [string]$ExePath = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe",
    [string]$MpiExec = "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe",
    [string]$ResultsDir = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\migration_benchmark_results",
    [string]$WorkRoot = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release",
    [int]$TimeoutMinutes = 20
)

$ErrorActionPreference = "Continue"
$env:OMP_DYNAMIC = "FALSE"
$env:OMP_PROC_BIND = "TRUE"

$WorkDir = Join-Path $WorkRoot "bench_migration_513"
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
New-Item -ItemType Directory -Force -Path $ResultsDir | Out-Null

$statusFile = Join-Path $ResultsDir "status.txt"
"START $(Get-Date -Format o)" | Out-File -FilePath $statusFile -Encoding utf8

$baseArgs16 = @(
    "--fixed-domains", 513, "--workload", "heavy", "--seed", 42,
    "--determinism-check", "--summary-only", "--threads", 1
)
$baseArgs8 = @(
    "--fixed-domains", 513, "--workload", "heavy", "--seed", 42,
    "--determinism-check", "--summary-only", "--threads", 2
)

$baselinePhases = @("--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14","--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32","--phase35")
$aiPhases       = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory") + $baselinePhases

function Run-Stage([string]$StageName, [int]$Ranks, [string[]]$ExtraArgs, [string[]]$CommonArgs) {
    $logPath = Join-Path $WorkDir "$StageName.log"
    $allArgs = @("-n", "$Ranks", "`"$ExePath`"") + $CommonArgs + $ExtraArgs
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
    Copy-Item $SrcLog (Join-Path $ResultsDir $DestName) -Force
}

function Delete-WorkingMemory() {
    $dst = Join-Path $WorkDir "output_rank0"
    foreach ($f in @("ai_qtable.csv","ai_param_table.csv","ai_combo_table.csv","ai_run_history.csv")) {
        Remove-Item (Join-Path $dst $f) -Force -ErrorAction SilentlyContinue
    }
}

# ---- A: legacy baseline (16pu, migration-mode=legacy) ----
$rA = Run-Stage "A_legacy" 16 ($baselinePhases + @("--migration-mode","legacy")) $baseArgs16
Copy-ToResults $rA.Log "migration_legacy_baseline.txt"

# ---- B: instrumented legacy repeat (16pu, migration-mode=legacy, second sample) ----
$rB = Run-Stage "B_legacy_repeat" 16 ($baselinePhases + @("--migration-mode","legacy")) $baseArgs16
Copy-ToResults $rB.Log "migration_legacy_instrumented.txt"

# ---- C/D/E: improved x3 (16pu, migration-mode=improved) ----
$improvedResults = @()
for ($i = 1; $i -le 3; $i++) {
    $r = Run-Stage "CDE_improved_$i" 16 ($baselinePhases + @("--migration-mode","improved")) $baseArgs16
    Copy-ToResults $r.Log "migration_improved_$i.txt"
    $improvedResults += $r
}

# ---- F: 8-PU regression (improved mode) ----
$rF = Run-Stage "F_8pu_regression" 8 ($baselinePhases + @("--migration-mode","improved")) $baseArgs8
Copy-ToResults $rF.Log "migration_8pu_regression.txt"

# ---- G: AI compatibility regression (16pu, improved + full AI stack, cold memory) ----
Delete-WorkingMemory
$rG = Run-Stage "G_ai_regression" 16 ($aiPhases + @("--migration-mode","improved","--reset-ai-memory","--reset-ai-param-memory","--reset-ai-combo-memory")) $baseArgs16
Copy-ToResults $rG.Log "migration_ai_regression.txt"

Add-Content $statusFile "ALL STAGES DONE $(Get-Date -Format o)"
Add-Content $statusFile ("SUMMARY A={0} B={1} C={2} D={3} E={4} F={5} G={6}" -f `
    $rA.Completed, $rB.Completed, $improvedResults[0].Completed, $improvedResults[1].Completed, $improvedResults[2].Completed, $rF.Completed, $rG.Completed)
"DONE" | Out-File -FilePath (Join-Path $ResultsDir "DONE.txt") -Encoding utf8
