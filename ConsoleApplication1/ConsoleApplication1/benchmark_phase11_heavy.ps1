# benchmark_phase11_heavy.ps1
# Phase 11 Adaptive Hex Refinement/Coarsening — Heavy Benchmark
# Usage:
#   .\benchmark_phase11_heavy.ps1
#   .\benchmark_phase11_heavy.ps1 -Ranks 2,4,8,16
#   .\benchmark_phase11_heavy.ps1 -Runs 3
#
# Tests:
#   A: flat baseline
#   B: --phase9 --phase11
#   C: --phase9 --phase11 --phase8
#   D: --phase9 --phase10 --phase11 --phase8 (full stack)
# Reports: load imbalance CV (before/after), refinement events, runtime.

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

    $hb  = Get-LastBlock $lines "[HEX_ADAPTATION]" 18
    $scb = Get-LastBlock $lines "[STRATEGY_CONTROLLER]" 26
    $p10b= Get-LastBlock $lines "[PHASE10_AUTOMATION]" 18

    $rf="0"; $mg="0"; $ar="0"; $ac="0"; $cv_i="0"; $cv_c="0"; $imp="0.00"; $hval="—"
    if ($hb) {
        if ($hb -match "domains_refined=([^\r\n]+)")         { $rf   = $Matches[1].Trim() }
        if ($hb -match "domains_merged=([^\r\n]+)")          { $mg   = $Matches[1].Trim() }
        if ($hb -match "active_refined_domains=([^\r\n]+)")  { $ar   = $Matches[1].Trim() }
        if ($hb -match "active_coarsened_domains=([^\r\n]+)") { $ac  = $Matches[1].Trim() }
        if ($hb -match "load_imbalance_initial=([^\r\n]+)")  { $cv_i = $Matches[1].Trim() }
        if ($hb -match "load_imbalance_current=([^\r\n]+)")  { $cv_c = $Matches[1].Trim() }
        if ($hb -match "imbalance_improvement_pct=([^\r\n]+)") { $imp= $Matches[1].Trim() }
        if ($hb -match "hex_adaptation_validation=([^\r\n]+)") { $hval=$Matches[1].Trim() }
    }
    $ctrl_v="—"; $hex_bn="—"; $p11_dec="—"; $strategy="—"; $eff="—"
    if ($scb) {
        if ($scb -match "controller_validation=([^\r\n]+)")       { $ctrl_v  = $Matches[1].Trim() }
        if ($scb -match "hex_bottleneck_detected=([^\r\n]+)")     { $hex_bn  = $Matches[1].Trim() }
        if ($scb -match "phase11_decision=([^\r\n]+)")            { $p11_dec = $Matches[1].Trim() }
        if ($scb -match "selected_strategy=([^\r\n]+)")           { $strategy= $Matches[1].Trim() }
        if ($scb -match "controller_effectiveness_score=([^\r\n]+)") { $eff  = $Matches[1].Trim() }
    }
    $p11adj="—"
    if ($p10b) {
        if ($p10b -match "phase11_adjustments=([^\r\n]+)") { $p11adj=$Matches[1].Trim() }
    }
    [PSCustomObject]@{
        np=$np; rt=[math]::Round($rt,3)
        cv_before=$cv_i; cv_after=$cv_c; imp_pct=$imp
        rf_events=$rf; mg_events=$mg; active_r=$ar; active_c=$ac
        hex_bn=$hex_bn; p11_dec=$p11_dec; strategy=$strategy
        eff_score=$eff; p10_p11adj=$p11adj
        ctrl_v=$ctrl_v; hval=$hval
    }
}

Write-Host ""
Write-Host "================================================================"
Write-Host " PHASE 11 HEAVY BENCHMARK  (runs/config=$Runs)"
Write-Host "================================================================"
Write-Host " Executable: $exe"
Write-Host " Ranks:      $($Ranks -join ', ')"
Write-Host " Configs:    A=flat  B=p9+p11  C=p9+p11+p8  D=p9+p10+p11+p8"
Write-Host ""

$flatR=@{}; $all=@()
foreach ($np in $Ranks) {
    Write-Host "  [np=$np] A flat..." -NoNewline
    $A = Run-Sim $np @(); $flatR[$np]=$A.rt; Write-Host " $($A.rt)s"

    Write-Host "  [np=$np] B p9+p11..." -NoNewline
    $B = Run-Sim $np @("--phase9","--phase11"); Write-Host " $($B.rt)s"

    Write-Host "  [np=$np] C p9+p11+p8..." -NoNewline
    $C = Run-Sim $np @("--phase9","--phase11","--phase8"); Write-Host " $($C.rt)s"

    Write-Host "  [np=$np] D p9+p10+p11+p8..." -NoNewline
    $D = Run-Sim $np @("--phase9","--phase10","--phase11","--phase8"); Write-Host " $($D.rt)s"

    $all += [PSCustomObject]@{ np=$np; cfg="A(flat)"; rt=$A.rt; cv_before="—"; cv_after="—"; imp="—"; rf="—"; mg="—"; hex_bn="—"; strategy="—"; ctrl_v="—"; hval="—" }
    foreach ($cfg_data in @(@("B(p11)",$B),@("C(p11+p8)",$C),@("D(full)",$D))) {
        $lbl=$cfg_data[0]; $d=$cfg_data[1]
        $dlt = if($A.rt -gt 0) { [math]::Round(100*($d.rt-$A.rt)/$A.rt,1) } else {"?"}
        $all += [PSCustomObject]@{
            np=$np; cfg=$lbl; rt=$d.rt; delta_pct=$dlt
            cv_before=$d.cv_before; cv_after=$d.cv_after; imp=$d.imp_pct
            rf=$d.rf_events; mg=$d.mg_events
            hex_bn=$d.hex_bn; strategy=$d.strategy; ctrl_v=$d.ctrl_v; hval=$d.hval
        }
    }
}

Write-Host ""
Write-Host "=== LOAD IMBALANCE TABLE (primary Phase 11 metric) ==="
Write-Host "Key: cv_before = CV at first eval window  cv_after = CV at final window  imp = improvement %"
Write-Host ""
$all | Where-Object {$_.cfg -ne "A(flat)"} |
    Format-Table np, cfg, rt, delta_pct, cv_before, cv_after, imp, rf, mg, hex_bn, strategy -AutoSize

Write-Host ""
Write-Host "=== VALIDATION TABLE ==="
$all | Where-Object {$_.cfg -ne "A(flat)"} |
    Format-Table np, cfg, ctrl_v, hval -AutoSize

Write-Host ""
Write-Host "Notes:"
Write-Host "  cv_before / cv_after: std_dev/mean of particle counts across domains (lower = better balanced)"
Write-Host "  imp: imbalance_improvement_pct — will be 0% for virtual refinement (no particle redistribution)"
Write-Host "  rf / mg: domains_refined / domains_merged (virtual refinement events)"
Write-Host "  hex_bn: was load-imbalance bottleneck detected? (CV > 0.20 threshold)"
Write-Host "  Phase 11 benefit: ghost-zone coupling (protects hot domains, shrinks cold domain zones)"
Write-Host "  For true particle redistribution: future full MPI topology splitting required"
Write-Host "================================================================"
