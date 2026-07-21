# ============================================================================
# check_requirements.ps1 -- verify this machine can run the reproducibility
# package before attempting any benchmark. Repo-root-relative, no absolute
# user-specific paths.
# ============================================================================
. (Join-Path $PSScriptRoot "_common.ps1")

$root = Get-RepoRoot
$exe  = Get-ReleaseExePath
$allOk = $true

Write-Host "========================================================"
Write-Host "REQUIREMENTS CHECK"
Write-Host "========================================================"

if (Test-Path $exe) {
    Write-Host "[OK]   Release executable found: $exe"
    Write-Host "       SHA-256: $(Get-ExeSha256 $exe)"
} else {
    Write-Host "[FAIL] Release executable NOT found at: $exe"
    Write-Host "       Build the project in Visual Studio (Release|x64) first."
    $allOk = $false
}

$mpiPath = Get-MpiexecPath
if ($mpiPath) {
    Write-Host "[OK]   mpiexec found: $mpiPath"
    try {
        $verOut = & mpiexec -help 2>&1 | Select-Object -First 1
        Write-Host "       $verOut"
    } catch {}
} else {
    Write-Host "[FAIL] mpiexec not found on PATH."
    Write-Host "       Install Microsoft MPI (msmpisetup.exe) and msmpisdk.msi."
    $allOk = $false
}

$msmpiKey = "HKLM:\SOFTWARE\Microsoft\MPI"
if (Test-Path $msmpiKey) {
    $mpiVer = (Get-ItemProperty -Path $msmpiKey -ErrorAction SilentlyContinue).Version
    Write-Host "[OK]   Microsoft MPI registry entry found. Version: $mpiVer"
} else {
    Write-Host "[WARN] Microsoft MPI registry key not found at $msmpiKey"
    Write-Host "       mpiexec may still work if MS-MPI was installed differently."
}

$cpu = Get-CimInstance -ClassName Win32_Processor | Select-Object -First 1
Write-Host "[INFO] Physical cores:     $($cpu.NumberOfCores)"
Write-Host "[INFO] Logical processors: $($cpu.NumberOfLogicalProcessors)"

$mem = Get-CimInstance -ClassName Win32_ComputerSystem
$ramGb = [math]::Round($mem.TotalPhysicalMemory / 1GB, 2)
Write-Host "[INFO] Total RAM: $ramGb GB"
if ($ramGb -lt 4) {
    Write-Host "[WARN] Less than 4 GB RAM detected -- heavy workloads may be slow or fail."
}

$testDir = Join-Path $root "reproducibility\_writetest"
try {
    New-Item -ItemType Directory -Force -Path $testDir | Out-Null
    "test" | Set-Content (Join-Path $testDir "probe.txt") -Encoding utf8
    Remove-Item -Recurse -Force $testDir
    Write-Host "[OK]   Output directory is writable: $root\reproducibility"
} catch {
    Write-Host "[FAIL] Cannot write to $root\reproducibility : $_"
    $allOk = $false
}

$gitInfo = Get-GitCommitInfo
if ($gitInfo.commit_hash -ne "N/A") {
    Write-Host "[OK]   Git commit: $($gitInfo.commit_hash) (dirty=$($gitInfo.is_dirty))"
} else {
    Write-Host "[WARN] Not a git repository, or git not on PATH -- commit hash unavailable."
}

Write-Host "========================================================"
if ($allOk) {
    Write-Host "RESULT: requirements_met=yes"
} else {
    Write-Host "RESULT: requirements_met=no -- see [FAIL] lines above"
}
Write-Host "========================================================"
