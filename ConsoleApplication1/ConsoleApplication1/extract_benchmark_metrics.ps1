# ============================================================================
# extract_benchmark_metrics.ps1 -- parses all controlled_fixed_{256,513}_*.txt
# logs and produces controlled_fixed_domain_results.csv plus a parsed-object
# dump used by the analysis writer.
# ============================================================================
param(
    [string]$ResultsDir = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\controlled_benchmark_results"
)

function Get-Field([string[]]$Lines, [string]$Name) {
    $line = $Lines | Where-Object { $_ -match "^$Name=" } | Select-Object -First 1
    if ($null -eq $line) { return $null }
    return $line.Substring($Name.Length + 1)
}
function Get-FieldAfter([string[]]$Lines, [string]$Header, [string]$Name, [int]$Occurrence = 1) {
    # Finds the Nth occurrence of [Header] and returns Name= within that block only.
    $count = 0
    for ($i = 0; $i -lt $Lines.Count; $i++) {
        if ($Lines[$i].Trim() -eq "[$Header]") {
            $count++
            if ($count -eq $Occurrence) {
                for ($j = $i+1; $j -lt $Lines.Count; $j++) {
                    if ($Lines[$j] -match "^\[") { break }
                    if ($Lines[$j] -match "^$Name=") { return $Lines[$j].Substring($Name.Length + 1) }
                }
                return $null
            }
        }
    }
    return $null
}
function Get-MpiMinMaxAvg([string[]]$Lines, [string]$Name) {
    $line = $Lines | Where-Object { $_ -match "^\[MPI\] $Name min=" } | Select-Object -First 1
    if ($null -eq $line) { return @{ min=$null; max=$null; avg=$null } }
    if ($line -match "min=([\-0-9.eE]+)\s+max=([\-0-9.eE]+)\s+avg=([\-0-9.eE]+)") {
        return @{ min=[double]$matches[1]; max=[double]$matches[2]; avg=[double]$matches[3] }
    }
    return @{ min=$null; max=$null; avg=$null }
}

function Parse-Log([string]$Path, [int]$Domains, [string]$RunType, [int]$RepeatNumber) {
    if (-not (Test-Path $Path)) {
        return [pscustomobject]@{
            domain_count=$Domains; run_type=$RunType; repeat_number=$RepeatNumber
            file=$Path; status="MISSING"
        }
    }
    $lines = Get-Content -LiteralPath $Path

    $forceMM  = Get-MpiMinMaxAvg $lines "force_time"
    $ghostMM  = Get-MpiMinMaxAvg $lines "ghost_exchange_time"
    $migMM    = Get-MpiMinMaxAvg $lines "migration_time"
    $syncMM   = Get-MpiMinMaxAvg $lines "sync_time"
    $totalMM  = Get-MpiMinMaxAvg $lines "total_step_time"
    $particlesMM = Get-MpiMinMaxAvg $lines "particles_owned"

    $simS   = Get-Field $lines "simulation_s"
    $e2eS   = Get-Field $lines "process_start_to_end_s"
    $initS  = Get-Field $lines "initialization_s"
    $domSetupS = Get-Field $lines "domain_setup_s"
    $autoTuneS = Get-Field $lines "auto_tune_s"
    $aiLoadS = Get-Field $lines "ai_memory_load_s"
    $aiSaveS = Get-Field $lines "ai_memory_save_s"
    $reportS = Get-Field $lines "reporting_s"
    $unaccS  = Get-Field $lines "unaccounted_s"
    $timingValid = Get-Field $lines "timing_validation"

    $fixedMode   = Get-FieldAfter $lines "FIXED_DOMAIN_CONFIG" "fixed_mode"
    $reqDomains  = Get-FieldAfter $lines "FIXED_DOMAIN_CONFIG" "requested_domains"
    $actDomains  = Get-FieldAfter $lines "FIXED_DOMAIN_CONFIG" "actual_domains"
    $autoTuneDisabled = Get-FieldAfter $lines "FIXED_DOMAIN_CONFIG" "auto_tune_disabled"
    $configValid = Get-FieldAfter $lines "FIXED_DOMAIN_CONFIG" "configuration_valid"

    $identityHash = Get-FieldAfter $lines "CONTROLLED_BENCHMARK_IDENTITY" "identity_hash"
    $identityComparisonValid = Get-FieldAfter $lines "CONTROLLED_BENCHMARK_IDENTITY" "comparison_valid"
    $aiMemStatus = Get-FieldAfter $lines "CONTROLLED_BENCHMARK_IDENTITY" "ai_memory_status"

    $primaryBottleneck = Get-FieldAfter $lines "BOTTLENECK_CLASSIFICATION" "primary_bottleneck"
    $selectedBottleneck = Get-FieldAfter $lines "RUNTIME_BOTTLENECK_CLASSIFIER" "selected_bottleneck"

    $raiAccepted = Get-FieldAfter $lines "RUNTIME_AI_MANAGER_SUMMARY" "recommendations_accepted"
    $raiRejected = Get-FieldAfter $lines "RUNTIME_AI_MANAGER_SUMMARY" "recommendations_rejected"
    $raiRollbacks = Get-FieldAfter $lines "RUNTIME_AI_MANAGER_SUMMARY" "rollbacks_created"
    $raiPlansApplied = Get-FieldAfter $lines "RUNTIME_AI_MANAGER_SUMMARY" "plans_applied"
    $raiDup = Get-FieldAfter $lines "RUNTIME_AI_MANAGER_SUMMARY" "duplicate_applications"
    $raiRankFail = Get-FieldAfter $lines "RUNTIME_AI_MANAGER_SUMMARY" "rank_consistency_failures"
    $raiIllegalFlag = Get-FieldAfter $lines "RUNTIME_AI_MANAGER_SUMMARY" "illegal_runtime_flag_writes"
    $raiIllegalParam = Get-FieldAfter $lines "RUNTIME_AI_MANAGER_SUMMARY" "illegal_runtime_parameter_writes"
    $raiValidation = Get-FieldAfter $lines "RUNTIME_AI_MANAGER_SUMMARY" "runtime_ai_manager_validation"

    $gateValidation = Get-FieldAfter $lines "AI_DECISION_GATE_SUMMARY" "ai_decision_gate_validation"

    $phase37Changes = Get-Field $lines "phase37_phase_changes" # may not exist as top-level; fallback below
    $phase33Safe = Get-Field $lines "phase33_mpi_safe"

    $detValid = Get-FieldAfter $lines "DETERMINISM" "determinism_valid"
    $ckPos = Get-FieldAfter $lines "DETERMINISM" "checksum_position"
    $ckVel = Get-FieldAfter $lines "DETERMINISM" "checksum_velocity"
    $ckDom = Get-FieldAfter $lines "DETERMINISM" "checksum_domain"
    $ckEnergy = Get-FieldAfter $lines "DETERMINISM" "checksum_energy"
    $ckPhase = Get-FieldAfter $lines "DETERMINISM" "checksum_phase_flags"
    $ckParam = Get-FieldAfter $lines "DETERMINISM" "checksum_parameters"
    $ckAiDec = Get-FieldAfter $lines "DETERMINISM" "checksum_ai_decision_sequence"

    $totalParticlesSent = Get-Field $lines "total_particles_sent"
    $skippedByFilter = Get-Field $lines "skipped_by_filter"
    $filterReductionPct = Get-Field $lines "filter_reduction_percent"
    $safetyForcedSends = Get-Field $lines "safety_forced_sends"
    $fullSyncSteps = Get-Field $lines "full_sync_steps"
    $falseNegNeighbors = Get-Field $lines "false_negative_neighbors"
    $cacheHits = Get-Field $lines "cache_hits"
    $cacheMisses = Get-Field $lines "cache_misses"
    $bytesSent = Get-Field $lines "bytes_sent"

    $integrationOk = Get-Field $lines "integration_ok"
    $physicsUnchanged = Get-Field $lines "physics_unchanged"

    [pscustomobject]@{
        domain_count = $Domains
        run_type = $RunType
        repeat_number = $RepeatNumber
        status = "OK"
        file = $Path
        simulation_runtime_s = $simS
        end_to_end_runtime_s = $e2eS
        initialization_s = $initS
        domain_setup_s = $domSetupS
        auto_tune_s = $autoTuneS
        ai_memory_load_s = $aiLoadS
        ai_memory_save_s = $aiSaveS
        reporting_s = $reportS
        unaccounted_s = $unaccS
        timing_validation = $timingValid
        force_time_min = $forceMM.min; force_time_max = $forceMM.max; force_time_avg_s = $forceMM.avg
        ghost_time_min = $ghostMM.min; ghost_time_max = $ghostMM.max; ghost_time_avg_s = $ghostMM.avg
        migration_time_min = $migMM.min; migration_time_max = $migMM.max; migration_time_avg_s = $migMM.avg
        sync_time_min = $syncMM.min; sync_time_max = $syncMM.max; sync_time_avg_s = $syncMM.avg
        total_step_time_min = $totalMM.min; total_step_time_max = $totalMM.max; total_step_time_avg = $totalMM.avg
        particles_owned_min = $particlesMM.min; particles_owned_max = $particlesMM.max; particles_owned_avg = $particlesMM.avg
        fixed_mode = $fixedMode
        requested_domains = $reqDomains
        actual_domains = $actDomains
        auto_tune_disabled = $autoTuneDisabled
        configuration_valid = $configValid
        identity_hash = $identityHash
        identity_comparison_valid = $identityComparisonValid
        ai_memory_status = $aiMemStatus
        primary_bottleneck = $primaryBottleneck
        selected_bottleneck = $selectedBottleneck
        accepted_switches = $raiAccepted
        rejected_recommendations = $raiRejected
        rollbacks = $raiRollbacks
        plans_applied = $raiPlansApplied
        duplicate_applications = $raiDup
        rank_consistency_failures = $raiRankFail
        illegal_runtime_flag_writes = $raiIllegalFlag
        illegal_runtime_parameter_writes = $raiIllegalParam
        runtime_ai_manager_validation = $raiValidation
        ai_decision_gate_validation = $gateValidation
        phase33_mpi_safe = $phase33Safe
        determinism_valid = $detValid
        position_checksum = $ckPos
        velocity_checksum = $ckVel
        domain_checksum = $ckDom
        energy_checksum = $ckEnergy
        phase_flags_checksum = $ckPhase
        parameter_checksum = $ckParam
        ai_decision_checksum = $ckAiDec
        total_particles_sent = $totalParticlesSent
        skipped_by_filter = $skippedByFilter
        filter_reduction_percent = $filterReductionPct
        safety_forced_sends = $safetyForcedSends
        full_sync_steps = $fullSyncSteps
        false_negative_neighbors = $falseNegNeighbors
        cache_hits = $cacheHits
        cache_misses = $cacheMisses
        bytes_sent = $bytesSent
        integration_ok = $integrationOk
        physics_unchanged = $physicsUnchanged
        repeatability_valid = $null   # filled in by the analysis writer (cross-repeat comparison)
    }
}

$runs = @()
foreach ($d in @(256, 513)) {
    $runs += Parse-Log (Join-Path $ResultsDir "controlled_fixed_$($d)_baseline.txt") $d "baseline" 0
    $runs += Parse-Log (Join-Path $ResultsDir "controlled_fixed_$($d)_ai_cold.txt") $d "ai_cold" 0
    $runs += Parse-Log (Join-Path $ResultsDir "controlled_fixed_$($d)_ai_learned.txt") $d "ai_learned" 0
    for ($i = 1; $i -le 3; $i++) {
        $runs += Parse-Log (Join-Path $ResultsDir "controlled_fixed_$($d)_frozen_$i.txt") $d "frozen" $i
    }
}

# Repeatability: for each domain count, check whether all 3 frozen repeats' checksums match.
foreach ($d in @(256, 513)) {
    $frozenRuns = $runs | Where-Object { $_.domain_count -eq $d -and $_.run_type -eq "frozen" -and $_.status -eq "OK" }
    if ($frozenRuns.Count -eq 3) {
        $allMatch = ($frozenRuns[0].position_checksum -eq $frozenRuns[1].position_checksum) -and
                    ($frozenRuns[1].position_checksum -eq $frozenRuns[2].position_checksum) -and
                    ($frozenRuns[0].velocity_checksum -eq $frozenRuns[1].velocity_checksum) -and
                    ($frozenRuns[1].velocity_checksum -eq $frozenRuns[2].velocity_checksum) -and
                    ($frozenRuns[0].domain_checksum -eq $frozenRuns[1].domain_checksum) -and
                    ($frozenRuns[1].domain_checksum -eq $frozenRuns[2].domain_checksum) -and
                    ($frozenRuns[0].energy_checksum -eq $frozenRuns[1].energy_checksum) -and
                    ($frozenRuns[1].energy_checksum -eq $frozenRuns[2].energy_checksum) -and
                    ($frozenRuns[0].phase_flags_checksum -eq $frozenRuns[1].phase_flags_checksum) -and
                    ($frozenRuns[1].phase_flags_checksum -eq $frozenRuns[2].phase_flags_checksum) -and
                    ($frozenRuns[0].parameter_checksum -eq $frozenRuns[1].parameter_checksum) -and
                    ($frozenRuns[1].parameter_checksum -eq $frozenRuns[2].parameter_checksum) -and
                    ($frozenRuns[0].ai_decision_checksum -eq $frozenRuns[1].ai_decision_checksum) -and
                    ($frozenRuns[1].ai_decision_checksum -eq $frozenRuns[2].ai_decision_checksum)
        foreach ($r in $runs) {
            if ($r.domain_count -eq $d -and $r.run_type -eq "frozen") {
                $r.repeatability_valid = if ($allMatch) { "yes" } else { "no" }
            }
        }
    }
}

$csvPath = Join-Path $ResultsDir "controlled_fixed_domain_results.csv"
$runs | Select-Object domain_count,run_type,repeat_number,simulation_runtime_s,end_to_end_runtime_s,`
    force_time_avg_s,ghost_time_avg_s,migration_time_avg_s,sync_time_avg_s,primary_bottleneck,`
    accepted_switches,rollbacks,determinism_valid,repeatability_valid,position_checksum,velocity_checksum,`
    domain_checksum,energy_checksum,ai_decision_checksum,status |
    Export-Csv -Path $csvPath -NoTypeInformation -Encoding UTF8

# Also dump the FULL object list as JSON for the analysis-writer script to consume
# (keeps every extra field the CSV's fixed column set doesn't include).
$runs | ConvertTo-Json -Depth 4 | Out-File (Join-Path $ResultsDir "parsed_runs.json") -Encoding utf8

Write-Host "Wrote $csvPath and parsed_runs.json ($($runs.Count) run records)"
$runs | Format-Table domain_count,run_type,repeat_number,status,simulation_runtime_s,end_to_end_runtime_s,determinism_valid,repeatability_valid -AutoSize
