# benchmark_phase13_heavy.ps1
# Phase 13: Event-Based Global Synchronization — Heavy Benchmark
# Configs: A=flat, B=p9+p13, C=p9+p13+p6b, D=full-stack(p9+p10+p11+p12+p13+p8)
# Usage: .\benchmark_phase13_heavy.ps1 [-Ranks 2,4,8,16] [-Runs 3]

param(
    [int[]]$Ranks = @(2, 4, 8, 16),
    [int]$Runs    = 3
)

$exe = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe"

if (-not (Test-Path $exe)) { Write-Error "Exe not found: $exe"; exit 1 }

function Get-Last($lines, $pat) {
    for ($i = $lines.Count - 1; $i -ge 0; $i--) {
        if ($lines[$i] -match $pat) { return $Matches[1] }
    }
    return "?"
}

function Run-Config($np, $extra, $label) {
    $rts = @(); $sps = @(); $sks = @(); $reds = @(); $ov = @(); $ben = @(); $net = @(); $rec = @()
    $sc_a = @(); $st_a = @()
    for ($r = 1; $r -le $Runs; $r++) {
        $out   = & mpiexec -n $np $exe --debug --auto-hex --summary-only @extra 2>&1
        $lines = $out -split "`n"
        $rts  += [double](Get-Last $lines "total_runtime.*avg=([0-9.]+)")
        if ($extra -contains "--phase13") {
            $sps  += [int](Get-Last $lines "syncs_performed=([0-9]+)")
            $sks  += [int](Get-Last $lines "syncs_skipped=([0-9]+)")
            $reds += [double](Get-Last $lines "event_sync_reduction_percent=([0-9.]+)")
            $ov   += [double](Get-Last $lines "sync_overhead_s=([0-9.]+)")
            $ben  += [double](Get-Last $lines "sync_benefit_s=([0-9.]+)")
            $net  += [double](Get-Last $lines "net_benefit_s=([0-9.]+)")
            $rec  += (Get-Last $lines "phase13_recommendation=(\w+)")
        } else {
            $sc_a += [int](Get-Last $lines "total_sync_calls=([0-9]+)")
            $st_a += [double](Get-Last $lines "flat_sync_time_s=([0-9.]+)")
        }
    }
    $avg_rt  = [math]::Round(($rts  | Measure-Object -Average).Average, 4)
    $min_rt  = [math]::Round(($rts  | Measure-Object -Minimum).Minimum, 4)
    $max_rt  = [math]::Round(($rts  | Measure-Object -Maximum).Maximum, 4)
    $result  = [ordered]@{
        label    = $label
        np       = $np
        runs     = $Runs
        avg_rt   = $avg_rt
        min_rt   = $min_rt
        max_rt   = $max_rt
    }
    if ($extra -contains "--phase13") {
        $result.avg_performed = [math]::Round(($sps  | Measure-Object -Average).Average, 1)
        $result.avg_skipped   = [math]::Round(($sks  | Measure-Object -Average).Average, 1)
        $result.avg_reduction = [math]::Round(($reds | Measure-Object -Average).Average, 2)
        $result.avg_overhead  = [math]::Round(($ov   | Measure-Object -Average).Average, 4)
        $result.avg_benefit   = [math]::Round(($ben  | Measure-Object -Average).Average, 4)
        $result.avg_net       = [math]::Round(($net  | Measure-Object -Average).Average, 4)
        $result.last_rec      = ($rec | Select-Object -Last 1)
    } else {
        $result.avg_sync_calls = [math]::Round(($sc_a | Measure-Object -Average).Average, 1)
        $result.avg_sync_time  = [math]::Round(($st_a | Measure-Object -Average).Average, 6)
    }
    return $result
}

$configs = @(
    @{ label="A_flat";         extra=@() },
    @{ label="B_p9+p13";       extra=@("--phase9","--phase13") },
    @{ label="C_p9+p13+p6b";   extra=@("--phase9","--phase13","--phase6b") },
    @{ label="D_full_stack";   extra=@("--phase9","--phase10","--phase11","--phase12","--phase13","--phase8") }
)

$allResults = @()

Write-Host ""
Write-Host ("=" * 80)
Write-Host "PHASE 13 HEAVY BENCHMARK — $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host "Executable: $exe"
Write-Host "Ranks: $($Ranks -join ', ')   Runs per config: $Runs"
Write-Host ("=" * 80)

foreach ($cfg in $configs) {
    Write-Host ""
    Write-Host "--- Config $($cfg.label) ---"
    foreach ($np in $Ranks) {
        Write-Host "  np=$np  running $Runs x ..." -NoNewline
        $r = Run-Config $np $cfg.extra $cfg.label
        $allResults += $r
        if ($cfg.extra -contains "--phase13") {
            Write-Host ("  avg_rt=$($r.avg_rt)s  [min=$($r.min_rt) max=$($r.max_rt)]" +
                        "  performed=$($r.avg_performed)  skipped=$($r.avg_skipped)" +
                        "  red=$($r.avg_reduction)%  net=$($r.avg_net)s  rec=$($r.last_rec)")
        } else {
            Write-Host ("  avg_rt=$($r.avg_rt)s  [min=$($r.min_rt) max=$($r.max_rt)]" +
                        "  sync_calls=$($r.avg_sync_calls)  sync_time=$($r.avg_sync_time)s")
        }
    }
}

# Build lookup table
$lookup = @{}
foreach ($r in $allResults) { $lookup["$($r.label)_$($r.np)"] = $r }

Write-Host ""
Write-Host ("=" * 80)
Write-Host "TABLE 1: Runtime — Flat Baseline vs. B (p9+p13) vs. D (full stack)"
Write-Host ("-" * 80)
Write-Host ("{0,-4} {1,8} {2,8} {3,8} {4,8} {5,8}" -f "PU","Flat(s)","B(s)","B_Delta%","D(s)","D_Delta%")
Write-Host ("-" * 80)
foreach ($np in $Ranks) {
    $flat = $lookup["A_flat_$np"].avg_rt
    $b    = $lookup["B_p9+p13_$np"].avg_rt
    $d    = $lookup["D_full_stack_$np"].avg_rt
    $bd   = if ($flat -gt 0) { [math]::Round(100*($b-$flat)/$flat,1) } else { "?" }
    $dd   = if ($flat -gt 0) { [math]::Round(100*($d-$flat)/$flat,1) } else { "?" }
    Write-Host ("{0,-4} {1,8} {2,8} {3,8} {4,8} {5,8}" -f $np,$flat,$b,"${bd}%",$d,"${dd}%")
}

Write-Host ""
Write-Host "TABLE 2: Sync Count — Flat vs. Phase 13"
Write-Host ("-" * 80)
Write-Host ("{0,-4} {1,10} {2,10} {3,10} {4,10}" -f "PU","Flat_calls","B_performed","B_skipped","B_reduction%")
Write-Host ("-" * 80)
foreach ($np in $Ranks) {
    $fa = $lookup["A_flat_$np"].avg_sync_calls
    $bp = $lookup["B_p9+p13_$np"].avg_performed
    $bs = $lookup["B_p9+p13_$np"].avg_skipped
    $br = $lookup["B_p9+p13_$np"].avg_reduction
    Write-Host ("{0,-4} {1,10} {2,10} {3,10} {4,10}" -f $np,$fa,$bp,$bs,"${br}%")
}

Write-Host ""
Write-Host "TABLE 3: Sync Cost — Flat vs. Phase 13 Overhead & Benefit"
Write-Host ("-" * 80)
Write-Host ("{0,-4} {1,12} {2,10} {3,10} {4,10} {5,10}" -f "PU","Flat_sync(s)","P13_ovhd(s)","P13_ben(s)","P13_net(s)","Rec")
Write-Host ("-" * 80)
foreach ($np in $Ranks) {
    $fs = $lookup["A_flat_$np"].avg_sync_time
    $ov = $lookup["B_p9+p13_$np"].avg_overhead
    $bn = $lookup["B_p9+p13_$np"].avg_benefit
    $nt = $lookup["B_p9+p13_$np"].avg_net
    $rc = $lookup["B_p9+p13_$np"].last_rec
    Write-Host ("{0,-4} {1,12} {2,10} {3,10} {4,10} {5,10}" -f $np,$fs,$ov,$bn,$nt,$rc)
}

Write-Host ""
Write-Host "TABLE 4: Config C (p9+p13+p6b) vs. D (full stack) — Sync Reduction"
Write-Host ("-" * 80)
Write-Host ("{0,-4} {1,8} {2,8} {3,8} {4,8} {5,8} {6,8}" -f "PU","C_rt(s)","C_red%","C_net(s)","D_rt(s)","D_red%","D_net(s)")
Write-Host ("-" * 80)
foreach ($np in $Ranks) {
    $c = $lookup["C_p9+p13+p6b_$np"]
    $d = $lookup["D_full_stack_$np"]
    Write-Host ("{0,-4} {1,8} {2,8} {3,8} {4,8} {5,8} {6,8}" -f $np,$c.avg_rt,"$($c.avg_reduction)%",$c.avg_net,$d.avg_rt,"$($d.avg_reduction)%",$d.avg_net)
}

Write-Host ""
Write-Host ("=" * 80)
Write-Host "PHASE 13 HEAVY BENCHMARK COMPLETE — $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host ("=" * 80)
