# ============================================================================
# regression_test_rai_consistency.ps1 -- Task 7 focused regression test
#
# Verifies the invariant proven in the Task 7 forensic audit (Problem A):
# whenever local_recommendation_disagreement_count > 0 in a run (i.e. at
# least one rank's pre-broadcast recommendation legitimately differed from
# rank 0's, due to per-rank timing-derived Phase 33 classifier inputs), the
# run must STILL show:
#   received_plan_consistency=yes   (Bcast/serialization integrity intact)
#   applied_state_consistency=yes   (every rank's post-apply controlled
#                                     state -- phase flags/parameters/combo --
#                                     matches rank 0's)
#   rank_consistency_failures=0     (the corrected, real-failure-only counter)
#   runtime_ai_manager_validation=yes
#
# This does NOT require the full 1000-step heavy-workload run: the failure
# mode is driven by per-rank MPI/OS timing jitter feeding Phase 33's local,
# non-Allreduced bottleneck-classifier state discretization (see
# simulation.cpp, "State discretization" comment near p33_load_cv), which is
# present at any scale with the full AI stack + more than one rank. A smaller
# domain count is used here purely to keep each run fast; it does not change
# which code path is exercised.
#
# Since the disagreement is a genuine, timing-jitter-driven, non-deterministic
# event (not reproducible on every single invocation -- see Task 7 report),
# this test runs several repetitions and requires the invariant to hold in
# EVERY repetition it observes, whether or not disagreement actually occurred
# in that particular repetition. It reports PASS only if at least one
# repetition exhibited disagreement AND the invariant held in all repetitions
# (a run with 0/N disagreements observed is inconclusive, not a pass, since it
# didn't actually exercise the code path under test).
# ============================================================================
param(
    [string]$ExePath = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe",
    [string]$MpiExec = "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe",
    [int]$Repetitions = 8,
    [int]$Ranks = 4,
    [string]$WorkDir = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\regression_rai_consistency"
)

New-Item -ItemType Directory -Force -Path $WorkDir | Out-Null

$commonArgs = @("--fixed-domains", 513, "--workload", "heavy", "--seed", 42, "--determinism-check", "--summary-only", "--threads", 1,
    "--phase6b","--phase7","--phase8","--phase9","--phase10","--phase11","--phase12","--phase13","--phase14",
    "--phase16","--phase17","--phase18","--phase23","--phase29","--phase30","--phase31","--phase31b","--phase32","--phase35",
    "--phase33","--phase34","--phase36","--phase37",
    "--ai-memory","--ai-param-memory","--ai-combo-memory",
    "--reset-ai-memory","--reset-ai-param-memory","--reset-ai-combo-memory",
    "--migration-mode","improved","--ghost-comm-mode","improved")

$disagreementObserved = $false
$invariantViolated = $false
$results = @()

for ($i = 1; $i -le $Repetitions; $i++) {
    $logPath = Join-Path $WorkDir "rep$i.log"
    $argLine = (@("-n", "$Ranks", "`"$ExePath`"") + $commonArgs) -join " "
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $MpiExec
    $psi.Arguments = $argLine
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.UseShellExecute = $false
    $proc = [System.Diagnostics.Process]::Start($psi)
    $stdout = $proc.StandardOutput.ReadToEndAsync()
    $stderr = $proc.StandardError.ReadToEndAsync()
    $proc.WaitForExit(300000) | Out-Null
    ($stdout.Result + "`n" + $stderr.Result) | Out-File -FilePath $logPath -Encoding utf8

    $log = Get-Content $logPath -Raw
    $disCount = 0
    if ($log -match "local_recommendation_disagreement_count=(\d+)") { $disCount = [int]$Matches[1] }
    $rcFail = -1
    if ($log -match "rank_consistency_failures=(\d+)") { $rcFail = [int]$Matches[1] }
    $recvOk = ($log -match "received_plan_consistency=yes")
    $applOk = ($log -match "applied_state_consistency=yes")
    $validOk = ($log -match "runtime_ai_manager_validation=yes")
    $physOk = ($log -match "physics_unchanged=yes")

    if ($disCount -gt 0) { $disagreementObserved = $true }
    # Invariant: whenever disagreement occurred, the real-failure markers must
    # still all be clean. (When disCount==0 this repetition didn't exercise
    # the path, so it trivially satisfies the invariant either way.)
    $thisRepOk = (-not ($disCount -gt 0)) -or ($rcFail -eq 0 -and $recvOk -and $applOk -and $validOk -and $physOk)
    if (-not $thisRepOk) { $invariantViolated = $true }

    $results += [PSCustomObject]@{
        Rep = $i; Disagreements = $disCount; RankConsistencyFailures = $rcFail
        ReceivedOk = $recvOk; AppliedOk = $applOk; ValidationOk = $validOk; PhysicsOk = $physOk; RepPass = $thisRepOk
    }
    Write-Output ("rep{0}: disagreements={1} rank_consistency_failures={2} received_ok={3} applied_ok={4} validation_ok={5} physics_ok={6} -> {7}" -f `
        $i, $disCount, $rcFail, $recvOk, $applOk, $validOk, $physOk, $(if ($thisRepOk) {"OK"} else {"INVARIANT VIOLATED"}))
}

Write-Output ""
if ($invariantViolated) {
    Write-Output "REGRESSION TEST RESULT: FAIL -- invariant violated in at least one repetition (see above)."
} elseif ($disagreementObserved) {
    Write-Output "REGRESSION TEST RESULT: PASS -- local recommendation disagreement was observed at least once, and in every such repetition, received_plan_consistency/applied_state_consistency/runtime_ai_manager_validation/physics all remained clean."
} else {
    Write-Output "REGRESSION TEST RESULT: INCONCLUSIVE -- no local recommendation disagreement was observed in $Repetitions repetitions (the timing-jitter-driven event did not occur this run); re-run with more repetitions to exercise the code path under test."
}
