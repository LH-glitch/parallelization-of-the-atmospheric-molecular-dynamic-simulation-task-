# ============================================================================
# _common.ps1 -- shared helpers for the reproducibility\ script package.
# Dot-sourced by every other script in this folder. No absolute, user-
# specific paths: everything is resolved relative to this file's location.
# ============================================================================

function Get-RepoRoot {
    # This file lives at <repo>\reproducibility\_common.ps1
    return (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
}

function Get-ReleaseExePath {
    $root = Get-RepoRoot
    return Join-Path $root "ConsoleApplication1\x64\Release\ConsoleApplication1.exe"
}

function Get-ExeSha256 {
    param([string]$ExePath = (Get-ReleaseExePath))
    if (-not (Test-Path $ExePath)) { return "N/A (executable not found)" }
    return (Get-FileHash -Path $ExePath -Algorithm SHA256).Hash
}

function Get-GitCommitInfo {
    $root = Get-RepoRoot
    $result = [ordered]@{
        commit_hash    = "N/A"
        commit_date    = "N/A"
        is_dirty       = "N/A"
        dirty_files    = @()
    }
    Push-Location $root
    try {
        $inside = & git rev-parse --is-inside-work-tree 2>$null
        if ($LASTEXITCODE -eq 0 -and $inside -eq "true") {
            $result.commit_hash = (& git rev-parse HEAD 2>$null).Trim()
            $result.commit_date = (& git log -1 --format=%ci 2>$null).Trim()
            $dirty = & git status --porcelain 2>$null
            $result.is_dirty = if ($dirty) { "yes" } else { "no" }
            $result.dirty_files = @($dirty | ForEach-Object { $_.Trim() })
        }
    } finally {
        Pop-Location
    }
    return $result
}

function Get-MachineIdentity {
    $cpu = Get-CimInstance -ClassName Win32_Processor | Select-Object -First 1
    $os  = Get-CimInstance -ClassName Win32_OperatingSystem
    $mem = Get-CimInstance -ClassName Win32_ComputerSystem
    return [ordered]@{
        machine_name       = $env:COMPUTERNAME
        cpu_model          = $cpu.Name.Trim()
        physical_cores     = $cpu.NumberOfCores
        logical_processors = $cpu.NumberOfLogicalProcessors
        total_ram_gb       = [math]::Round($mem.TotalPhysicalMemory / 1GB, 2)
        os_caption         = $os.Caption
        os_version         = $os.Version
        date_time          = (Get-Date -Format o)
    }
}

function Get-MpiexecPath {
    $cmd = Get-Command mpiexec -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    return $null
}

# Runs one repetition of the given executable arguments in a FRESH, ISOLATED
# working directory (a private copy of the exe, no shared checkpoint/AI-memory
# /knowledge-base files from any other run). Returns an object with the output
# path, exit code, and PowerShell-measured wall-clock seconds.
function Invoke-IsolatedRun {
    param(
        [Parameter(Mandatory)][string]$IsolationRoot,
        [Parameter(Mandatory)][string]$RunLabel,
        [Parameter(Mandatory)][int]$Ranks,
        [Parameter(Mandatory)][string[]]$ExeArgs,
        [string[]]$SeedFiles = @(),   # optional: files to copy into the isolated dir before running (e.g. frozen AI memory)
        [string]$SeedFilesSubdir = "output_rank0",
        [hashtable]$ExtraEnv = @{}
    )
    $exe = Get-ReleaseExePath
    if (-not (Test-Path $exe)) { throw "Release executable not found: $exe" }

    $runDir = Join-Path $IsolationRoot $RunLabel
    New-Item -ItemType Directory -Force -Path $runDir | Out-Null
    $localExe = Join-Path $runDir (Split-Path $exe -Leaf)
    Copy-Item $exe $localExe -Force

    if ($SeedFiles.Count -gt 0) {
        $seedDir = Join-Path $runDir $SeedFilesSubdir
        New-Item -ItemType Directory -Force -Path $seedDir | Out-Null
        foreach ($f in $SeedFiles) {
            if (Test-Path $f) { Copy-Item $f (Join-Path $seedDir (Split-Path $f -Leaf)) -Force }
        }
    }

    $outPath = Join-Path $runDir "output.txt"
    $envBackup = @{}
    foreach ($k in $ExtraEnv.Keys) {
        $envBackup[$k] = [System.Environment]::GetEnvironmentVariable($k)
        [System.Environment]::SetEnvironmentVariable($k, $ExtraEnv[$k])
    }

    $argLine = (@("-n", "$Ranks", "`"$localExe`"") + $ExeArgs) -join " "
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = "mpiexec"
    $psi.Arguments = $argLine
    $psi.WorkingDirectory = $runDir
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.UseShellExecute = $false
    $proc = [System.Diagnostics.Process]::Start($psi)
    $stdoutTask = $proc.StandardOutput.ReadToEndAsync()
    $stderrTask = $proc.StandardError.ReadToEndAsync()
    $completed = $proc.WaitForExit(30 * 60 * 1000)
    if (-not $completed) {
        try { & taskkill /PID $proc.Id /T /F 2>&1 | Out-Null } catch {}
    }
    $sw.Stop()
    $stdout = ""; $stderr = ""
    try { $stdout = $stdoutTask.Result } catch {}
    try { $stderr = $stderrTask.Result } catch {}
    ($stdout + "`n" + $stderr) | Set-Content -Path $outPath -Encoding utf8

    foreach ($k in $envBackup.Keys) {
        [System.Environment]::SetEnvironmentVariable($k, $envBackup[$k])
    }

    return [ordered]@{
        label            = $RunLabel
        run_dir          = $runDir
        output_path      = $outPath
        exit_code        = $proc.ExitCode
        completed        = $completed
        wallclock_s      = $sw.Elapsed.TotalSeconds
        command          = "mpiexec $argLine"
    }
}

function Get-FieldFromOutput {
    param([string]$Path, [string]$FieldName)
    $match = Get-Content $Path -Encoding UTF8 -ErrorAction SilentlyContinue |
        Select-String -Pattern "^$FieldName=(.+)$" | Select-Object -Last 1
    if ($match -and $match.Line -match "^$FieldName=(.+)$") { return $Matches[1] }
    return $null
}

function Get-SimulationSeconds {
    param([string]$Path)
    $v = Get-FieldFromOutput -Path $Path -FieldName "simulation_s"
    if ($null -ne $v) { return [double]$v }
    return $null
}

# mean / median / min / max / stddev / CV% / 95% CI (normal approximation,
# t-distribution not needed to justify at n<30 for an honestly-labeled
# approximate interval -- documented as such wherever printed).
function Get-Statistics {
    param([double[]]$Values)
    $n = $Values.Count
    if ($n -eq 0) {
        return [ordered]@{ n=0; mean=0; median=0; min=0; max=0; stddev=0; cv_pct=0; ci95_low=0; ci95_high=0 }
    }
    $mean = ($Values | Measure-Object -Average).Average
    $sorted = $Values | Sort-Object
    $median = if ($n % 2 -eq 1) { $sorted[[int](($n-1)/2)] } else { ($sorted[$n/2 - 1] + $sorted[$n/2]) / 2.0 }
    $min = ($Values | Measure-Object -Minimum).Minimum
    $max = ($Values | Measure-Object -Maximum).Maximum
    $variance = 0.0
    if ($n -gt 1) {
        $sumSq = 0.0
        foreach ($v in $Values) { $sumSq += [math]::Pow($v - $mean, 2) }
        $variance = $sumSq / ($n - 1)
    }
    $stddev = [math]::Sqrt($variance)
    $cv = if ($mean -ne 0) { 100.0 * $stddev / [math]::Abs($mean) } else { 0.0 }
    # 95% CI of the mean using a normal approximation (z=1.96); at small n this
    # is an approximation, not an exact t-interval -- always label it as such.
    $marginOfError = if ($n -gt 1) { 1.96 * $stddev / [math]::Sqrt($n) } else { 0.0 }
    return [ordered]@{
        n         = $n
        mean      = $mean
        median    = $median
        min       = $min
        max       = $max
        stddev    = $stddev
        cv_pct    = $cv
        ci95_low  = $mean - $marginOfError
        ci95_high = $mean + $marginOfError
    }
}

function New-TimestampedDir {
    param([Parameter(Mandatory)][string]$BaseDir, [string]$Prefix = "")
    $ts = Get-Date -Format "yyyyMMdd_HHmmss"
    $dir = Join-Path $BaseDir "$Prefix$ts"
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    return $dir
}
