# debug_final_on_off_hang.ps1
# Hang diagnosis for all-phases ON vs OFF at various PU counts.
# Uses --trace-stages to capture [EXECUTION_TRACE] on stderr.
# All output saved to benchmarks\debug_final_hang\.
# DO NOT run automatically.
# Usage: .\debug_final_on_off_hang.ps1 [-Ranks 2,4,8,16] [-WorkloadOff debug] [-WorkloadOn heavy]

param(
    [int[]]  $Ranks      = @(2, 4, 8),
    [string] $WorkloadOff = 'debug',
    [string] $WorkloadOn  = 'heavy',
    [int]    $TimeoutSec  = 180
)

$ErrorActionPreference = 'Continue'

$dir    = '.\benchmarks\debug_final_hang'
$exe    = '.\x64\Release\ConsoleApplication1.exe'
$mpi    = 'mpiexec'

# Full phase flags for "all ON" run
$allOn = '--phase8','--phase9','--phase10','--phase12','--phase13','--phase14',
         '--phase16','--phase17','--phase18','--phase23','--phase24','--phase25',
         '--phase26','--phase27','--phase28'

# ── Helpers ──────────────────────────────────────────────────────────────────
function LastStage([string]$text) {
    $lines = $text -split "`n"
    $last  = ''
    foreach ($l in $lines) {
        if ($l -match '\[EXECUTION_TRACE\].*stage=(\S+).*event=exit') { $last = $Matches[1] }
    }
    return $last
}

function LastMpiTrace([string]$text) {
    $lines = $text -split "`n"
    $last  = ''
    foreach ($l in $lines) {
        if ($l -match '\[MPI_TRACE\].*location=(\S+).*event=(\S+)') {
            $last = "$($Matches[1])=$($Matches[2])"
        }
    }
    return $last
}

function Completed([string]$text) {
    return ($text -match 'stage=mpi_finalize.*event=exit')
}

function ValidationReached([string]$text) {
    return ($text -match '\[PHASE28_VALIDATION\]|\[PHASE27_LOOP_GUARD\]|\[NONLOCAL_INTEGRATION_WARNINGS\]')
}

function RuntimeExists([string]$text) {
    return ($text -match 'total_step_time_s=|official_runtime_s=|median_wall_clock')
}

function SuspectedCause([string]$text, [string]$lastStage) {
    if ($text -match 'stage=phase24.*event=enter' -and $text -notmatch 'stage=phase24.*event=exit') {
        return 'HANG_IN_PHASE24_MPI_COLLECTIVE'
    }
    if ($text -match 'phase24_evt_reduce.*event=enter' -and $text -notmatch 'phase24_evt_reduce.*event=exit') {
        return 'HANG_IN_PHASE24_ALLREDUCE'
    }
    if ($text -match 'phase24_barrier.*event=enter' -and $text -notmatch 'phase24_barrier.*event=exit') {
        return 'HANG_IN_PHASE24_BARRIER'
    }
    if ($lastStage -eq 'main_loop_start') { return 'HANG_INSIDE_SIMULATION_RUN' }
    if ($lastStage -eq 'final_summary')   { return 'HANG_IN_OUTPUT_BLOCKS' }
    if ($lastStage -eq '')                { return 'HANG_BEFORE_TRACING_STARTED' }
    return "HANG_AFTER_$lastStage"
}

# ── Run one configuration ─────────────────────────────────────────────────────
function RunConfig([int]$n, [string]$label, [string[]]$extraArgs, [string]$outFile) {
    $fullArgs = @('-n', "$n", $exe) + $extraArgs + @('--summary-only','--trace-stages')
    Write-Host "  Running: mpiexec $($fullArgs -join ' ')" -ForegroundColor DarkGray

    $startInfo          = New-Object System.Diagnostics.ProcessStartInfo
    $startInfo.FileName = $mpi
    $startInfo.Arguments = $fullArgs -join ' '
    $startInfo.RedirectStandardOutput = $true
    $startInfo.RedirectStandardError  = $true
    $startInfo.UseShellExecute        = $false

    $proc = [System.Diagnostics.Process]::Start($startInfo)

    $stdout = $proc.StandardOutput.ReadToEndAsync()
    $stderr = $proc.StandardError.ReadToEndAsync()

    $finished = $proc.WaitForExit($TimeoutSec * 1000)

    if (-not $finished) {
        $proc.Kill()
        Write-Host "    TIMED OUT after ${TimeoutSec}s" -ForegroundColor Red
    }

    $combined = $stdout.Result + "`n" + $stderr.Result
    $combined | Set-Content -Path $outFile -Encoding UTF8

    return @{
        finished          = $finished
        combined          = $combined
        completed         = Completed $combined
        last_stage        = LastStage $combined
        last_mpi_trace    = LastMpiTrace $combined
        validation_reached = ValidationReached $combined
        runtime_exists    = RuntimeExists $combined
        suspected_cause   = SuspectedCause $combined (LastStage $combined)
    }
}

# ── Main ─────────────────────────────────────────────────────────────────────
Write-Host ''
Write-Host '============================================================' -ForegroundColor Cyan
Write-Host '  FINAL HANG DIAGNOSIS: all-phases OFF vs ON'                 -ForegroundColor Cyan
Write-Host "  Ranks: $($Ranks -join ',')  TimeoutSec: $TimeoutSec"        -ForegroundColor Cyan
Write-Host '============================================================' -ForegroundColor Cyan
Write-Host ''

$results = @{}

foreach ($n in $Ranks) {
    $results[$n] = @{}

    # ── Config A: all OFF ──────────────────────────────────────────────────
    Write-Host "=== Ranks=$n  Config A: all phases OFF (workload=$WorkloadOff) ===" -ForegroundColor Yellow
    $outA = "$dir\ranks${n}_off.txt"
    $rA   = RunConfig $n "off" @('--workload',$WorkloadOff) $outA
    $results[$n]['off'] = $rA

    $cA = if ($rA.completed)  { 'YES' } else { 'NO' }
    Write-Host "    completed=$cA  last_stage=$($rA.last_stage)  suspected=$($rA.suspected_cause)" -ForegroundColor $(if($rA.completed){'Green'}else{'Red'})
    Write-Host ''

    # ── Config B: all ON ───────────────────────────────────────────────────
    Write-Host "=== Ranks=$n  Config B: all phases ON (workload=$WorkloadOn) ===" -ForegroundColor Yellow
    $outB = "$dir\ranks${n}_on.txt"
    $rB   = RunConfig $n "on" ($allOn + @('--workload',$WorkloadOn)) $outB
    $results[$n]['on'] = $rB

    $cB = if ($rB.completed)  { 'YES' } else { 'NO' }
    Write-Host "    completed=$cB  last_stage=$($rB.last_stage)  suspected=$($rB.suspected_cause)" -ForegroundColor $(if($rB.completed){'Green'}else{'Red'})
    Write-Host ''
}

# ── Summary table ─────────────────────────────────────────────────────────────
Write-Host ''
Write-Host '============================================================' -ForegroundColor Cyan
Write-Host '  DIAGNOSIS SUMMARY'                                           -ForegroundColor Cyan
Write-Host '============================================================' -ForegroundColor Cyan
Write-Host ('{0,-10} {1,-8} {2,-8} {3,-35} {4,-35}' -f 'Ranks','OFF','ON','OFF_last_stage','ON_last_stage')
Write-Host ('-' * 100)

$any_on_hang = $false
foreach ($n in $Ranks) {
    $rOff = $results[$n]['off']
    $rOn  = $results[$n]['on']
    $cOff = if ($rOff.completed) { 'DONE' } else { 'HANG' }
    $cOn  = if ($rOn.completed)  { 'DONE' } else { 'HANG' }
    if (-not $rOn.completed) { $any_on_hang = $true }
    $colorOff = if ($rOff.completed) { 'Green' } else { 'Red' }
    $colorOn  = if ($rOn.completed)  { 'Green' } else { 'Red' }
    Write-Host ('{0,-10} ' -f $n) -NoNewline
    Write-Host ('{0,-8}' -f $cOff) -NoNewline -ForegroundColor $colorOff
    Write-Host (' {0,-8}' -f $cOn) -NoNewline -ForegroundColor $colorOn
    Write-Host (' {0,-35} {1,-35}' -f $rOff.last_stage, $rOn.last_stage)
}
Write-Host ''

if ($any_on_hang) {
    Write-Host 'HANG CONFIRMED in all-phases-ON runs. Check last_stage and suspected_cause above.' -ForegroundColor Red
    Write-Host ''
    Write-Host 'Per-rank suspected_cause for ON runs:'
    foreach ($n in $Ranks) {
        $rOn = $results[$n]['on']
        if (-not $rOn.completed) {
            Write-Host "  Ranks=$n : $($rOn.suspected_cause)" -ForegroundColor Red
            Write-Host "    last_mpi_trace : $($rOn.last_mpi_trace)"
        }
    }
} else {
    Write-Host 'ALL RUNS COMPLETED SUCCESSFULLY.' -ForegroundColor Green
    Write-Host 'Phase 24 deadlock fix confirmed: no hangs detected.' -ForegroundColor Green
}

Write-Host ''
Write-Host "Output files saved to: $dir" -ForegroundColor DarkGray
Write-Host "OFF runs: ranks*_off.txt  |  ON runs: ranks*_on.txt"
