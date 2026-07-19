# ============================================================================
# controlled_benchmark.ps1 -- Section 11: scientifically controlled
# fixed-domain benchmark orchestration.
#
# For EACH fixed domain count in -DomainCounts, runs the 6-stage sequence:
#   1. baseline   -- optimization phases (8-27 etc.) available, AI phases OFF
#   2. ai_cold    -- AI phases ON, AI memory reset (cold/empty start)
#   3. ai_learned -- AI phases ON, AI memory continues from ai_cold's save
#   4-6. frozen_repeat_{1,2,3} -- AI phases ON, memory FROZEN at exactly what
#        ai_learned produced (each repeat restores the same snapshot before
#        running, undoing whatever the PREVIOUS repeat's own save wrote --
#        otherwise repeat 2 would silently learn from repeat 1's save and the
#        three runs would not be a genuine repeatability test).
#
# AI memory isolation (Section 11: "do not mix memory learned with 256
# domains into the 513-domain tests"): the exe creates output_rankN/ (and
# therefore ai_qtable.csv/ai_param_table.csv/ai_combo_table.csv) relative to
# its CURRENT WORKING DIRECTORY, which is not itself a CLI-configurable path.
# This script gives each domain count its OWN working directory
# (.\bench_<N>domains\) and always launches mpiexec from inside it, so the
# two domain counts' AI memory can never cross-contaminate.
#
# Usage:
#   powershell -File controlled_benchmark.ps1 `
#       -ExePath ..\x64\Release\ConsoleApplication1.exe `
#       -DomainCounts 256,513 `
#       -Pus 8 -ThreadsPerRank 2 -Workload heavy -Particles 50000 -Steps 1000 -Seed 42
#
# Each stage's full stdout/stderr is saved to
# bench_<N>domains\logs\<stage>.log -- these are exactly the files
# controlled_comparison_validation.ps1 and repeatability comparisons consume.
# ============================================================================

param(
    [string]$ExePath = "..\x64\Release\ConsoleApplication1.exe",
    [string]$MpiExec = "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe",
    [int[]]$DomainCounts = @(256, 513),
    [int]$Pus = 8,
    [int]$ThreadsPerRank = 2,
    [string]$Workload = "heavy",
    [int]$Particles = 50000,
    [int]$Steps = 1000,
    [int]$Seed = 42,
    [switch]$WhatIf   # print the commands that would run without executing them
)

$ErrorActionPreference = "Stop"
$ExePath = (Resolve-Path $ExePath).Path

function Invoke-Run([string]$WorkDir, [string]$StageName, [string[]]$ExtraArgs) {
    New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null
    New-Item -ItemType Directory -Force -Path (Join-Path $WorkDir "logs") | Out-Null
    # Absolute path, resolved BEFORE Push-Location -- $WorkDir may be relative
    # to the CALLER's directory, but the redirect below happens AFTER
    # Push-Location has already moved into $WorkDir, so a still-relative
    # $logPath would resolve a second time relative to $WorkDir itself
    # (producing WorkDir\WorkDir\logs\...).
    $logPath = (Resolve-Path (Join-Path $WorkDir "logs")).Path + "\$StageName.log"

    $commonArgs = @(
        "--workload", $Workload,
        "--threads", $ThreadsPerRank,
        "--seed", $Seed
    )
    $allArgs = $commonArgs + $ExtraArgs

    Write-Host "[$StageName] $MpiExec -n $Pus $ExePath $($allArgs -join ' ')"
    if ($WhatIf) { return }

    Push-Location $WorkDir
    try {
        # *> redirect alone leaves the log in whatever encoding the console
        # stream defaults to (UTF-16LE on Windows PowerShell 5.1 in some
        # configurations), which plain-text tools other than PowerShell
        # itself cannot read correctly. Force UTF-8 explicitly so the log is
        # a normal text file for grep/comparison tooling either way.
        & $MpiExec -n $Pus $ExePath @allArgs *>&1 | Out-File -FilePath $logPath -Encoding utf8
        $exitCode = $LASTEXITCODE
    } finally {
        Pop-Location
    }
    if ($exitCode -ne 0) {
        Write-Warning "[$StageName] exited with code $exitCode -- see $logPath"
    }
    return $logPath
}

function Copy-AiMemorySnapshot([string]$WorkDir, [string]$SnapshotDir) {
    New-Item -ItemType Directory -Force -Path $SnapshotDir | Out-Null
    foreach ($f in @("ai_qtable.csv", "ai_param_table.csv", "ai_combo_table.csv", "ai_run_history.csv")) {
        $src = Join-Path $WorkDir "output_rank0\$f"
        if (Test-Path $src) { Copy-Item $src (Join-Path $SnapshotDir $f) -Force }
    }
}

function Restore-AiMemorySnapshot([string]$WorkDir, [string]$SnapshotDir) {
    foreach ($f in @("ai_qtable.csv", "ai_param_table.csv", "ai_combo_table.csv", "ai_run_history.csv")) {
        $src = Join-Path $SnapshotDir $f
        if (Test-Path $src) {
            New-Item -ItemType Directory -Force -Path (Join-Path $WorkDir "output_rank0") | Out-Null
            Copy-Item $src (Join-Path $WorkDir "output_rank0\$f") -Force
        }
    }
}

$aiPhaseArgs   = @("--phase33", "--phase34", "--phase36", "--phase37", "--phase10",
                   "--phase12", "--phase13", "--phase14", "--phase16", "--phase17", "--phase18",
                   "--ai-memory", "--ai-param-memory", "--ai-combo-memory")
$optPhaseArgs  = @("--phase6b", "--phase7", "--phase8", "--phase9", "--phase11",
                   "--phase12", "--phase13", "--phase14", "--phase23")

$results = @()

foreach ($N in $DomainCounts) {
    $workDir = ".\bench_$($N)domains"
    Write-Host ""
    Write-Host "==================== Domain count: $N ====================" -ForegroundColor Cyan
    New-Item -ItemType Directory -Force -Path $workDir | Out-Null

    $fixedArgs = @("--fixed-domains", $N)

    # 1. Baseline: optimization phases available, AI phases off.
    $baselineLog = Invoke-Run $workDir "01_baseline" ($fixedArgs + $optPhaseArgs)
    $results += [pscustomobject]@{ Domains=$N; Stage="baseline"; Log=$baselineLog }

    # 2. AI cold: reset AI memory, then run with AI phases on.
    $aiColdArgs = $fixedArgs + $aiPhaseArgs + @("--reset-ai-memory", "--reset-ai-param-memory", "--reset-ai-combo-memory")
    $coldLog = Invoke-Run $workDir "02_ai_cold" $aiColdArgs
    $results += [pscustomobject]@{ Domains=$N; Stage="ai_cold"; Log=$coldLog }

    # 3. AI learned: same as cold, but WITHOUT the reset flags, so it continues
    #    from whatever ai_cold just saved.
    $learnedLog = Invoke-Run $workDir "03_ai_learned" ($fixedArgs + $aiPhaseArgs)
    $results += [pscustomobject]@{ Domains=$N; Stage="ai_learned"; Log=$learnedLog }

    # Snapshot the memory ai_learned produced -- this exact snapshot is
    # restored before EACH frozen repeat below.
    $snapshotDir = Join-Path $workDir "frozen_snapshot"
    if (-not $WhatIf) { Copy-AiMemorySnapshot $workDir $snapshotDir }

    # 4-6. Frozen repeats: restore the SAME snapshot before each run so no
    # repeat can learn from a previous repeat's save.
    for ($i = 1; $i -le 3; $i++) {
        if (-not $WhatIf) { Restore-AiMemorySnapshot $workDir $snapshotDir }
        $repLog = Invoke-Run $workDir "0$($i+3)_frozen_repeat_$i" ($fixedArgs + $aiPhaseArgs)
        $results += [pscustomobject]@{ Domains=$N; Stage="frozen_repeat_$i"; Log=$repLog }
    }
}

Write-Host ""
Write-Host "==================== Summary ====================" -ForegroundColor Cyan
$results | Format-Table -AutoSize

Write-Host ""
Write-Host "Next steps:"
Write-Host "  Compare baseline vs ai_learned (same domain count):"
Write-Host "    powershell -File controlled_comparison_validation.ps1 -RunA bench_<N>domains\logs\01_baseline.log -RunB bench_<N>domains\logs\03_ai_learned.log"
Write-Host "  Compare the three frozen repeats pairwise for repeatability (Section 13):"
Write-Host "    powershell -File controlled_comparison_validation.ps1 -RunA bench_<N>domains\logs\04_frozen_repeat_1.log -RunB bench_<N>domains\logs\05_frozen_repeat_2.log"
