$ErrorActionPreference = "Stop"

$projectRoot = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $projectRoot "ConsoleApplication1\x64\Release\ConsoleApplication1.exe"
$outputFile = Join-Path $PSScriptRoot "demo_output.txt"

if (-not (Test-Path $exe)) {
    throw "Release executable not found: $exe"
}

Set-Location $PSScriptRoot

$env:OMP_NUM_THREADS = "4"
$env:OMP_DYNAMIC = "FALSE"
$env:OMP_PROC_BIND = "TRUE"

Write-Host "Starting project demo..."

& mpiexec -n 4 $exe `
    --fixed-domains 64 `
    --workload debug `
    --particles 5000 `
    --steps 100 `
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
    2>&1 | Tee-Object -FilePath $outputFile

$exitCode = $LASTEXITCODE

Write-Host ""
Write-Host "Demo finished."
Write-Host "Exit code: $exitCode"
Write-Host "Output: $outputFile"

if ($exitCode -ne 0) {
    throw "Demo failed."
}
