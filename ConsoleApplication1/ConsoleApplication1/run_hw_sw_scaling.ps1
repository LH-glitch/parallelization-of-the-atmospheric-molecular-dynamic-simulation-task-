# ============================================================================
# run_hw_sw_scaling.ps1 -- Task 5: hardware-saturation-vs-software-bottleneck
# scaling study: 2, 4, 8, 16 MPI PUs x 1 OpenMP thread, same official config as
# Tasks 2-4 (fixed 513 domains, heavy workload, seed 42, full phase set incl.
# AI stack, migration-mode/ghost-comm-mode improved -- current best state).
# Captures the new [CPU_UTILIZATION] / [GHOST_WAIT_BREAKDOWN] /
# [LOAD_IMBALANCE_DETAIL] blocks plus all pre-existing diagnostics. Also
# samples system-wide typeperf OS counters (CPU%, memory, page faults,
# context switches) in parallel with each stage as a practical, non-admin
# corroborating signal for hardware saturation (Objective 5/6).
# ============================================================================
param(
    [string]$ExePath = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe",
    [string]$MpiExec = "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe",
    [string]$ResultsDir = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\hw_sw_scaling_results",
    [string]$WorkRoot = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release",
    [int]$TimeoutMinutes = 25
)

$ErrorActionPreference = "Continue"
$env:OMP_DYNAMIC = "FALSE"
$env:OMP_PROC_BIND = "TRUE"

$WorkDir = Join-Path $WorkRoot "bench_hw_sw_scaling"
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
New-Item -ItemType Directory -Force -Path $ResultsDir | Out-Null

$statusFile = Join-Path $ResultsDir "status.txt"
"START $(Get-Date -Format o)" | Out-File -FilePath $statusFile -Encoding utf8

$commonArgs = @("--fixed-domains", 513, "--workload", "heavy", "--seed", 42, "--determinism-check", "--summary-only", "--threads", 1)
$phases = @("--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14","--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32","--phase35","--migration-mode","improved","--ghost-comm-mode","improved")
$aiPhases = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory","--reset-ai-memory","--reset-ai-param-memory","--reset-ai-combo-memory") + $phases

function Start-TyperfCapture([string]$OutCsv) {
    $counters = @(
        "\Processor(_Total)\% Processor Time",
        "\Memory\Available MBytes",
        "\Memory\Pages/sec",
        "\System\Context Switches/sec",
        "\System\Processor Queue Length"
    )
    $counterArg = ($counters -join " ")
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = "typeperf.exe"
    $psi.Arguments = "$counterArg -si 2 -o `"$OutCsv`""
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    return [System.Diagnostics.Process]::Start($psi)
}

function Run-Stage([string]$StageName, [int]$Ranks) {
    $logPath = Join-Path $WorkDir "$StageName.log"
    $perfCsv = Join-Path $WorkDir "$StageName.typeperf.csv"
    $allArgs = @("-n", "$Ranks", "`"$ExePath`"") + $commonArgs + $aiPhases
    $argLine = $allArgs -join " "
    Add-Content $statusFile "STAGE $StageName START $(Get-Date -Format o)"
    Add-Content $statusFile "CMD mpiexec $argLine"

    $perfProc = Start-TyperfCapture $perfCsv
    Start-Sleep -Milliseconds 500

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

    try { $perfProc.Kill() } catch {}
    Start-Sleep -Milliseconds 500

    $stdout = ""; $stderr = ""
    try { $stdout = $stdoutTask.Result } catch {}
    try { $stderr = $stderrTask.Result } catch {}
    ($stdout + "`n" + $stderr) | Out-File -FilePath $logPath -Encoding utf8
    $exitCode = -1
    try { $exitCode = $proc.ExitCode } catch {}
    Add-Content $statusFile "STAGE $StageName END $(Get-Date -Format o) elapsed_s=$($sw.Elapsed.TotalSeconds) exit=$exitCode completed=$completed"
    return @{ Log = $logPath; ExitCode = $exitCode; Completed = $completed; PerfCsv = $perfCsv }
}
function Copy-ToResults([string]$SrcLog, [string]$DestName) {
    Copy-Item $SrcLog (Join-Path $ResultsDir $DestName) -Force
}

$r2  = Run-Stage "PU2"  2
Copy-ToResults $r2.Log "hwsw_scaling_2pu.txt"
Copy-ToResults $r2.PerfCsv "hwsw_scaling_2pu.typeperf.csv"
$r4  = Run-Stage "PU4"  4
Copy-ToResults $r4.Log "hwsw_scaling_4pu.txt"
Copy-ToResults $r4.PerfCsv "hwsw_scaling_4pu.typeperf.csv"
$r8  = Run-Stage "PU8"  8
Copy-ToResults $r8.Log "hwsw_scaling_8pu.txt"
Copy-ToResults $r8.PerfCsv "hwsw_scaling_8pu.typeperf.csv"
$r16 = Run-Stage "PU16" 16
Copy-ToResults $r16.Log "hwsw_scaling_16pu.txt"
Copy-ToResults $r16.PerfCsv "hwsw_scaling_16pu.typeperf.csv"

Add-Content $statusFile "ALL STAGES DONE $(Get-Date -Format o)"
Add-Content $statusFile ("SUMMARY 2pu={0} 4pu={1} 8pu={2} 16pu={3}" -f $r2.Completed, $r4.Completed, $r8.Completed, $r16.Completed)
"DONE" | Out-File -FilePath (Join-Path $ResultsDir "DONE.txt") -Encoding utf8
