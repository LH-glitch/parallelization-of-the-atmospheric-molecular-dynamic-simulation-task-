# Self-Optimizing Distributed Simulation Platform

A deterministic hybrid MPI/OpenMP platform for adaptive atmospheric molecular-dynamics simulations.

## Authors

- Loay Khdere
- Mohamed Yasen

Braude College of Engineering
Supervisor: Dr. Zkharia Frankel

## Technologies

- C++17
- Microsoft MPI
- OpenMP
- Visual Studio
- Hexagonal domain decomposition
- RuntimeAIManager
- Q-learning and persistent AI memory

## Project Contents

- ConsoleApplication1/ - complete C++ source code
- docs/ - Phase A book, Phase B book and poster
- demo/ - runnable project demonstration
- reproducibility/ - independent reproduction, scaling and validation scripts (Task 9)
- Final_Submission/ - reports, tables and graphs
- Benchmark directories - performance and validation results

## Run the Demo

Open PowerShell in the repository folder and run:

powershell -ExecutionPolicy Bypass -File ".\demo\run_demo.ps1"

## Reproducibility Package

For an independently reproducible validation of this project's results, use
the scripts in `reproducibility\` (see `reproducibility\README.md` for full
details).

Quick validation (under a minute, checks the build works and passes all
correctness markers):

```powershell
powershell -ExecutionPolicy Bypass -File ".\reproducibility\run_quick_validation.ps1"
```

Heavy three-mode reproduction (everything off vs. manual solutions vs.
corrected AI, with repeated, isolated-process measurements):

```powershell
powershell -ExecutionPolicy Bypass -File ".\reproducibility\run_heavy_3mode.ps1" `
    -PUs 4 `
    -ThreadsPerRank 4 `
    -Particles 50000 `
    -Steps 1000 `
    -Domains 512 `
    -Seed 42 `
    -Repetitions 5
```

Scaling matrix across MPI rank counts (not capped at 16 -- see
`reproducibility\VALIDATION_STATUS.md` for which rank counts have actually
been executed on real hardware versus configuration-tested only):

```powershell
powershell -ExecutionPolicy Bypass -File ".\reproducibility\run_scaling_matrix.ps1" `
    -PUs 2,4,8,16,32,64 `
    -ThreadsPerRank 1 `
    -Particles 200000 `
    -Steps 1000 `
    -Domains 1024 `
    -Mode Manual `
    -Repetitions 3
```

## Successful Validation Markers

- integration_ok=yes
- determinism_valid=yes
- runtime_ai_manager_validation=yes
- rank_consistency_failures=0
- physics_unchanged=yes

## Recommended Configuration

The best tested configuration on the development computer was:

8 MPI processes x 2 OpenMP threads

This project is a research-oriented HPC prototype. Performance depends on hardware, workload and MPI configuration.
A statistically supported improvement from the corrected AI configuration was observed only under the specific
configuration documented in `reproducibility\FINAL_REPRODUCIBILITY_REPORT.txt` -- see that report and
`reproducibility\VALIDATION_STATUS.md` before generalizing any performance claim to a different configuration,
rank count, or machine.

## Tested vs. Untested Configurations

- **Experimentally validated with real runs**: 2, 4, 8, and 16 MPI ranks on the development workstation.
- **Configuration-tested only** (decomposition, ownership mapping, controller serialization, decision broadcast,
  candidate generation exercised, but no full real MPI run completed): 32, 64, 128, and 256 ranks.
- **Multi-node execution**: not performed; `reproducibility\run_multi_node.ps1` provides a launch template and
  documents the cluster requirements (identical executable, MS-MPI install, firewall, credentials, shared paths).
- **Linux/OpenMPI**: not built or run; `reproducibility\run_scaling_linux.sh` documents the porting steps required.
- The RuntimeAIManager controller can select NOOP, reject a proposed change, or roll back a change that measures
  worse than the best validated configuration -- it is designed to avoid, not guarantee immunity from, harmful
  changes. See `reproducibility\FINAL_REPRODUCIBILITY_REPORT.txt` for the full investigation this statement is
  based on.

## Copyright and Usage

Copyright © 2026 Loay Khdere and Mohamed Yasen.
All rights reserved.

This repository is provided for academic evaluation.
No permission is granted to copy, redistribute, modify,
or submit this work as another person's work.
