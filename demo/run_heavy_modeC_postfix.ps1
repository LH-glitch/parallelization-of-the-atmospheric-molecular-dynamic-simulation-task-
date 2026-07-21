# Task 8: re-run Mode C (cold/learned/frozen x3) with the combo-mask-seeding
# fix applied, for direct before/after comparison against
# heavy_3mode_diagnosis's pre-fix modeC_*.txt files. Same methodology
# (identical config, identical frozen-snapshot restore-before-every-rep
# discipline) as run_heavy_3mode_diagnosis.ps1.
$ErrorActionPreference = "Stop"

$projectRoot = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $projectRoot "ConsoleApplication1\x64\Release\ConsoleApplication1.exe"
$workDir = Join-Path $projectRoot "ConsoleApplication1\x64\Release"
$resultsDir = Join-Path $PSScriptRoot "heavy_3mode_diagnosis"
$postfixDir = Join-Path $resultsDir "postfix"

New-Item -ItemType Directory -Force -Path $postfixDir | Out-Null
Set-Location $workDir
$env:OMP_NUM_THREADS = "4"; $env:OMP_DYNAMIC = "FALSE"; $env:OMP_PROC_BIND = "TRUE"

$statusFile = Join-Path $postfixDir "status.txt"
"START $(Get-Date -Format o)" | Out-File -FilePath $statusFile -Encoding utf8

$common = @("--fixed-domains","512","--workload","heavy","--threads","4","--seed","42","--determinism-check","--summary-only")
$modeBFlags = @(
    "--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14",
    "--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32",
    "--phase35","--migration-mode","improved","--ghost-comm-mode","improved"
)
$modeCAiFlags = @("--phase33","--phase34","--phase36","--phase37","--ai-memory","--ai-param-memory","--ai-combo-memory")
$resetFlags   = @("--reset-ai-memory","--reset-ai-param-memory","--reset-ai-combo-memory")
$memFiles = @("ai_qtable.csv", "ai_param_table.csv", "ai_combo_table.csv")
$snapshotDir = Join-Path $postfixDir "frozen_snapshot"

function Run-One([string]$Label, [string[]]$ExtraArgs, [string]$OutName) {
    $outPath = Join-Path $postfixDir $OutName
    $argLine = (@("-n", "4", "`"$exe`"") + $common + $ExtraArgs) -join " "
    Add-Content $statusFile "STAGE $Label START $(Get-Date -Format o)"
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = "mpiexec"; $psi.Arguments = $argLine; $psi.WorkingDirectory = $workDir
    $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.UseShellExecute = $false
    $proc = [System.Diagnostics.Process]::Start($psi)
    $stdoutTask = $proc.StandardOutput.ReadToEndAsync()
    $stderrTask = $proc.StandardError.ReadToEndAsync()
    $completed = $proc.WaitForExit(25 * 60 * 1000)
    if (-not $completed) { try { & taskkill /PID $proc.Id /T /F 2>&1 | Out-Null } catch {}; Start-Sleep -Seconds 2 }
    $sw.Stop()
    $stdout = ""; $stderr = ""
    try { $stdout = $stdoutTask.Result } catch {}
    try { $stderr = $stderrTask.Result } catch {}
    ($stdout + "`n" + $stderr) | Out-File -FilePath $outPath -Encoding utf8
    $wallClockS = $sw.Elapsed.TotalSeconds
    Add-Content $statusFile "STAGE $Label END $(Get-Date -Format o) wall_clock_s=$wallClockS completed=$completed"
    "$Label wall_clock_s=$wallClockS" | Add-Content (Join-Path $postfixDir "wallclock_times.txt")
}

Run-One "ModeC_cold_postfix" ($modeBFlags + $modeCAiFlags + $resetFlags) "modeC_cold_postfix.txt"
Run-One "ModeC_learned_postfix" ($modeBFlags + $modeCAiFlags) "modeC_learned_postfix.txt"

New-Item -ItemType Directory -Force -Path $snapshotDir | Out-Null
foreach ($f in $memFiles) {
    $src = Join-Path $workDir $f
    if (Test-Path $src) { Copy-Item $src (Join-Path $snapshotDir $f) -Force }
}

for ($i = 1; $i -le 3; $i++) {
    foreach ($f in $memFiles) {
        $snap = Join-Path $snapshotDir $f
        if (Test-Path $snap) { Copy-Item $snap (Join-Path $workDir $f) -Force }
    }
    Run-One "ModeC_frozen_postfix_rep$i" ($modeBFlags + $modeCAiFlags) "modeC_frozen_postfix_rep$i.txt"
}
foreach ($f in $memFiles) {
    $snap = Join-Path $snapshotDir $f
    if (Test-Path $snap) { Copy-Item $snap (Join-Path $workDir $f) -Force }
}

Add-Content $statusFile "ALL STAGES DONE $(Get-Date -Format o)"
"DONE" | Out-File -FilePath (Join-Path $postfixDir "DONE.txt") -Encoding utf8
