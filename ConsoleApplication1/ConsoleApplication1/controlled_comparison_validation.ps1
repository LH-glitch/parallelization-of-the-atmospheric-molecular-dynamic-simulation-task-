# ============================================================================
# controlled_comparison_validation.ps1 -- Section 8.
#
# Compares two controlled-benchmark run logs (each containing one
# [CONTROLLED_BENCHMARK_IDENTITY] block and one [FIXED_DOMAIN_CONFIG] block,
# as printed by ConsoleApplication1.exe) and prints:
#
#   [CONTROLLED_COMPARISON_VALIDATION]
#   run_a=<path> run_b=<path>
#   particles_match=yes/no ... comparison_valid=yes/no
#
# Required-to-match fields (physical/decomposition -- Section 8): particle
# count, steps, workload, PU count, OpenMP threads, total thread count,
# domain count, hex geometry, seed, initial state checksum, and the
# parameter_configuration_checksum (the closest available field to "physics
# parameters" in the identity block -- it covers every RuntimeAIManager-
# tunable, the decision-gate's fixed thresholds, and the resolved
# fixed-domain configuration, all captured before the simulation begins).
#
# Allowed-to-differ fields (Section 8): phase_configuration_checksum (AI
# phases enabled/disabled), ai_memory_snapshot_checksum/ai_memory_status (AI
# memory state), auto_tune_enabled.
#
# allowed_ai_difference=yes means: every REQUIRED field matched, so whatever
# differs (if anything) is necessarily confined to the allowed AI-related
# fields above -- there is no field left unaccounted for. If any required
# field differs, allowed_ai_difference=no (something outside the allowed set
# changed) and comparison_valid=no.
#
# Usage: powershell -File controlled_comparison_validation.ps1 -RunA path\a.log -RunB path\b.log
# Exit code: 0 if comparison_valid=yes, 1 otherwise.
# ============================================================================

param(
    [Parameter(Mandatory = $true)] [string]$RunA,
    [Parameter(Mandatory = $true)] [string]$RunB
)

function Get-Block([string[]]$lines, [string]$header) {
    $result = @{}
    $inBlock = $false
    foreach ($line in $lines) {
        if ($line.Trim() -eq $header) { $inBlock = $true; continue }
        if ($inBlock) {
            if ($line.Trim() -eq "") { break }
            if ($line -match "^\[") { break }
            $eq = $line.IndexOf('=')
            if ($eq -lt 0) { continue }
            $key = $line.Substring(0, $eq)
            $val = $line.Substring($eq + 1)
            $result[$key] = $val
        }
    }
    return $result
}

function Get-Identity([string]$path) {
    if (-not (Test-Path $path)) { throw "run log not found: $path" }
    $lines = Get-Content -LiteralPath $path
    $identity = Get-Block $lines "[CONTROLLED_BENCHMARK_IDENTITY]"
    $fixedCfg = Get-Block $lines "[FIXED_DOMAIN_CONFIG]"
    if ($identity.Count -eq 0) { throw "[CONTROLLED_BENCHMARK_IDENTITY] block not found in $path" }
    return [pscustomobject]@{
        particles      = $identity["particles"]
        steps          = $identity["steps"]
        workload       = $identity["workload"]
        mpi_pus        = $identity["mpi_pus"]
        omp_threads    = $identity["omp_threads_per_rank"]
        total_threads  = $identity["total_execution_threads"]
        requested_domains = $identity["requested_domains"]
        actual_domains = $identity["actual_domains"]
        seed           = $identity["random_seed"]
        initial_state_checksum = $identity["initial_state_checksum"]
        phase_checksum = $identity["phase_configuration_checksum"]
        param_checksum = $identity["parameter_configuration_checksum"]
        ai_memory_checksum = $identity["ai_memory_snapshot_checksum"]
        ai_memory_status   = $identity["ai_memory_status"]
        auto_tune_enabled  = $identity["auto_tune_enabled"]
        hex_q          = $fixedCfg["hex_q"]
        hex_r          = $fixedCfg["hex_r"]
        vertical_layers = $fixedCfg["vertical_layers"]
    }
}

$a = Get-Identity $RunA
$b = Get-Identity $RunB

$particles_match      = ($a.particles -eq $b.particles)
$steps_match          = ($a.steps -eq $b.steps)
$workload_match       = ($a.workload -eq $b.workload)
$pu_match             = ($a.mpi_pus -eq $b.mpi_pus)
$threads_match        = ($a.omp_threads -eq $b.omp_threads) -and ($a.total_threads -eq $b.total_threads)
$domains_match        = ($a.requested_domains -eq $b.requested_domains) -and ($a.actual_domains -eq $b.actual_domains)
$geometry_match       = ($a.hex_q -eq $b.hex_q) -and ($a.hex_r -eq $b.hex_r) -and ($a.vertical_layers -eq $b.vertical_layers)
$seed_match           = ($a.seed -eq $b.seed)
$initial_state_match  = ($a.initial_state_checksum -eq $b.initial_state_checksum)
$physics_match        = ($a.param_checksum -eq $b.param_checksum)

$required_match = $particles_match -and $steps_match -and $workload_match -and $pu_match -and
                  $threads_match -and $domains_match -and $geometry_match -and $seed_match -and
                  $initial_state_match -and $physics_match

# Allowed-to-differ fields are not required to actually differ -- two
# identical baseline runs (comparison_valid=yes, nothing AI-related even
# present) are just as valid a comparison as baseline-vs-AI.
$allowed_ai_difference = $required_match
$comparison_valid      = $required_match

Write-Output "[CONTROLLED_COMPARISON_VALIDATION]"
Write-Output "run_a=$RunA"
Write-Output "run_b=$RunB"
Write-Output "particles_match=$(if($particles_match){'yes'}else{'no'})"
Write-Output "steps_match=$(if($steps_match){'yes'}else{'no'})"
Write-Output "workload_match=$(if($workload_match){'yes'}else{'no'})"
Write-Output "pu_match=$(if($pu_match){'yes'}else{'no'})"
Write-Output "threads_match=$(if($threads_match){'yes'}else{'no'})"
Write-Output "domains_match=$(if($domains_match){'yes'}else{'no'})"
Write-Output "geometry_match=$(if($geometry_match){'yes'}else{'no'})"
Write-Output "seed_match=$(if($seed_match){'yes'}else{'no'})"
Write-Output "initial_state_match=$(if($initial_state_match){'yes'}else{'no'})"
Write-Output "physics_match=$(if($physics_match){'yes'}else{'no'})"
Write-Output "allowed_ai_difference=$(if($allowed_ai_difference){'yes'}else{'no'})"
Write-Output "comparison_valid=$(if($comparison_valid){'yes'}else{'no'})"

if ($comparison_valid) { exit 0 } else { exit 1 }
