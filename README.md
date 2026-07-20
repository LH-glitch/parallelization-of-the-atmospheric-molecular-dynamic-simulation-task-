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
- Final_Submission/ - reports, tables and graphs
- Benchmark directories - performance and validation results

## Run the Demo

Open PowerShell in the repository folder and run:

powershell -ExecutionPolicy Bypass -File ".\demo\run_demo.ps1"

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

## Copyright and Usage

Copyright © 2026 Loay Khdere and Mohamed Yasen.
All rights reserved.

This repository is provided for academic evaluation.
No permission is granted to copy, redistribute, modify,
or submit this work as another person's work.
