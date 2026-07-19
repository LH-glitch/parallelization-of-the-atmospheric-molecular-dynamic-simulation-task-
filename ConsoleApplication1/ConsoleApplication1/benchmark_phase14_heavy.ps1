# benchmark_phase14_heavy.ps1
# Phase 14: Dynamic Helper Processing Units — Heavy Benchmark
# Configs: A=flat, B=p9+p14, C=p9+p14+p13, D=full-stack(p9+p10+p11+p12+p13+p14+p8)
# Usage: .\benchmark_phase14_heavy.ps1 [-Ranks 2,4,8,16] [-Runs 3]

param(
    [int[]]$Ranks = @(2, 4, 8, 16),
    [int]$Runs    = 3
)

$exe = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe"
if (-not (Test-Path $exe)) { Write-Error "Exe not found: $exe"; exit 1 }

function GetLast($lines, $pat) {
    for ($i = $lines.Count - 1; $i -ge 0; $i--) {
        if ($lines[$i] -match $pat) { return $Matches[1] }
    }
    return "?"
}

function Run-Config($np, $extra, $label) {
    $rts=@(); $reqs=@(); $asgns=@(); $ovs=@(); $bens=@(); $nets=@()
    $comps=@(); $mtss=@(); $erss=@(); $recs=@(); $vals=@()
    for ($r=1; $r-le $Runs; $r++) {
        $out   = & mpiexec -n $np $exe --debug --auto-hex --summary-only @extra 2>&1
        $lines = $out -split "`n"
        $rts  += [double](GetLast $lines "total_runtime.*avg=([0-9.]+)")
        if ($extra -contains "--phase14") {
            $reqs  += [int](GetLast $lines "helper_requests=([0-9]+)")
            $asgns += [int](GetLast $lines "helper_assignments=([0-9]+)")
            $ovs   += [double](GetLast $lines "helper_overhead_s=([0-9.]+)")
            $bens  += [double](GetLast $lines "helper_benefit_s=([0-9.]+)")
            $nets  += [double](GetLast $lines "net_benefit_s=(-?[0-9.]+)")
            $comps += [double](GetLast $lines "current_component_percent=([0-9.]+)")
            $mtss  += [double](GetLast $lines "maximum_theoretical_speedup=([0-9.]+)")
            $erss  += [double](GetLast $lines "expected_realistic_speedup=([0-9.]+)")
            $recs  += (GetLast $lines "phase14_recommendation=([a-z0-9_]+)")
            $vals  += (GetLast $lines "helper_validation=(yes|NO)")
        }
    }
    $avg_rt  = [math]::Round(($rts  | Measure-Object -Average).Average, 4)
    $min_rt  = [math]::Round(($rts  | Measure-Object -Minimum).Minimum, 4)
    $max_rt  = [math]::Round(($rts  | Measure-Object -Maximum).Maximum, 4)
    $result  = [ordered]@{
        label   = $label; np=$np; runs=$Runs
        avg_rt=$avg_rt; min_rt=$min_rt; max_rt=$max_rt
    }
    if ($extra -contains "--phase14") {
        $result.avg_req    = [math]::Round(($reqs  | Measure-Object -Average).Average, 1)
        $result.avg_asgn   = [math]::Round(($asgns | Measure-Object -Average).Average, 1)
        $result.avg_ov     = [math]::Round(($ovs   | Measure-Object -Average).Average, 4)
        $result.avg_ben    = [math]::Round(($bens  | Measure-Object -Average).Average, 4)
        $result.avg_net    = [math]::Round(($nets  | Measure-Object -Average).Average, 4)
        $result.avg_comp   = [math]::Round(($comps | Measure-Object -Average).Average, 2)
        $result.avg_mts    = [math]::Round(($mtss  | Measure-Object -Average).Average, 4)
        $result.avg_ers    = [math]::Round(($erss  | Measure-Object -Average).Average, 4)
        $result.last_rec   = ($recs | Select-Object -Last 1)
        $result.last_val   = ($vals | Select-Object -Last 1)
    }
    return $result
}

$configs = @(
    @{ label="A_flat";       extra=@() },
    @{ label="B_p9+p14";     extra=@("--phase9","--phase14") },
    @{ label="C_p9+p14+p13"; extra=@("--phase9","--phase14","--phase13") },
    @{ label="D_full_stack";  extra=@("--phase9","--phase10","--phase11","--phase12","--phase13","--phase14","--phase8") }
)

$allResults = @()

Write-Host ""
Write-Host ("=" * 90)
Write-Host "PHASE 14 HEAVY BENCHMARK — $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host "Executable: $exe"
Write-Host "Ranks: $($Ranks -join ', ')   Runs per config: $Runs"
Write-Host ("=" * 90)

foreach ($cfg in $configs) {
    Write-Host ""; Write-Host "--- Config $($cfg.label) ---"
    foreach ($np in $Ranks) {
        Write-Host "  np=$np  running $Runs × ..." -NoNewline
        $r = Run-Config $np $cfg.extra $cfg.label
        $allResults += $r
        if ($cfg.extra -contains "--phase14") {
            Write-Host ("  avg_rt=$($r.avg_rt)s [$($r.min_rt)-$($r.max_rt)]" +
                "  req=$($r.avg_req)  asgn=$($r.avg_asgn)  comp=$($r.avg_comp)%" +
                "  mts=$($r.avg_mts)x  ers=$($r.avg_ers)x" +
                "  ov=$($r.avg_ov)s  ben=$($r.avg_ben)s  net=$($r.avg_net)s" +
                "  rec=$($r.last_rec)  val=$($r.last_val)")
        } else {
            Write-Host ("  avg_rt=$($r.avg_rt)s [$($r.min_rt)-$($r.max_rt)]")
        }
    }
}

$lookup = @{}
foreach ($r in $allResults) { $lookup["$($r.label)_$($r.np)"] = $r }

Write-Host ""
Write-Host ("=" * 90)
Write-Host "TABLE 1: Theoretical Analysis — Amdahl Imbalance Estimates"
Write-Host ("-" * 90)
Write-Host ("{0,-4} {1,10} {2,12} {3,12} {4,14}" -f "PU","Comp%(avg)","MaxTheo×(avg)","RealExp×(avg)","Implication")
Write-Host ("-" * 90)
foreach ($np in $Ranks) {
    $b = $lookup["B_p9+p14_$np"]
    $impl = if ($b.avg_comp -lt 2.0) { "minimal_imbalance" } elseif ($b.avg_comp -lt 10.0) { "moderate_imbalance" } else { "significant_imbalance" }
    Write-Host ("{0,-4} {1,10} {2,12} {3,12} {4,14}" -f $np,$b.avg_comp,$b.avg_mts,$b.avg_ers,$impl)
}

Write-Host ""
Write-Host "TABLE 2: Runtime — Flat vs. B (p9+p14)"
Write-Host ("-" * 90)
Write-Host ("{0,-4} {1,8} {2,8} {3,8} {4,10} {5,12}" -f "PU","Flat(s)","B(s)","Delta%","Helpers","Net(s)")
Write-Host ("-" * 90)
foreach ($np in $Ranks) {
    $a=$lookup["A_flat_$np"]; $b=$lookup["B_p9+p14_$np"]
    $d=if($a.avg_rt-gt 0){[math]::Round(100*($b.avg_rt-$a.avg_rt)/$a.avg_rt,1)} else{"?"}
    Write-Host ("{0,-4} {1,8} {2,8} {3,8} {4,10} {5,12}" -f $np,$a.avg_rt,$b.avg_rt,"${d}%","$($b.avg_req)req/$($b.avg_asgn)asgn",$b.avg_net)
}

Write-Host ""
Write-Host "TABLE 3: Helper Overhead vs Benefit"
Write-Host ("-" * 90)
Write-Host ("{0,-4} {1,12} {2,12} {3,12} {4,20}" -f "PU","Overhead(s)","Benefit(s)","Net(s)","Recommendation")
Write-Host ("-" * 90)
foreach ($np in $Ranks) {
    $b = $lookup["B_p9+p14_$np"]
    Write-Host ("{0,-4} {1,12} {2,12} {3,12} {4,20}" -f $np,$b.avg_ov,$b.avg_ben,$b.avg_net,$b.last_rec)
}

Write-Host ""
Write-Host "TABLE 4: Full-Stack D (all phases) vs. Flat"
Write-Host ("-" * 90)
Write-Host ("{0,-4} {1,8} {2,8} {3,8} {4,10} {5,12} {6,12} {7,8}" -f "PU","Flat(s)","D(s)","Delta%","Req/Asgn","Comp%","Net(s)","Rec")
Write-Host ("-" * 90)
foreach ($np in $Ranks) {
    $a=$lookup["A_flat_$np"]; $d=$lookup["D_full_stack_$np"]
    $delta=if($a.avg_rt-gt 0){[math]::Round(100*($d.avg_rt-$a.avg_rt)/$a.avg_rt,1)} else{"?"}
    Write-Host ("{0,-4} {1,8} {2,8} {3,8} {4,10} {5,12} {6,12} {7,8}" -f $np,$a.avg_rt,$d.avg_rt,"${delta}%","$($d.avg_req)/$($d.avg_asgn)",$d.avg_comp,$d.avg_net,$d.last_rec)
}

Write-Host ""
Write-Host ("=" * 90)
Write-Host "PHASE 14 HEAVY BENCHMARK COMPLETE — $(Get-Date -Format 'yyyy-MM-dd HH:mm')"
Write-Host ("=" * 90)
