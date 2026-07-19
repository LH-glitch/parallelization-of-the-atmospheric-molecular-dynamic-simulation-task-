# ============================================================================
# run_hybrid_thread_matrix.ps1 -- Task 6 final submission: fixed-total-thread
# hybrid MPI x OpenMP sweep (2PUx8T, 4PUx4T, 8PUx2T), IDENTICAL phase
# configuration to the Task 5 hw_sw_scaling matrix (full AI stack,
# migration-mode improved, ghost-comm-mode improved), so the final scaling
# table's rows are directly comparable and not silently mixed run types.
# 16PUx1T reuses the already-completed hw_sw_scaling_results/hwsw_scaling_16pu.txt.
# ============================================================================
param(
    [string]$ExePath = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe",
    [string]$MpiExec = "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe",
    [string]$ResultsDir = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\hybrid_thread_matrix_results",
    [string]$WorkRoot = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release",
    [int]$TimeoutMinutes = 25
)

$ErrorActionPreference = "Continue"
$env:OMP_DYNAMIC = "FALSE"
$env:OMP_PROC_BIND = "TRUE"

$WorkDir = Join-Path $WorkRoot "bench_hybrid_thread_matrix"
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
New-Item -ItemType Directory -Force -Path $ResultsDir | Out-Null

$statusFile = Join-Path $ResultsDir "status.txt"
"START $(Get-Date -Format o)" | Out-File -FilePath $statusFile -Encoding utf8

$commonArgs = @("--fixed-domains", 513, "--workload", "heavy", "--seed", 42, "--determinism-check", "--summary-only")
$phases = @("--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14","--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32","--phase35","--migration-mode","improved","--ghost-comm-mode","improved")
$aiPhases = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory","--reset-ai-memory","--reset-ai-param-memory","--reset-ai-combo-memory") + $phases

function Run-Stage([string]$StageName, [int]$Ranks, [int]$Threads) {
    $logPath = Join-Path $WorkDir "$StageName.log"
    $allArgs = @("-n", "$Ranks", "`"$ExePath`"") + $commonArgs + @("--threads", $Threads) + $aiPhases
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
        Add-Content $statusFile "STAGE $StageName TIMEOUT -- killing"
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
    return @{ Log = $logPath; ExitCode = $exitCode; Completed = $completed }
}
function Copy-ToResults([string]$SrcLog, [string]$DestName) {
    Copy-Item $SrcLog (Join-Path $ResultsDir $DestName) -Force
}

$r1 = Run-Stage "PU2_T8" 2 8
Copy-ToResults $r1.Log "hybrid_2pu_8t.txt"
$r2 = Run-Stage "PU4_T4" 4 4
Copy-ToResults $r2.Log "hybrid_4pu_4t.txt"
$r3 = Run-Stage "PU8_T2" 8 2
Copy-ToResults $r3.Log "hybrid_8pu_2t.txt"

Add-Content $statusFile "ALL STAGES DONE $(Get-Date -Format o)"
Add-Content $statusFile ("SUMMARY 2pu8t={0} 4pu4t={1} 8pu2t={2}" -f $r1.Completed, $r2.Completed, $r3.Completed)
"DONE" | Out-File -FilePath (Join-Path $ResultsDir "DONE.txt") -Encoding utf8
