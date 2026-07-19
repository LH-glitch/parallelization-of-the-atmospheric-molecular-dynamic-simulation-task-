# ============================================================================
# run_ghost_comm_benchmark.ps1 -- before/after validation matrix for the
# ghost-exchange communication improvement (static peer-set discovery,
# reused from the migration task). Official configuration: 16 MPI PUs x 1
# OpenMP thread, --fixed-domains 513, heavy workload, seed 42,
# --migration-mode improved (current best state), AI phases off for the
# primary comparison plus one 8PU regression check.
# ============================================================================
param(
    [string]$ExePath = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe",
    [string]$MpiExec = "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe",
    [string]$ResultsDir = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\runtime_breakdown_results",
    [string]$WorkRoot = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release",
    [int]$TimeoutMinutes = 20
)

$ErrorActionPreference = "Continue"
$env:OMP_DYNAMIC = "FALSE"
$env:OMP_PROC_BIND = "TRUE"

$WorkDir = Join-Path $WorkRoot "bench_ghost_comm_513"
New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
New-Item -ItemType Directory -Force -Path $ResultsDir | Out-Null

$statusFile = Join-Path $ResultsDir "status_ghostcomm.txt"
"START $(Get-Date -Format o)" | Out-File -FilePath $statusFile -Encoding utf8

$args16 = @("--fixed-domains", 513, "--workload", "heavy", "--seed", 42, "--determinism-check", "--summary-only", "--threads", 1)
$args8  = @("--fixed-domains", 513, "--workload", "heavy", "--seed", 42, "--determinism-check", "--summary-only", "--threads", 2)
$phases = @("--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14","--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32","--phase35","--migration-mode","improved")

function Run-Stage([string]$StageName, [int]$Ranks, [string[]]$CommonArgs, [string]$GhostMode) {
    $logPath = Join-Path $WorkDir "$StageName.log"
    $allArgs = @("-n", "$Ranks", "`"$ExePath`"") + $CommonArgs + $phases + @("--ghost-comm-mode", $GhostMode)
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

# A: legacy baseline (16pu)
$rA = Run-Stage "A_legacy" 16 $args16 "legacy"
Copy-ToResults $rA.Log "ghostcomm_legacy_baseline.txt"

# B/C/D: improved x3 (16pu)
$improved = @()
for ($i = 1; $i -le 3; $i++) {
    $r = Run-Stage "BCD_improved_$i" 16 $args16 "improved"
    Copy-ToResults $r.Log "ghostcomm_improved_$i.txt"
    $improved += $r
}

# E: 8pu regression (legacy vs improved)
$rE_legacy = Run-Stage "E_8pu_legacy" 8 $args8 "legacy"
Copy-ToResults $rE_legacy.Log "ghostcomm_8pu_legacy.txt"
$rE_improved = Run-Stage "E_8pu_improved" 8 $args8 "improved"
Copy-ToResults $rE_improved.Log "ghostcomm_8pu_improved.txt"

Add-Content $statusFile "ALL STAGES DONE $(Get-Date -Format o)"
Add-Content $statusFile ("SUMMARY A={0} B={1} C={2} D={3} E_legacy={4} E_improved={5}" -f `
    $rA.Completed, $improved[0].Completed, $improved[1].Completed, $improved[2].Completed, $rE_legacy.Completed, $rE_improved.Completed)
"DONE" | Out-File -FilePath (Join-Path $ResultsDir "DONE_ghostcomm.txt") -Encoding utf8
