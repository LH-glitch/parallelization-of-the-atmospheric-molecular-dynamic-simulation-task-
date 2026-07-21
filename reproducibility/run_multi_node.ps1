# ============================================================================
# run_multi_node.ps1 -- Microsoft MPI multi-node LAUNCH TEMPLATE.
#
# IMPORTANT: this script has NOT been executed across real physical/virtual
# nodes as part of Task 8 or Task 9. It is a template + host-list generator
# for a reviewer who DOES have access to a multi-node MS-MPI cluster. Running
# it on a single machine with more than one host line pointing at localhost
# is still a single-node oversubscription test, not multi-node validation --
# see reproducibility\VALIDATION_STATUS.md, which does not claim multi-node
# results because none were collected.
# ============================================================================
param(
    [ValidateSet(32,64,128)][int]$TargetRanks = 32,
    [string[]]$HostNames = @(),          # e.g. -HostNames node01,node02,node03,node04
    [switch]$GenerateHostFileOnly
)

. (Join-Path $PSScriptRoot "_common.ps1")
$root = Get-RepoRoot
$outDir = Join-Path $root "reproducibility\multi_node_templates"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

if ($HostNames.Count -eq 0) {
    $HostNames = 1..4 | ForEach-Object { "node0$_" }
    Write-Host "[INFO] No -HostNames given; generating an EXAMPLE host list with placeholder names: $($HostNames -join ', ')"
    Write-Host "       Replace these with your actual cluster node names before use."
}
$ranksPerHost = [math]::Ceiling($TargetRanks / $HostNames.Count)

$hostFileLines = $HostNames | ForEach-Object { "$_ $ranksPerHost" }
$hostFilePath = Join-Path $outDir "hosts_$TargetRanks.txt"
$hostFileLines | Set-Content $hostFilePath -Encoding utf8

Write-Host "========================================================"
Write-Host "MULTI-NODE MS-MPI TEMPLATE -- target ranks: $TargetRanks"
Write-Host "========================================================"
Write-Host "Host file written to: $hostFilePath"
Write-Host ""
Write-Host "Example launch command (run from a machine that can reach all hosts):"
Write-Host "  mpiexec -hosts $($HostNames.Count) $(($HostNames | ForEach-Object { "$_ $ranksPerHost" }) -join ' ') ``"
Write-Host "    <path-to>\ConsoleApplication1.exe --fixed-domains 512 --workload heavy --threads 4 --seed 42 --determinism-check --summary-only ``"
Write-Host "    --phase6b --phase7 --phase8 --phase9 --phase10 --phase11 --phase12 --phase13 --phase14 ``"
Write-Host "    --phase16 --phase17 --phase18 --phase23 --phase29 --phase30 --phase31 --phase31b --phase32 ``"
Write-Host "    --phase35 --migration-mode improved --ghost-comm-mode improved"
Write-Host ""
Write-Host "--- Deployment requirements (documented, not automated by this script) ---"
Write-Host "1. IDENTICAL EXECUTABLE on every host: copy the exact same"
Write-Host "   ConsoleApplication1.exe (verify with Get-FileHash -Algorithm SHA256)"
Write-Host "   to the same relative path on every node -- a mismatched build"
Write-Host "   invalidates any cross-node comparison."
Write-Host "2. MS-MPI INSTALLATION: Microsoft MPI (matching version) must be"
Write-Host "   installed on every node, with the smpd service running and"
Write-Host "   reachable (msmpisetup.exe on all nodes, matching msmpisdk.msi"
Write-Host "   on the build/launch machine)."
Write-Host "3. FIREWALL: MS-MPI's smpd process (default TCP ports, typically"
Write-Host "   in the 6000-7000 range plus a dynamic range for job traffic)"
Write-Host "   must be allowed through Windows Firewall on every node, both"
Write-Host "   inbound and outbound, for the accounts used to launch the job."
Write-Host "4. CREDENTIALS: mpiexec on Windows requires either a registered"
Write-Host "   account (mpiexec -register) with matching credentials across"
Write-Host "   all nodes, or -hosts launched under an account with remote"
Write-Host "   execution rights on every target machine."
Write-Host "5. SHARED / DEPLOYMENT PATHS: either place the executable + any"
Write-Host "   required files on a shared UNC path reachable identically from"
Write-Host "   every node, or push an identical local copy to each node at an"
Write-Host "   identical local path -- the exe path in the mpiexec command"
Write-Host "   must resolve the same way from every host's perspective."
Write-Host ""
Write-Host "For 64 ranks: re-run with -TargetRanks 64 (and enough -HostNames"
Write-Host "to keep ranks-per-host reasonable for your hardware)."
Write-Host "For 128 ranks: re-run with -TargetRanks 128."
Write-Host ""
Write-Host "multi_node_actually_executed=no"
Write-Host "This script only prepares templates/host files; see VALIDATION_STATUS.md."

if (-not $GenerateHostFileOnly) {
    Write-Host ""
    Write-Host "[INFO] -GenerateHostFileOnly was not specified, but this script never"
    Write-Host "       launches mpiexec itself -- multi-node execution requires a real"
    Write-Host "       cluster and is the operator's responsibility to run manually"
    Write-Host "       using the command template printed above."
}
