#!/usr/bin/env bash
# ============================================================================
# run_scaling_linux.sh -- OpenMPI/Linux launch TEMPLATE.
#
# IMPORTANT: the existing ConsoleApplication1.exe is a Windows/MSVC binary
# built against Microsoft MPI. It CANNOT run directly on Linux. Before any
# of the commands below will work, the project must be recompiled on Linux
# with:
#   - a compatible C++17 compiler (g++ or clang++)
#   - OpenMP support (-fopenmp)
#   - an OpenMPI (or other MPI-3-compatible) installation providing mpic++
#     and mpirun
#
# This script has NOT been run on Linux as part of Task 8 or Task 9 -- no
# Linux build of this project exists yet. It documents the expected
# commands so a reviewer with a Linux/OpenMPI environment can attempt a
# port; it is a template, not a validated result.
# ============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
SRC_DIR="$REPO_ROOT/ConsoleApplication1/ConsoleApplication1"

echo "============================================================"
echo "LINUX/OpenMPI SCALING TEMPLATE (not yet validated on Linux)"
echo "============================================================"
echo "Repo root:   $REPO_ROOT"
echo "Source dir:  $SRC_DIR"
echo ""
echo "--- Step 1: build (expected command -- a Linux-compatible CMakeLists"
echo "    or Makefile does not exist in this repo yet; this is the general"
echo "    shape such a build would take once one is added) ---"
echo "  mpic++ -std=c++17 -O3 -fopenmp \\"
echo "    \"$SRC_DIR\"/*.cpp -o \"$REPO_ROOT/ConsoleApplication1_linux\""
echo ""
echo "--- Step 2: example run commands, once built ---"
echo "  export OMP_NUM_THREADS=4 OMP_DYNAMIC=FALSE OMP_PROC_BIND=true"
echo "  mpirun -np 4 \"$REPO_ROOT/ConsoleApplication1_linux\" \\"
echo "    --fixed-domains 512 --workload heavy --threads 4 --seed 42 \\"
echo "    --determinism-check --summary-only \\"
echo "    --phase6b --phase7 --phase8 --phase9 --phase10 --phase11 --phase12 --phase13 --phase14 \\"
echo "    --phase16 --phase17 --phase18 --phase23 --phase29 --phase30 --phase31 --phase31b --phase32 \\"
echo "    --phase35 --migration-mode improved --ghost-comm-mode improved"
echo ""
echo "--- Step 3: scaling sweep, once the above works ---"
echo "  for PU in 2 4 8 16 32 64; do"
echo "    mpirun -np \$PU \"$REPO_ROOT/ConsoleApplication1_linux\" ... # same flags as above"
echo "  done"
echo ""
echo "--- Known porting considerations (not yet investigated) ---"
echo "  - Microsoft MPI-specific headers/behavior (mpi.h itself is portable,"
echo "    but confirm no MS-MPI-only extensions are used)."
echo "  - Windows-specific APIs (registry access, ProcessStartInfo-style"
echo "    launching) used anywhere outside the simulation core itself."
echo "  - File path separators and case sensitivity (Linux paths are"
echo "    case-sensitive; verify CSV/checkpoint file names are consistent)."
echo "  - Line-ending differences in any checked-in config/preset files."
echo ""
echo "linux_execution_actually_performed=no"
echo "This is a template only. Do not report Linux scaling numbers unless"
echo "this script (or its build step) has actually been run and its output"
echo "captured."
