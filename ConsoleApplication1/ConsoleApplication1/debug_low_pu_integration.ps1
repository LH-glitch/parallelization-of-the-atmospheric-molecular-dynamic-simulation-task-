# debug_low_pu_integration.ps1
# Binary-search diagnostic: finds which phase causes integration_ok=no at low PU counts.
# Tests 2PU and 4PU with six phase configurations.
# Uses --workload heavy (N=50000 steps=1000).
# DO NOT run automatically.
# Usage: .\debug_low_pu_integration.ps1 [-TimeoutSec 120] [-ShowTail]

param(
    [string] $Workload   = 'debug',   # 'debug' is fast; use 'heavy' only if you have ~7 min per run
    [int]    $TimeoutSec = 120,
    [switch] $ShowTail
)

$ErrorActionPreference = 'Continue'
$dir  = '.\benchmarks\debug_low_pu_integration'
$exe  = '.\x64\Release\ConsoleApplication1.exe'
$mpi  = 'mpiexec'

if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }

$allOn = '--phase8','--phase9','--phase10','--phase12','--phase13','--phase14',
         '--phase16','--phase17','--phase18','--phase23','--phase24','--phase25',
         '--phase26','--phase27','--phase28'

$configs = @(
    @{ label='A_off';  args=@() },
    @{ label='B_on';   args=$allOn },
    @{ label='C_no23'; args=($allOn | Where-Object { $_ -ne '--phase23' }) },
    @{ label='D_no25'; args=($allOn | Where-Object { $_ -ne '--phase25' }) },
    @{ label='E_no27'; args=($allOn | Where-Object { $_ -ne '--phase27' }) },
    @{ label='F_no28'; args=($allOn | Where-Object { $_ -ne '--phase28' }) }
)

$ranks = @(2, 4)

# ---------------------------------------------------------------------------
# Parse a key from text: case-insensitive, LAST occurrence wins.
# Returns $null if the key is never found.
# ---------------------------------------------------------------------------
function ExtractLast([string]$text, [string]$key) {
    $result = $null
    foreach ($line in ($text -split '[\r\n]+')) {
        if ($line -imatch "^${key}=(.+)$") {
            $result = $Matches[1].Trim()
        }
    }
    return $result
}

# ---------------------------------------------------------------------------
# Run one configuration and return a result hashtable.
# ---------------------------------------------------------------------------
function RunOne([int]$n, [string]$label, [string[]]$extraArgs, [string]$outFile) {
    $baseArgs = @('-n', "$n", $exe, '--workload', $Workload, '--summary-only') + $extraArgs
    Write-Host "  mpiexec $($baseArgs -join ' ')" -ForegroundColor DarkGray

    $si = New-Object System.Diagnostics.ProcessStartInfo
    $si.FileName               = $mpi
    $si.Arguments              = $baseArgs -join ' '
    $si.WorkingDirectory       = (Get-Location).Path
    $si.RedirectStandardOutput = $true
    $si.RedirectStandardError  = $true
    $si.UseShellExecute        = $false

    $proc     = [System.Diagnostics.Process]::Start($si)
    $stdout   = $proc.StandardOutput.ReadToEndAsync()
    $stderr   = $proc.StandardError.ReadToEndAsync()
    $finished = $proc.WaitForExit($TimeoutSec * 1000)
    if (-not $finished) { $proc.Kill() }

    $out = $stdout.Result + "`n" + $stderr.Result
    $out | Set-Content -Path $outFile -Encoding UTF8

    # --- integration_ok: search all variants, last occurrence wins -----------
    $rawIntOk = ExtractLast $out 'integration_ok'
    if ($null -eq $rawIntOk) {
        $intOk = 'PARSE_ERROR'
    } else {
        $intOk = $rawIntOk.ToLower()   # normalise yes/YES/no/NO -> yes/no
    }

    # --- warnings_count: last occurrence -------------------------------------
    $rawWarn = ExtractLast $out 'warnings_count'
    $warns   = if ($null -ne $rawWarn) { $rawWarn } else { 'PARSE_ERROR' }

    # --- p12_rebalance_migrated: last occurrence -----------------------------
    $rawMig  = ExtractLast $out 'p12_rebalance_migrated'
    $p12mig  = if ($null -ne $rawMig)  { $rawMig  } else { 'N/A' }

    # --- suspected_phase: last occurrence ------------------------------------
    $rawSus  = ExtractLast $out 'suspected_phase'
    $sus     = if ($null -ne $rawSus)  { $rawSus  } else { 'N/A' }

    # --- validation: last occurrence -----------------------------------------
    $rawVal  = ExtractLast $out 'validation'
    $valOk   = if ($null -ne $rawVal)  { $rawVal.ToLower() } else { 'N/A' }

    # --- determinism_valid: last occurrence ----------------------------------
    $rawDet  = ExtractLast $out 'determinism_valid'
    $detOk   = if ($null -ne $rawDet)  { $rawDet.ToLower() } else { 'N/A' }

    # --- PARSE_ERROR debug output --------------------------------------------
    if ($intOk -eq 'PARSE_ERROR') {
        Write-Host "  [PARSE_ERROR] integration_ok not found in: $outFile" -ForegroundColor Magenta
        if ($ShowTail) {
            Write-Host '  --- last 80 lines of output ---' -ForegroundColor Magenta
            ($out -split '[\r\n]+') | Select-Object -Last 80 | ForEach-Object {
                Write-Host "    $_" -ForegroundColor DarkYellow
            }
            Write-Host '  --- end ---' -ForegroundColor Magenta
        }
    }

    return @{
        finished        = $finished
        integration_ok  = $intOk
        warnings_count  = $warns
        p12_migrated    = $p12mig
        suspected_phase = $sus
        validation      = $valOk
        determinism_valid = $detOk
        outFile         = $outFile
    }
}

# ===========================================================================
# Main
# ===========================================================================
Write-Host ''
Write-Host '============================================================' -ForegroundColor Cyan
Write-Host '  LOW-PU INTEGRATION DIAGNOSIS (binary search)'              -ForegroundColor Cyan
Write-Host "  Ranks: 2 4   Workload: $Workload   TimeoutSec: $TimeoutSec" -ForegroundColor Cyan
Write-Host '============================================================' -ForegroundColor Cyan
Write-Host ''
Write-Host 'Config legend:'
Write-Host '  A=all OFF    B=all ON    C=ON except phase23'
Write-Host '  D=ON except phase25    E=ON except phase27    F=ON except phase28'
Write-Host ''

$results = @{}

foreach ($n in $ranks) {
    $results[$n] = @{}
    Write-Host "--- Ranks=$n ---" -ForegroundColor Yellow

    foreach ($cfg in $configs) {
        $label   = $cfg.label
        $outFile = "$dir\ranks${n}_${label}.txt"
        Write-Host "  Config $label" -NoNewline

        $r = RunOne $n $label $cfg.args $outFile
        $results[$n][$label] = $r

        $col = switch ($r.integration_ok) {
            'yes'         { 'Green'   }
            'no'          { 'Red'     }
            'PARSE_ERROR' { 'Magenta' }
            default       { 'Yellow'  }
        }
        Write-Host ("  integration_ok={0}  warnings={1}  det={2}  p12_migrated={3}  suspect={4}" -f `
            $r.integration_ok, $r.warnings_count, $r.determinism_valid, $r.p12_migrated, $r.suspected_phase) `
            -ForegroundColor $col
    }
    Write-Host ''
}

# ---------------------------------------------------------------------------
# Summary table
# ---------------------------------------------------------------------------
Write-Host '============================================================' -ForegroundColor Cyan
Write-Host '  SUMMARY TABLE'                                              -ForegroundColor Cyan
Write-Host '============================================================' -ForegroundColor Cyan
Write-Host ('{0,-6} {1,-10} {2,-8} {3,-8} {4,-8} {5,-8} {6,-8} {7,-8}' -f 'Ranks','','A','B','C','D','E','F')
Write-Host ('-' * 70)

foreach ($n in $ranks) {
    $row = '{0,-6} {1,-10}' -f $n, ''
    foreach ($cfg in $configs) {
        $r   = $results[$n][$cfg.label]
        $val = switch ($r.integration_ok) {
            'yes'         { 'OK    ' }
            'no'          { 'FAIL  ' }
            'PARSE_ERROR' { 'PARSE?' }
            default       { '???   ' }
        }
        $row += ' {0,-8}' -f $val
    }
    Write-Host $row
}

Write-Host ''
Write-Host 'Culprit identification:'
Write-Host '  If B fails but E passes  -> Phase 27 causes issue'
Write-Host '  If B fails but C passes  -> Phase 23 causes issue'
Write-Host '  If B fails but D passes  -> Phase 25 causes issue'
Write-Host '  If B fails but F passes  -> Phase 28 causes issue'
Write-Host '  If all pass              -> root cause FIXED'
Write-Host ''

# ---------------------------------------------------------------------------
# Final verdict
# ---------------------------------------------------------------------------
$parseErrors = @()
$failures    = @()

foreach ($n in $ranks) {
    foreach ($cfg in $configs) {
        $r = $results[$n][$cfg.label]
        if ($r.integration_ok -eq 'PARSE_ERROR') {
            $parseErrors += "ranks=$n config=$($cfg.label) file=$($r.outFile)"
        } elseif ($r.integration_ok -ne 'yes') {
            $failures += "ranks=$n config=$($cfg.label) warnings=$($r.warnings_count) suspect=$($r.suspected_phase)"
        }
    }
}

if ($parseErrors.Count -gt 0) {
    Write-Host 'PARSE ERRORS (integration_ok line not found):' -ForegroundColor Magenta
    foreach ($e in $parseErrors) { Write-Host "  $e" -ForegroundColor Magenta }
    Write-Host 'Rerun with -ShowTail to see last 80 lines of each failing file.' -ForegroundColor Magenta
    Write-Host ''
}

if ($failures.Count -eq 0 -and $parseErrors.Count -eq 0) {
    Write-Host 'RESULT: ALL CONFIGURATIONS PASS. Root cause is fixed.' -ForegroundColor Green
} elseif ($failures.Count -gt 0) {
    Write-Host 'RESULT: INTEGRATION FAILURES DETECTED.' -ForegroundColor Red
    foreach ($f in $failures) { Write-Host "  FAIL $f" -ForegroundColor Red }
}

Write-Host ''
Write-Host "Output files saved to: $dir" -ForegroundColor DarkGray
