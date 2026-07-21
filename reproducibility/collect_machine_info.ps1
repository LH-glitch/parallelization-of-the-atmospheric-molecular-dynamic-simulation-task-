# ============================================================================
# collect_machine_info.ps1 -- saves a machine-identity snapshot for
# reproducibility records. Repo-root-relative output path.
# ============================================================================
. (Join-Path $PSScriptRoot "_common.ps1")

$root = Get-RepoRoot
$outDir = Join-Path $root "reproducibility\machine_info"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
$ts = Get-Date -Format "yyyyMMdd_HHmmss"
$outFile = Join-Path $outDir "machine_info_$ts.txt"

$machine = Get-MachineIdentity
$git     = Get-GitCommitInfo
$exeHash = Get-ExeSha256
$mpiPath = Get-MpiexecPath

$ompVars = @("OMP_NUM_THREADS","OMP_DYNAMIC","OMP_PROC_BIND","OMP_PLACES","OMP_SCHEDULE") |
    ForEach-Object { "$_=$([System.Environment]::GetEnvironmentVariable($_))" }

$lines = @(
    "MACHINE INFO SNAPSHOT",
    "date_time=$($machine.date_time)",
    "machine_name=$($machine.machine_name)",
    "cpu_model=$($machine.cpu_model)",
    "physical_cores=$($machine.physical_cores)",
    "logical_processors=$($machine.logical_processors)",
    "total_ram_gb=$($machine.total_ram_gb)",
    "os_caption=$($machine.os_caption)",
    "os_version=$($machine.os_version)",
    "mpiexec_path=$mpiPath",
    "executable_sha256=$exeHash",
    "git_commit_hash=$($git.commit_hash)",
    "git_commit_date=$($git.commit_date)",
    "git_working_tree_dirty=$($git.is_dirty)",
    "--- OpenMP environment variables ---"
) + $ompVars + @(
    "--- exact command used to generate this file ---",
    "powershell -ExecutionPolicy Bypass -File `".\reproducibility\collect_machine_info.ps1`""
)

$lines | Set-Content $outFile -Encoding utf8
$lines | ForEach-Object { Write-Host $_ }
Write-Host ""
Write-Host "Saved to: $outFile"
