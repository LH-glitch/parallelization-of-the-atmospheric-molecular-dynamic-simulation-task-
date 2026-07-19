# ============================================================================
# write_final_analysis.ps1 -- consumes parsed_runs.json (from
# extract_benchmark_metrics.ps1) and writes controlled_fixed_domain_full_analysis.txt
# with the 5 required comparison tables, reliability statistics, and decision
# recommendation.
# ============================================================================
param(
    [string]$ResultsDir = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\controlled_benchmark_results"
)

$runs = Get-Content (Join-Path $ResultsDir "parsed_runs.json") -Raw | ConvertFrom-Json

function ToD($v) { if ($null -eq $v -or $v -eq "") { return [double]::NaN } else { return [double]$v } }

function Stats([double[]]$vals) {
    $clean = $vals | Where-Object { -not [double]::IsNaN($_) }
    if ($clean.Count -eq 0) { return [pscustomobject]@{ min=[double]::NaN; max=[double]::NaN; mean=[double]::NaN; median=[double]::NaN; stddev=[double]::NaN; cv=[double]::NaN } }
    $n = $clean.Count
    $mean = ($clean | Measure-Object -Average).Average
    $sorted = $clean | Sort-Object
    $median = if ($n % 2 -eq 1) { $sorted[[int](($n-1)/2)] } else { ($sorted[$n/2 - 1] + $sorted[$n/2]) / 2.0 }
    $variance = if ($n -gt 1) { (($clean | ForEach-Object { ($_ - $mean) * ($_ - $mean) } | Measure-Object -Sum).Sum) / ($n - 1) } else { 0.0 }
    $stddev = [math]::Sqrt($variance)
    $cv = if ($mean -ne 0) { $stddev / [math]::Abs($mean) * 100.0 } else { [double]::NaN }
    [pscustomobject]@{
        min = ($clean | Measure-Object -Minimum).Minimum
        max = ($clean | Measure-Object -Maximum).Maximum
        mean = $mean
        median = $median
        stddev = $stddev
        cv = $cv
    }
}

function GetRun($d, $type, $repeat=0) {
    return $runs | Where-Object { $_.domain_count -eq $d -and $_.run_type -eq $type -and $_.repeat_number -eq $repeat } | Select-Object -First 1
}
function GetFrozen($d) {
    return $runs | Where-Object { $_.domain_count -eq $d -and $_.run_type -eq "frozen" }
}

$sb = New-Object System.Text.StringBuilder
function W($line) { [void]$sb.AppendLine($line) }

W "================================================================================"
W "CONTROLLED FIXED-DOMAIN FULL BENCHMARK ANALYSIS"
W "Generated: $(Get-Date -Format o)"
W "================================================================================"
W ""

# ---- Identity validation summary ----
W "---- IDENTITY VALIDATION ----"
foreach ($d in @(256, 513)) {
    foreach ($type in @("baseline","ai_cold","ai_learned")) {
        $r = GetRun $d $type
        if ($null -eq $r -or $r.status -ne "OK") { W "$d $type -- MISSING/INCOMPLETE"; continue }
        W "$d $type : fixed_mode=$($r.fixed_mode) requested=$($r.requested_domains) actual=$($r.actual_domains) auto_tune_disabled=$($r.auto_tune_disabled) configuration_valid=$($r.configuration_valid) identity_comparison_valid=$($r.identity_comparison_valid)"
    }
    foreach ($i in 1..3) {
        $r = GetRun $d "frozen" $i
        if ($null -eq $r -or $r.status -ne "OK") { W "$d frozen_$i -- MISSING/INCOMPLETE"; continue }
        W "$d frozen_$i : fixed_mode=$($r.fixed_mode) requested=$($r.requested_domains) actual=$($r.actual_domains) auto_tune_disabled=$($r.auto_tune_disabled) configuration_valid=$($r.configuration_valid)"
    }
}
W ""

# ---- Reliability stats per domain count (frozen runs) ----
$reliability = @{}
foreach ($d in @(256, 513)) {
    $frozen = GetFrozen $d | Where-Object { $_.status -eq "OK" }
    $e2e = $frozen | ForEach-Object { ToD $_.end_to_end_runtime_s }
    $sim = $frozen | ForEach-Object { ToD $_.simulation_runtime_s }
    $e2eStats = Stats $e2e
    $simStats = Stats $sim
    $reliability[$d] = [pscustomobject]@{ e2e = $e2eStats; sim = $simStats; count = $frozen.Count }
}

W "---- RELIABILITY STATISTICS (3 frozen repeats per domain count) ----"
foreach ($d in @(256, 513)) {
    $rel = $reliability[$d]
    W "Domains=$d (n=$($rel.count) completed frozen runs)"
    W ("  end_to_end_s: min={0:N4} max={1:N4} mean={2:N4} median={3:N4} stddev={4:N4} cv%={5:N2}" -f $rel.e2e.min,$rel.e2e.max,$rel.e2e.mean,$rel.e2e.median,$rel.e2e.stddev,$rel.e2e.cv)
    W ("  simulation_s: min={0:N4} max={1:N4} mean={2:N4} median={3:N4} stddev={4:N4} cv%={5:N2}" -f $rel.sim.min,$rel.sim.max,$rel.sim.mean,$rel.sim.median,$rel.sim.stddev,$rel.sim.cv)
}
W ""

# ---- Table 1: Complete runtime ----
W "---- TABLE 1: COMPLETE (END-TO-END) RUNTIME ----"
W "domain_count | baseline_e2e_s | cold_ai_e2e_s | learned_ai_e2e_s | frozen_mean_e2e_s | frozen_stddev_e2e_s"
foreach ($d in @(256, 513)) {
    $b = GetRun $d "baseline"; $c = GetRun $d "ai_cold"; $l = GetRun $d "ai_learned"
    $rel = $reliability[$d]
    W ("{0} | {1} | {2} | {3} | {4:N4} | {5:N4}" -f $d, `
        $(if($b){$b.end_to_end_runtime_s}else{"N/A"}), `
        $(if($c){$c.end_to_end_runtime_s}else{"N/A"}), `
        $(if($l){$l.end_to_end_runtime_s}else{"N/A"}), `
        $rel.e2e.mean, $rel.e2e.stddev)
}
W ""

# ---- Table 2: Simulation runtime ----
W "---- TABLE 2: SIMULATION RUNTIME ----"
W "domain_count | baseline_sim_s | cold_ai_sim_s | learned_ai_sim_s | frozen_mean_sim_s"
foreach ($d in @(256, 513)) {
    $b = GetRun $d "baseline"; $c = GetRun $d "ai_cold"; $l = GetRun $d "ai_learned"
    $rel = $reliability[$d]
    W ("{0} | {1} | {2} | {3} | {4:N4}" -f $d, `
        $(if($b){$b.simulation_runtime_s}else{"N/A"}), `
        $(if($c){$c.simulation_runtime_s}else{"N/A"}), `
        $(if($l){$l.simulation_runtime_s}else{"N/A"}), `
        $rel.sim.mean)
}
W ""

# ---- Table 3: Bottleneck breakdown ----
W "---- TABLE 3: BOTTLENECK BREAKDOWN ----"
W "domain_count | test_type | force_time_avg_s | ghost_time_avg_s | migration_time_avg_s | sync_time_avg_s | dominant_bottleneck"
foreach ($d in @(256, 513)) {
    foreach ($type in @("baseline","ai_cold","ai_learned")) {
        $r = GetRun $d $type
        if ($null -eq $r -or $r.status -ne "OK") { W "$d | $type | MISSING"; continue }
        W ("{0} | {1} | {2} | {3} | {4} | {5} | {6}" -f $d,$type,$r.force_time_avg_s,$r.ghost_time_avg_s,$r.migration_time_avg_s,$r.sync_time_avg_s,$r.primary_bottleneck)
    }
    foreach ($i in 1..3) {
        $r = GetRun $d "frozen" $i
        if ($null -eq $r -or $r.status -ne "OK") { W "$d | frozen_$i | MISSING"; continue }
        W ("{0} | frozen_{1} | {2} | {3} | {4} | {5} | {6}" -f $d,$i,$r.force_time_avg_s,$r.ghost_time_avg_s,$r.migration_time_avg_s,$r.sync_time_avg_s,$r.primary_bottleneck)
    }
}
W ""

# ---- Table 4: AI effect ----
W "---- TABLE 4: AI EFFECT ----"
W "domain_count | learned_vs_baseline_s | learned_vs_baseline_pct | frozen_mean_vs_baseline_pct | recommendations_accepted | switches_applied | rollbacks | ai_improvement_proven"
foreach ($d in @(256, 513)) {
    $b = GetRun $d "baseline"; $l = GetRun $d "ai_learned"
    $rel = $reliability[$d]
    if ($b -and $l) {
        $bE2E = ToD $b.end_to_end_runtime_s; $lE2E = ToD $l.end_to_end_runtime_s
        $diffS = $lE2E - $bE2E
        $diffPct = if ($bE2E -ne 0) { ($diffS / $bE2E) * 100.0 } else { [double]::NaN }
        $frozenDiffPct = if ($bE2E -ne 0) { (($rel.e2e.mean - $bE2E) / $bE2E) * 100.0 } else { [double]::NaN }
        # Proven only if the frozen MEAN (not a single run) is faster than baseline
        # by more than one frozen stddev -- guards against calling noise a real effect.
        $proven = "no"
        if (-not [double]::IsNaN($rel.e2e.mean) -and -not [double]::IsNaN($rel.e2e.stddev)) {
            if (($rel.e2e.mean + $rel.e2e.stddev) -lt $bE2E) { $proven = "yes" }
        }
        W ("{0} | {1:N4} | {2:N2}% | {3:N2}% | {4} | {5} | {6} | {7}" -f $d,$diffS,$diffPct,$frozenDiffPct,$l.accepted_switches,$l.plans_applied,$l.rollbacks,$proven)
    } else {
        W "$d | MISSING baseline or ai_learned"
    }
}
W ""

# ---- Table 5: Determinism and reliability ----
W "---- TABLE 5: DETERMINISM AND RELIABILITY ----"
W "domain_count | frozen_checksums_identical | ai_decision_sequence_identical | repeatability_valid | runtime_cv_pct | reliability_verdict"
foreach ($d in @(256, 513)) {
    $frozen = GetFrozen $d | Where-Object { $_.status -eq "OK" }
    $rel = $reliability[$d]
    if ($frozen.Count -eq 3) {
        $posMatch = ($frozen[0].position_checksum -eq $frozen[1].position_checksum) -and ($frozen[1].position_checksum -eq $frozen[2].position_checksum)
        $velMatch = ($frozen[0].velocity_checksum -eq $frozen[1].velocity_checksum) -and ($frozen[1].velocity_checksum -eq $frozen[2].velocity_checksum)
        $domMatch = ($frozen[0].domain_checksum -eq $frozen[1].domain_checksum) -and ($frozen[1].domain_checksum -eq $frozen[2].domain_checksum)
        $enMatch  = ($frozen[0].energy_checksum -eq $frozen[1].energy_checksum) -and ($frozen[1].energy_checksum -eq $frozen[2].energy_checksum)
        $allStateMatch = $posMatch -and $velMatch -and $domMatch -and $enMatch
        $aiSeqMatch = ($frozen[0].ai_decision_checksum -eq $frozen[1].ai_decision_checksum) -and ($frozen[1].ai_decision_checksum -eq $frozen[2].ai_decision_checksum)
        $repValid = $frozen[0].repeatability_valid
        $verdict = if ($repValid -eq "yes" -and $rel.e2e.cv -lt 10.0) { "RELIABLE" } elseif ($repValid -eq "yes") { "REPEATABLE_BUT_HIGH_VARIANCE" } else { "NOT_REPEATABLE" }
        W ("{0} | {1} | {2} | {3} | {4:N2}% | {5}" -f $d, $(if($allStateMatch){"yes"}else{"no"}), $(if($aiSeqMatch){"yes"}else{"no"}), $repValid, $rel.e2e.cv, $verdict)
    } else {
        W "$d | INCOMPLETE (only $($frozen.Count)/3 frozen runs completed)"
    }
}
W ""

# ---- Regression markers per run ----
W "---- REGRESSION / VALIDATION MARKERS PER RUN ----"
foreach ($r in $runs) {
    if ($r.status -ne "OK") { W "$($r.domain_count) $($r.run_type) $($r.repeat_number): MISSING/INCOMPLETE"; continue }
    W ("{0} {1} rep{2}: rai_valid={3} gate_valid={4} p33_mpi_safe={5} illegal_flag={6} illegal_param={7} dup_apply={8} rank_fail={9} determinism_valid={10} integration_ok={11} physics_unchanged={12}" -f `
        $r.domain_count,$r.run_type,$r.repeat_number,$r.runtime_ai_manager_validation,$r.ai_decision_gate_validation,$r.phase33_mpi_safe,`
        $r.illegal_runtime_flag_writes,$r.illegal_runtime_parameter_writes,$r.duplicate_applications,$r.rank_consistency_failures,`
        $r.determinism_valid,$r.integration_ok,$r.physics_unchanged)
}
W ""

# ---- Decision recommendation ----
W "---- OFFICIAL BASELINE RECOMMENDATION ----"
$r256 = $reliability[256]; $r513 = $reliability[513]
if ($r256.count -eq 3 -and $r513.count -eq 3) {
    W ("256domains: mean_frozen_sim_s={0:N4} mean_frozen_e2e_s={1:N4} cv_e2e%={2:N2}" -f $r256.sim.mean,$r256.e2e.mean,$r256.e2e.cv)
    W ("513domains: mean_frozen_sim_s={0:N4} mean_frozen_e2e_s={1:N4} cv_e2e%={2:N2}" -f $r513.sim.mean,$r513.e2e.mean,$r513.e2e.cv)
    $recommend = if ($r256.sim.mean -lt $r513.sim.mean) { 256 } else { 513 }
    W "Recommended official baseline (by mean frozen simulation runtime): $recommend domains"
} else {
    W "INCOMPLETE DATA -- cannot make a statistically sound recommendation (need 3/3 frozen runs per domain count)."
}

$sb.ToString() | Out-File -FilePath (Join-Path $ResultsDir "controlled_fixed_domain_full_analysis.txt") -Encoding utf8
Write-Host "Wrote controlled_fixed_domain_full_analysis.txt"
