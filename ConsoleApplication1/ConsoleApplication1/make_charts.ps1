# ============================================================================
# make_charts.ps1 -- Task 6 final submission: generate PNG performance charts
# using .NET System.Drawing (no external plotting library available in this
# environment -- no admin rights, no working Python/matplotlib install).
# Produces the 9 required submission graphs from already-collected benchmark
# data (hardcoded below, sourced from Tasks 1-5's completed result files --
# see final_report.md for exact source-file citations for every value).
# ============================================================================
Add-Type -AssemblyName System.Drawing

$OutDir = "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\Final_Submission\graphs"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$W = 900; $H = 600
$MarginL = 90; $MarginR = 40; $MarginT = 70; $MarginB = 90
$PlotW = $W - $MarginL - $MarginR
$PlotH = $H - $MarginT - $MarginB

$ColorBG    = [System.Drawing.Color]::White
$ColorAxis  = [System.Drawing.Color]::Black
$ColorGrid  = [System.Drawing.Color]::FromArgb(230,230,230)
$SeriesColors = @(
    [System.Drawing.Color]::FromArgb(31,119,180),
    [System.Drawing.Color]::FromArgb(214,39,40),
    [System.Drawing.Color]::FromArgb(44,160,44),
    [System.Drawing.Color]::FromArgb(255,127,14),
    [System.Drawing.Color]::FromArgb(148,103,189)
)

function New-LineChart {
    param(
        [string]$Title, [string]$XLabel, [string]$YLabel,
        [double[]]$XVals, [hashtable]$Series, [string]$OutFile,
        [double]$YMinOverride = [double]::NaN, [double]$YMaxOverride = [double]::NaN,
        [switch]$LogX
    )
    $bmp = New-Object System.Drawing.Bitmap $W,$H
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.TextRenderingHint = [System.Drawing.Text.TextRenderingHint]::AntiAlias
    $g.Clear($ColorBG)

    $allY = @()
    foreach ($k in $Series.Keys) { $allY += $Series[$k] }
    $yMin = if ([double]::IsNaN($YMinOverride)) { ($allY | Measure-Object -Minimum).Minimum } else { $YMinOverride }
    $yMax = if ([double]::IsNaN($YMaxOverride)) { ($allY | Measure-Object -Maximum).Maximum } else { $YMaxOverride }
    if ($yMin -eq $yMax) { $yMax = $yMin + 1 }
    $yPad = ($yMax - $yMin) * 0.1
    $yMin = [Math]::Max(0, $yMin - $yPad)
    $yMax = $yMax + $yPad

    $xMin = ($XVals | Measure-Object -Minimum).Minimum
    $xMax = ($XVals | Measure-Object -Maximum).Maximum

    function MapX([double]$x) {
        if ($LogX) {
            $lx = [Math]::Log($x, 2); $lMin = [Math]::Log($xMin, 2); $lMax = [Math]::Log($xMax, 2)
            return $MarginL + ($lx - $lMin) / ($lMax - $lMin) * $PlotW
        }
        return $MarginL + ($x - $xMin) / ($xMax - $xMin) * $PlotW
    }
    function MapY([double]$y) {
        return $MarginT + $PlotH - ($y - $yMin) / ($yMax - $yMin) * $PlotH
    }

    $penAxis = New-Object System.Drawing.Pen($ColorAxis, 2)
    $penGrid = New-Object System.Drawing.Pen($ColorGrid, 1)
    $fontTitle = New-Object System.Drawing.Font("Segoe UI", 16, [System.Drawing.FontStyle]::Bold)
    $fontLabel = New-Object System.Drawing.Font("Segoe UI", 11)
    $fontTick  = New-Object System.Drawing.Font("Segoe UI", 9)
    $brushText = [System.Drawing.Brushes]::Black

    # gridlines + y ticks
    for ($i = 0; $i -le 5; $i++) {
        $yv = $yMin + ($yMax - $yMin) * $i / 5.0
        $py = MapY $yv
        $g.DrawLine($penGrid, $MarginL, $py, $MarginL + $PlotW, $py)
        $lbl = "{0:N2}" -f $yv
        $sz = $g.MeasureString($lbl, $fontTick)
        $g.DrawString($lbl, $fontTick, $brushText, [float]($MarginL - $sz.Width - 8), [float]($py - $sz.Height/2))
    }

    # axes
    $g.DrawLine($penAxis, $MarginL, $MarginT, $MarginL, $MarginT + $PlotH)
    $g.DrawLine($penAxis, $MarginL, $MarginT + $PlotH, $MarginL + $PlotW, $MarginT + $PlotH)

    # x ticks
    foreach ($xv in $XVals) {
        $px = MapX $xv
        $g.DrawLine($penAxis, $px, $MarginT + $PlotH, $px, $MarginT + $PlotH + 6)
        $lbl = "$xv"
        $sz = $g.MeasureString($lbl, $fontTick)
        $g.DrawString($lbl, $fontTick, $brushText, [float]($px - $sz.Width/2), [float]($MarginT + $PlotH + 10))
    }

    # series
    $ci = 0
    $legendY = $MarginT
    foreach ($name in $Series.Keys) {
        $yv = $Series[$name]
        $color = $SeriesColors[$ci % $SeriesColors.Length]
        $pen = New-Object System.Drawing.Pen($color, 3)
        $brush = New-Object System.Drawing.SolidBrush($color)
        for ($i = 0; $i -lt $XVals.Length - 1; $i++) {
            $x1 = MapX $XVals[$i]; $y1 = MapY $yv[$i]
            $x2 = MapX $XVals[$i+1]; $y2 = MapY $yv[$i+1]
            $g.DrawLine($pen, $x1, $y1, $x2, $y2)
        }
        for ($i = 0; $i -lt $XVals.Length; $i++) {
            $x1 = MapX $XVals[$i]; $y1 = MapY $yv[$i]
            $g.FillEllipse($brush, [float]($x1-4), [float]($y1-4), 8, 8)
        }
        # legend entry
        $legX = $MarginL + $PlotW - 220
        $g.FillRectangle($brush, $legX, $legendY, 14, 14)
        $g.DrawString($name, $fontTick, $brushText, [float]($legX + 20), [float]$legendY)
        $legendY += 20
        $ci++
    }

    # title / axis labels
    $tsz = $g.MeasureString($Title, $fontTitle)
    $g.DrawString($Title, $fontTitle, $brushText, [float](($W - $tsz.Width)/2), 15)
    $xsz = $g.MeasureString($XLabel, $fontLabel)
    $g.DrawString($XLabel, $fontLabel, $brushText, [float](($W - $xsz.Width)/2), [float]($H - 30))
    $gs = $g.Save()
    $g.TranslateTransform(20, [float]($MarginT + $PlotH/2))
    $g.RotateTransform(-90)
    $ysz = $g.MeasureString($YLabel, $fontLabel)
    $g.DrawString($YLabel, $fontLabel, $brushText, [float](-$ysz.Width/2), 0)
    $g.Restore($gs)

    $bmp.Save("$OutDir\$OutFile", [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()
    Write-Output "Wrote $OutDir\$OutFile"
}

function New-BarChart {
    param(
        [string]$Title, [string]$XLabel, [string]$YLabel,
        [string[]]$Categories, [hashtable]$Series, [string]$OutFile
    )
    $bmp = New-Object System.Drawing.Bitmap $W,$H
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $g.Clear($ColorBG)

    $allY = @()
    foreach ($k in $Series.Keys) { $allY += $Series[$k] }
    $yMax = (($allY | Measure-Object -Maximum).Maximum) * 1.15
    $yMin = 0

    function MapY([double]$y) { return $MarginT + $PlotH - ($y - $yMin) / ($yMax - $yMin) * $PlotH }

    $penAxis = New-Object System.Drawing.Pen($ColorAxis, 2)
    $penGrid = New-Object System.Drawing.Pen($ColorGrid, 1)
    $fontTitle = New-Object System.Drawing.Font("Segoe UI", 16, [System.Drawing.FontStyle]::Bold)
    $fontLabel = New-Object System.Drawing.Font("Segoe UI", 11)
    $fontTick  = New-Object System.Drawing.Font("Segoe UI", 9)
    $brushText = [System.Drawing.Brushes]::Black

    for ($i = 0; $i -le 5; $i++) {
        $yv = $yMin + ($yMax - $yMin) * $i / 5.0
        $py = MapY $yv
        $g.DrawLine($penGrid, $MarginL, $py, $MarginL + $PlotW, $py)
        $lbl = "{0:N1}" -f $yv
        $sz = $g.MeasureString($lbl, $fontTick)
        $g.DrawString($lbl, $fontTick, $brushText, [float]($MarginL - $sz.Width - 8), [float]($py - $sz.Height/2))
    }
    $g.DrawLine($penAxis, $MarginL, $MarginT, $MarginL, $MarginT + $PlotH)
    $g.DrawLine($penAxis, $MarginL, $MarginT + $PlotH, $MarginL + $PlotW, $MarginT + $PlotH)

    $nCat = $Categories.Length
    $nSeries = $Series.Keys.Count
    $groupW = $PlotW / $nCat
    $barW = ($groupW * 0.7) / $nSeries

    for ($c = 0; $c -lt $nCat; $c++) {
        $groupX0 = $MarginL + $c * $groupW + $groupW * 0.15
        $ci = 0
        foreach ($name in $Series.Keys) {
            $yv = $Series[$name][$c]
            $color = $SeriesColors[$ci % $SeriesColors.Length]
            $brush = New-Object System.Drawing.SolidBrush($color)
            $x0 = $groupX0 + $ci * $barW
            $y0 = MapY $yv
            $g.FillRectangle($brush, [float]$x0, [float]$y0, [float]($barW*0.9), [float]($MarginT + $PlotH - $y0))
            $ci++
        }
        $lbl = $Categories[$c]
        $sz = $g.MeasureString($lbl, $fontTick)
        $g.DrawString($lbl, $fontTick, $brushText, [float]($MarginL + $c*$groupW + $groupW/2 - $sz.Width/2), [float]($MarginT + $PlotH + 10))
    }

    $legendY = $MarginT
    $ci = 0
    foreach ($name in $Series.Keys) {
        $color = $SeriesColors[$ci % $SeriesColors.Length]
        $brush = New-Object System.Drawing.SolidBrush($color)
        $legX = $MarginL + $PlotW - 220
        $g.FillRectangle($brush, $legX, $legendY, 14, 14)
        $g.DrawString($name, $fontTick, $brushText, [float]($legX + 20), [float]$legendY)
        $legendY += 20
        $ci++
    }

    $tsz = $g.MeasureString($Title, $fontTitle)
    $g.DrawString($Title, $fontTitle, $brushText, [float](($W - $tsz.Width)/2), 15)
    $xsz = $g.MeasureString($XLabel, $fontLabel)
    $g.DrawString($XLabel, $fontLabel, $brushText, [float](($W - $xsz.Width)/2), [float]($H - 30))
    $gs = $g.Save()
    $g.TranslateTransform(20, [float]($MarginT + $PlotH/2))
    $g.RotateTransform(-90)
    $ysz = $g.MeasureString($YLabel, $fontLabel)
    $g.DrawString($YLabel, $fontLabel, $brushText, [float](-$ysz.Width/2), 0)
    $g.Restore($gs)

    $bmp.Save("$OutDir\$OutFile", [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()
    Write-Output "Wrote $OutDir\$OutFile"
}

# ---------------------------------------------------------------------------
# DATA (all sourced from Tasks 1-5 completed benchmark result files;
# see final_report.md Section 12 for exact source-file citations)
# ---------------------------------------------------------------------------
$PUs = @(2,4,8,16)
$SimRuntime   = @(76.03, 48.55, 46.69, 74.57)
$E2ERuntime   = @(76.40, 49.05, 47.51, 76.50)
$ForceTime    = @(17.48, 9.678, 7.588, 5.404)
$GhostTime    = @(40.24, 24.31, 23.31, 32.08)
$MigTime      = @(5.221, 3.858, 4.729, 18.17)
$SyncTime     = @(0.06094, 0.1449, 0.1562, 3.23)
$CpuUtil      = @(97.52, 97.61, 93.91, 84.16)
$GhostWaitPct = @(0.24, 1.26, 4.28, 21.06)

# Speedup / efficiency relative to 2 PU baseline (no 1-PU run exists in this
# matrix; NOT normalized to a fabricated serial baseline)
$Speedup = @()
$Efficiency = @()
for ($i = 0; $i -lt $PUs.Length; $i++) {
    $s = $SimRuntime[0] / $SimRuntime[$i]
    $Speedup += $s
    $Efficiency += ($s / ($PUs[$i] / $PUs[0])) * 100.0
}

# 1. Simulation runtime vs PU
New-LineChart -Title "Simulation Runtime vs MPI PUs (513 domains, heavy, seed 42)" `
    -XLabel "MPI PUs (log2 scale)" -YLabel "Simulation runtime (s)" `
    -XVals $PUs -Series @{ "Simulation runtime (s)" = $SimRuntime } `
    -OutFile "01_simulation_runtime_vs_pu.png" -LogX

# 2. End-to-end runtime vs PU
New-LineChart -Title "End-to-End Runtime vs MPI PUs (513 domains, heavy, seed 42)" `
    -XLabel "MPI PUs (log2 scale)" -YLabel "End-to-end runtime (s)" `
    -XVals $PUs -Series @{ "End-to-end runtime (s)" = $E2ERuntime } `
    -OutFile "02_end_to_end_runtime_vs_pu.png" -LogX

# 3. Component times vs PU
New-LineChart -Title "Component Time vs MPI PUs (avg across ranks)" `
    -XLabel "MPI PUs (log2 scale)" -YLabel "Time (s)" `
    -XVals $PUs -Series ([ordered]@{
        "Force compute (s)" = $ForceTime
        "Ghost exchange (s)" = $GhostTime
        "Migration (s)" = $MigTime
        "Sync barriers (s)" = $SyncTime
    }) -OutFile "03_component_times_vs_pu.png" -LogX

# 4. Speedup vs PU (relative to 2 PU baseline -- no 1-PU datapoint exists)
New-LineChart -Title "Speedup vs MPI PUs (relative to 2-PU baseline)" `
    -XLabel "MPI PUs (log2 scale)" -YLabel "Speedup (relative to 2 PU)" `
    -XVals $PUs -Series @{ "Speedup (sim. runtime)" = $Speedup } `
    -OutFile "04_speedup_vs_pu.png" -LogX -YMinOverride 0

# 5. Parallel efficiency vs PU
New-LineChart -Title "Parallel Efficiency vs MPI PUs (relative to 2-PU baseline)" `
    -XLabel "MPI PUs (log2 scale)" -YLabel "Parallel efficiency (%)" `
    -XVals $PUs -Series @{ "Efficiency (%)" = $Efficiency } `
    -OutFile "05_parallel_efficiency_vs_pu.png" -LogX -YMinOverride 0 -YMaxOverride 105

# 6. CPU utilization vs PU
New-LineChart -Title "Per-Rank CPU Utilization vs MPI PUs" `
    -XLabel "MPI PUs (log2 scale)" -YLabel "CPU utilization (%, mean across ranks)" `
    -XVals $PUs -Series @{ "CPU utilization (%)" = $CpuUtil } `
    -OutFile "06_cpu_utilization_vs_pu.png" -LogX -YMinOverride 0 -YMaxOverride 105

# 7. MPI ghost-wait percentage vs PU
New-LineChart -Title "Ghost-Exchange MPI-Wait Percentage vs MPI PUs" `
    -XLabel "MPI PUs (log2 scale)" -YLabel "MPI-wait (% of ghost-exchange time)" `
    -XVals $PUs -Series @{ "MPI-wait (%)" = $GhostWaitPct } `
    -OutFile "07_ghost_mpi_wait_pct_vs_pu.png" -LogX -YMinOverride 0

# 8. Fixed domains 256 vs 513 (baseline runtime, 8PU x 2T, from controlled_fixed_domain benchmark)
New-BarChart -Title "Fixed-Domain Baseline Runtime: 256 vs 513 Domains (8 PU x 2T)" `
    -XLabel "Domain count" -YLabel "Runtime (s)" `
    -Categories @("256 domains","513 domains") `
    -Series ([ordered]@{
        "Simulation runtime (s)" = @(71.555504, 59.756794)
        "End-to-end runtime (s)" = @(72.812408, 61.218175)
    }) -OutFile "08_domains_256_vs_513.png"

# 9. Baseline vs cold/learned/frozen AI at 513 domains (8PU x 2T)
New-BarChart -Title "Baseline vs AI Configurations at 513 Domains (8 PU x 2T, simulation runtime)" `
    -XLabel "Configuration" -YLabel "Simulation runtime (s)" `
    -Categories @("Baseline","Cold AI","Learned AI","Frozen (mean of 3)") `
    -Series ([ordered]@{
        "Simulation runtime (s)" = @(59.756794, 59.749343, 57.316750, 58.5336)
    }) -OutFile "09_baseline_vs_ai_513domains.png"

Write-Output "All charts generated."
