# ============================================================================
# run_ai_overhead_scaling.ps1 -- AI overhead scaling study: 2, 4, 8, 16 MPI
# PUs x 1 OpenMP thread, fixed 513 domains, heavy workload, seed 42, full AI
# stack ON (Phase 33/34/36/37 + memory), migration-mode/ghost-comm-mode
# improved (current best state).
# ============================================================================
param(
    [string]$ExePath = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe",
    [string]$MpiExec = "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe",
    [string]$ResultsDir = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ai_overhead_results",
    [string]$WorkRoot = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release",
    [int]$TimeoutMinutes = 25
)

$ErrorActionPreference = "Continue"
$env:OMP_DYNAMIC = "FALSE"
$env:OMP_PROC_BIND = "TRUE"

$WorkDir = Join-Path $WorkRoot "bench_ai_overhead"
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
New-Item -ItemType Directory -Force -Path $ResultsDir | Out-Null

$statusFile = Join-Path $ResultsDir "status.txt"
"START $(Get-Date -Format o)" | Out-File -FilePath $statusFile -Encoding utf8

$commonArgs = @("--fixed-domains", 513, "--workload", "heavy", "--seed", 42, "--determinism-check", "--summary-only", "--threads", 1)
$phases = @("--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14","--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32","--phase35","--migration-mode","improved","--ghost-comm-mode","improved")
$aiPhases = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory","--reset-ai-memory","--reset-ai-param-memory","--reset-ai-combo-memory") + $phases

function Run-Stage([string]$StageName, [int]$Ranks) {
    $logPath = Join-Path $WorkDir "$StageName.log"
    $allArgs = @("-n", "$Ranks", "`"$ExePath`"") + $commonArgs + $aiPhases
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

$r2  = Run-Stage "PU2"  2
Copy-ToResults $r2.Log "ai_scaling_2pu.txt"
$r4  = Run-Stage "PU4"  4
Copy-ToResults $r4.Log "ai_scaling_4pu.txt"
$r8  = Run-Stage "PU8"  8
Copy-ToResults $r8.Log "ai_scaling_8pu.txt"
$r16 = Run-Stage "PU16" 16
Copy-ToResults $r16.Log "ai_scaling_16pu.txt"

Add-Content $statusFile "ALL STAGES DONE $(Get-Date -Format o)"
Add-Content $statusFile ("SUMMARY 2pu={0} 4pu={1} 8pu={2} 16pu={3}" -f $r2.Completed, $r4.Completed, $r8.Completed, $r16.Completed)
"DONE" | Out-File -FilePath (Join-Path $ResultsDir "DONE.txt") -Encoding utf8
