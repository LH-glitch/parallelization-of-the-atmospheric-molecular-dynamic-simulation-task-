$ErrorActionPreference = "Stop"

$projectRoot = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $projectRoot "ConsoleApplication1\x64\Release\ConsoleApplication1.exe"

$baselineOutput = Join-Path $PSScriptRoot "normal_run_output.txt"
$optimizedOutput = Join-Path $PSScriptRoot "optimized_ai_run_output.txt"
$summaryOutput = Join-Path $PSScriptRoot "comparison_summary.txt"

if (-not (Test-Path $exe)) {
    throw "Release executable not found: $exe"
}

Set-Location $PSScriptRoot

$env:OMP_NUM_THREADS = "4"
$env:OMP_DYNAMIC = "FALSE"
$env:OMP_PROC_BIND = "TRUE"

function Get-SimulationTime {
    param([string]$FilePath)

    $match = Get-Content $FilePath |
        Select-String -Pattern "^simulation_s=([0-9.]+)$" |
        Select-Object -Last 1

    if ($match -and $match.Line -match "^simulation_s=([0-9.]+)$") {
        return [double]$Matches[1]
    }

    return 0.0
}

Write-Host ""
Write-Host "========================================================"
Write-Host "RUN 1: NORMAL BASELINE"
Write-Host "No optimization phases and no AI"
Write-Host "4 MPI PUs x 4 OpenMP threads"
Write-Host "20,000 particles x 500 steps"
Write-Host "========================================================"

$baselineTimer = [System.Diagnostics.Stopwatch]::StartNew()

& mpiexec -n 4 $exe `
    --fixed-domains 128 `
    --workload debug `
    --particles 20000 `
    --steps 500 `
    --threads 4 `
    --seed 42 `
    --determinism-check `
    --summary-only `
    2>&1 | Tee-Object -FilePath $baselineOutput

$baselineExit = $LASTEXITCODE
$baselineTimer.Stop()

if ($baselineExit -ne 0) {
    throw "Normal baseline run failed with exit code $baselineExit."
}

Write-Host ""
Write-Host "========================================================"
Write-Host "RUN 2: OPTIMIZED WITH AI"
Write-Host "All validated solutions and RuntimeAIManager enabled"
Write-Host "4 MPI PUs x 4 OpenMP threads"
Write-Host "20,000 particles x 500 steps"
Write-Host "========================================================"

$optimizedTimer = [System.Diagnostics.Stopwatch]::StartNew()

& mpiexec -n 4 $exe `
    --fixed-domains 128 `
    --workload debug `
    --particles 20000 `
    --steps 500 `
    --threads 4 `
    --seed 42 `
    --determinism-check `
    --summary-only `
    --phase6b `
    --phase7 `
    --phase8 `
    --phase9 `
    --phase10 `
    --phase11 `
    --phase12 `
    --phase13 `
    --phase14 `
    --phase16 `
    --phase17 `
    --phase18 `
    --phase23 `
    --phase29 `
    --phase30 `
    --phase31 `
    --phase31b `
    --phase32 `
    --phase35 `
    --phase33 `
    --phase34 `
    --phase36 `
    --phase37 `
    --ai-memory `
    --ai-param-memory `
    --ai-combo-memory `
    --reset-ai-memory `
    --reset-ai-param-memory `
    --reset-ai-combo-memory `
    --migration-mode improved `
    --ghost-comm-mode improved `
    2>&1 | Tee-Object -FilePath $optimizedOutput

$optimizedExit = $LASTEXITCODE
$optimizedTimer.Stop()

if ($optimizedExit -ne 0) {
    throw "Optimized AI run failed with exit code $optimizedExit."
}

$baselineWall = $baselineTimer.Elapsed.TotalSeconds
$optimizedWall = $optimizedTimer.Elapsed.TotalSeconds

$baselineSimulation = Get-SimulationTime $baselineOutput
$optimizedSimulation = Get-SimulationTime $optimizedOutput

$wallDifference = $baselineWall - $optimizedWall
$simulationDifference = $baselineSimulation - $optimizedSimulation

$wallPercent = 0.0
$simulationPercent = 0.0

if ($baselineWall -gt 0) {
    $wallPercent = 100.0 * $wallDifference / $baselineWall
}

if ($baselineSimulation -gt 0) {
    $simulationPercent =
        100.0 * $simulationDifference / $baselineSimulation
}

$result =
@(
    "SELF-OPTIMIZING DISTRIBUTED SIMULATION PLATFORM",
    "NORMAL VS OPTIMIZED AI DEMO",
    "",
    "Configuration:",
    "MPI processes=4",
    "OpenMP threads per process=4",
    "Total software threads=16",
    "Particles=20000",
    "Steps=500",
    "Fixed domains=128",
    "Seed=42",
    "",
    "Normal baseline wall-clock_s=$([math]::Round($baselineWall, 3))",
    "Optimized AI wall-clock_s=$([math]::Round($optimizedWall, 3))",
    "Wall-clock difference_s=$([math]::Round($wallDifference, 3))",
    "Wall-clock improvement_percent=$([math]::Round($wallPercent, 2))",
    "",
    "Normal baseline simulation_s=$([math]::Round($baselineSimulation, 3))",
    "Optimized AI simulation_s=$([math]::Round($optimizedSimulation, 3))",
    "Simulation difference_s=$([math]::Round($simulationDifference, 3))",
    "Simulation improvement_percent=$([math]::Round($simulationPercent, 2))",
    "",
    "Positive improvement means optimized AI was faster.",
    "Negative improvement means optimized AI was slower in this short demo.",
    "",
    "Normal exit_code=$baselineExit",
    "Optimized exit_code=$optimizedExit"
)

$result | Set-Content $summaryOutput -Encoding UTF8

Write-Host ""
Write-Host "========================================================"
Write-Host "COMPARISON RESULT"
Write-Host "========================================================"
$result | ForEach-Object { Write-Host $_ }

Write-Host ""
Write-Host "Saved files:"
Write-Host $baselineOutput
Write-Host $optimizedOutput
Write-Host $summaryOutput
