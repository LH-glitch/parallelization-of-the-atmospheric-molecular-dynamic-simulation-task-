# benchmark_phase12_heavy.ps1
# Phase 12 Real Adaptive Hex Redistribution — Heavy Benchmark
# Usage:
#   .\benchmark_phase12_heavy.ps1
#   .\benchmark_phase12_heavy.ps1 -Ranks 2,4,8,16
#   .\benchmark_phase12_heavy.ps1 -Runs 3
#
# Tests:
#   A: flat baseline
#   B: --phase9 --phase11 --phase12
#   C: --phase9 --phase11 --phase12 --phase8
#   D: --phase9 --phase10 --phase11 --phase12 --phase8 (full stack)
# Reports: cv_before (domain imbalance), cv_after (rank balance), cv_reduction%, runtime

param(
    [int[]] $Ranks = @(2, 4, 8, 16),
    [int]   $Runs  = 1,
    [switch]$Verbose
)

$exe = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe"
if (-not (Test-Path $exe)) { Write-Error "Executable not found: $exe"; exit 1 }

function Run-Sim($np, [string[]]$extra) {
    $args = @("--auto-hex","--summary-only","--debug") + $extra
    $times = @()
    $lastOut = @()
    for ($r = 0; $r -lt $Runs; $r++) {
        $out = (& mpiexec -n $np $exe $args 2>&1)
        $lastOut = $out -split "`n"
        foreach ($line in $lastOut) {
            if ($line -match "total_runtime.*avg=([0-9.]+)") { $times += [double]$Matches[1] }
        }
    }
    $lines = $lastOut
    $rt = if ($times) { ($times | Measure-Object -Average).Average } else { [double]::NaN }

    function Get-LastBlock($lines, $hdr, $max) {
        for ($i=$lines.Count-1; $i -ge 0; $i--) {
            if ($lines[$i] -match [regex]::Escape($hdr)) {
                return ($lines[$i..([math]::Min($i+$max,$lines.Count-1))]) -join "`n"
            }
        }; return ""
    }

    $hrb = Get-LastBlock $lines "[HEX_REDISTRIBUTION]" 16
    $hab = Get-LastBlock $lines "[HEX_ADAPTATION]" 16
    $scb = Get-LastBlock $lines "[STRATEGY_CONTROLLER]" 30
    $p10b= Get-LastBlock $lines "[PHASE10_AUTOMATION]" 20

    $re="0"; $dm="0"; $pr="0"; $cvb="0"; $cva="0"; $cvr="0"; $rts="0"; $hval="—"
    if ($hrb) {
        if ($hrb -match "redistribution_events=([^\r\n]+)")      { $re  = $Matches[1].Trim() }
        if ($hrb -match "domains_moved=([^\r\n]+)")               { $dm  = $Matches[1].Trim() }
        if ($hrb -match "particles_remapped=([^\r\n]+)")          { $pr  = $Matches[1].Trim() }
        if ($hrb -match "cv_before=([^\r\n]+)")                   { $cvb = $Matches[1].Trim() }
        if ($hrb -match "cv_after=([^\r\n]+)")                    { $cva = $Matches[1].Trim() }
        if ($hrb -match "cv_reduction_percent=([^\r\n]+)")        { $cvr = $Matches[1].Trim() }
        if ($hrb -match "redistribution_time_s=([^\r\n]+)")       { $rts = $Matches[1].Trim() }
        if ($hrb -match "hex_redistribution_validation=([^\r\n]+)") { $hval=$Matches[1].Trim() }
    }
    $cv11="—"
    if ($hab -and ($hab -match "load_imbalance_current=([^\r\n]+)")) { $cv11=$Matches[1].Trim() }
    $ctrl_v="—"; $p12d="—"; $strategy="—"
    if ($scb) {
        if ($scb -match "controller_validation=([^\r\n]+)")  { $ctrl_v  = $Matches[1].Trim() }
        if ($scb -match "phase12_decision=([^\r\n]+)")       { $p12d   = $Matches[1].Trim() }
        if ($scb -match "selected_strategy=([^\r\n]+)")      { $strategy= $Matches[1].Trim() }
    }
    $p12adj="0"
    if ($p10b -and ($p10b -match "phase12_adjustments=([^\r\n]+)")) { $p12adj=$Matches[1].Trim() }

    [PSCustomObject]@{
        np=$np; rt=[math]::Round($rt,3)
        re=$re; dm=$dm; pr=$pr
        cvb=$cvb; cva=$cva; cvr=$cvr; rts=$rts
        cv11=$cv11; p12d=$p12d; strategy=$strategy
        p12adj=$p12adj; ctrl_v=$ctrl_v; hval=$hval
    }
}

Write-Host ""
Write-Host "================================================================"
Write-Host " PHASE 12 HEAVY BENCHMARK  (runs/config=$Runs)"
Write-Host "================================================================"
Write-Host " Executable: $exe"
Write-Host " Ranks:      $($Ranks -join ', ')"
Write-Host " Configs:    A=flat  B=p9+p11+p12  C=p9+p11+p12+p8  D=p9+p10+p11+p12+p8"
Write-Host ""

$allRows = @()
foreach ($np in $Ranks) {
    Write-Host "  [np=$np] A flat..."          -NoNewline; $A = Run-Sim $np @();                           Write-Host " $($A.rt)s"
    Write-Host "  [np=$np] B p9+p11+p12..."    -NoNewline; $B = Run-Sim $np @("--phase9","--phase11","--phase12"); Write-Host " $($B.rt)s"
    Write-Host "  [np=$np] C p9+p11+p12+p8..." -NoNewline; $C = Run-Sim $np @("--phase9","--phase11","--phase12","--phase8"); Write-Host " $($C.rt)s"
    Write-Host "  [np=$np] D full stack..."     -NoNewline; $D = Run-Sim $np @("--phase9","--phase10","--phase11","--phase12","--phase8"); Write-Host " $($D.rt)s"

    foreach ($cfg_info in @(@("A(flat)",$A),@("B(p12)",$B),@("C(p12+p8)",$C),@("D(full)",$D))) {
        $lbl=$cfg_info[0]; $d=$cfg_info[1]
        $delta = if($A.rt-gt 0) {[math]::Round(100*($d.rt-$A.rt)/$A.rt,1)} else {"?"}
        $allRows += [PSCustomObject]@{
            np=$np; cfg=$lbl; rt=$d.rt; delta_pct=$delta
            re=$d.re; dm=$d.dm; pr=$d.pr
            cvb=$d.cvb; cva=$d.cva; cvr=$d.cvr; rts=$d.rts
            cv11=$d.cv11; p12d=$d.p12d; ctrl_v=$d.ctrl_v; hval=$d.hval
        }
    }
}

Write-Host ""
Write-Host "=== PRIMARY METRIC: CV REDUCTION (domain imbalance → rank balance) ==="
Write-Host "Key: cv_before=domain-level CV (Phase 11)  cv_after=rank-level CV (Phase 12)  cvr=reduction%"
Write-Host ""
$allRows | Where-Object {$_.cfg -ne "A(flat)"} |
    Format-Table np, cfg, rt, delta_pct, cvb, cva, cvr, re, dm, pr, hval -AutoSize

Write-Host ""
Write-Host "=== RUNTIME TABLE ==="
$allRows | Format-Table np, cfg, rt, delta_pct -AutoSize

Write-Host ""
Write-Host "=== VALIDATION TABLE ==="
$allRows | Where-Object {$_.cfg -ne "A(flat)"} |
    Format-Table np, cfg, ctrl_v, hval -AutoSize

Write-Host ""
Write-Host "Notes:"
Write-Host "  cv_before  = per-domain load imbalance CV (Phase 11 metric: what Phase 12 was triggered to address)"
Write-Host "  cv_after   = per-rank particle count CV (Phase 12 metric: achieved rank workload balance)"
Write-Host "  cv_reduction% = improvement from domain-level imbalance to rank-level balance"
Write-Host "  domains_moved / particles_remapped = actual domain ownership transfers and particle migrations"
Write-Host "  When cv_reduction=0%: existing domain-rank assignment was already optimal; redistribution had no work to do"
Write-Host "  When cv_reduction>0%: Phase 12 corrected imbalance between domain-level and rank-level particle distribution"
Write-Host "================================================================"
