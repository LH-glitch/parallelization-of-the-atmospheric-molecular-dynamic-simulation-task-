# Reproducibility Package

Scripts in this folder locate the repository automatically relative to their
own location (`$PSScriptRoot\..`) -- no absolute, machine-specific paths are
used anywhere. Run everything from PowerShell, from anywhere inside or
outside the repo; each script resolves its own paths.

## 1. Quick review (a reviewer / teacher checking the project works)

```powershell
powershell -ExecutionPolicy Bypass -File ".\reproducibility\check_requirements.ps1"
powershell -ExecutionPolicy Bypass -File ".\reproducibility\run_quick_validation.ps1"
```

Takes well under a minute. Prints PASS/FAIL plus the standard validation
markers (`integration_ok`, `determinism_valid`, `runtime_ai_manager_validation`,
`rank_consistency_failures`, `physics_unchanged`).

## 2. Full heavy 3-mode reproduction (Off / Manual / AI)

```powershell
powershell -ExecutionPolicy Bypass -File ".\reproducibility\run_heavy_3mode.ps1" `
    -PUs 4 -ThreadsPerRank 4 -Particles 50000 -Steps 1000 -Domains 512 -Seed 42 -Repetitions 5
```

Every repetition of every mode runs in its own fresh, isolated working
directory (its own copy of the executable, no shared checkpoint/AI-memory/
knowledge-base files between repetitions or between modes). Results go to a
new timestamped folder under `reproducibility\results\` every run --
earlier results are never overwritten. Prints mean/median/min/max/stddev/CV
and the three separated benefit comparisons (manual vs off, AI vs manual,
AI vs off).

## 3. Known-good improvement claim

```powershell
powershell -ExecutionPolicy Bypass -File ".\reproducibility\run_known_good_improvement.ps1"
```

Runs the specific baseline-vs-optimized comparison that Task 9 validated
(5+ repetitions each side). Prints `improvement_not_statistically_proven=yes`
instead of an improvement percentage if the collected data doesn't clear a
basic non-overlapping-confidence-interval-plus-noise-margin bar.

## 4. Scaling matrix

```powershell
powershell -ExecutionPolicy Bypass -File ".\reproducibility\run_scaling_matrix.ps1" `
    -PUs 2,4,8,16,32,64 -ThreadsPerRank 1 -Particles 200000 -Steps 1000 -Domains 1024 `
    -Mode Manual -Repetitions 3
```

Accepts any PU list, including counts above 16 -- the script does not cap
rank counts (see Part 7's audit in `FINAL_REPRODUCIBILITY_REPORT.txt`). It
warns, but does not refuse, when the requested rank count oversubscribes
this machine's logical processors; oversubscribed results are labeled as
such and are not multi-node evidence.

## 5. Large-PU / multi-node templates

```powershell
powershell -ExecutionPolicy Bypass -File ".\reproducibility\run_multi_node.ps1" -TargetRanks 32
powershell -ExecutionPolicy Bypass -File ".\reproducibility\run_multi_node.ps1" -TargetRanks 64
powershell -ExecutionPolicy Bypass -File ".\reproducibility\run_multi_node.ps1" -TargetRanks 128
```

Generates an MS-MPI host-file template and documents cluster requirements
(identical executable per node, MS-MPI install, firewall, credentials,
shared paths). **This does not execute a real multi-node job** -- see
`VALIDATION_STATUS.md`. A Linux/OpenMPI template is also provided in
`run_scaling_linux.sh`, which documents that a Linux build does not exist
yet and must be produced first.

## 6. Tested vs. untested configurations

| Aspect | Status |
|---|---|
| 2 / 4 / 8 / 16 MPI ranks on the development workstation | Validated with real runs |
| 32 / 64 / 128 / 256 ranks | Configuration/launch-path tests only; see `VALIDATION_STATUS.md` |
| Multi-node execution | Template only (`run_multi_node.ps1`), not executed |
| Linux/OpenMPI build | Template only (`run_scaling_linux.sh`), no Linux build exists yet |

See `VALIDATION_STATUS.md` for the full table and `FINAL_REPRODUCIBILITY_REPORT.txt`
for the complete Task 9 investigation this package is built on.
