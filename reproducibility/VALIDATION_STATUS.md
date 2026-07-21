# Validation Status

This table states, honestly, what has and has not been executed on real
hardware for this project. "Configuration test" means the code path (domain
decomposition, ownership mapping, controller serialization, decision
broadcast, candidate generation) was exercised in a focused test at that
rank count, without a real multi-rank MPI job actually running the full
heavy simulation to completion. "Real execution" means an actual `mpiexec`
run at that rank count was launched and completed on the development
workstation (or, where noted, would need a real multi-node cluster which
was not available during this work).

| PU count | Configuration tested | Real execution | Correctness | Performance evidence |
|----------|----------------------|-----------------|-------------|------------------------|
| 2   | Yes | Yes | Passed | Available |
| 4   | Yes | Yes | Passed | Available |
| 8   | Yes | Yes | Passed | Available |
| 16  | Yes | Yes | Passed | Available |
| 32  | Configuration test | No unless run | Limited | Not claimed |
| 64  | Configuration test | No unless run | Limited | Not claimed |
| 128 | Configuration test | No unless run | Limited | Not claimed |
| 256 | Configuration test | No unless run | Limited | Not claimed |

## What "Real execution" at 2/4/8/16 actually means here

The development workstation used for Task 8/9 has **8 physical cores / 16
logical processors** (see `reproducibility\machine_info\`). Real `mpiexec`
runs at 2, 4, 8, and 16 ranks were executed and passed the project's
standard validation markers (`integration_ok=yes`, `determinism_valid=yes`,
`runtime_ai_manager_validation=yes`, `rank_consistency_failures=0`,
`physics_unchanged=yes`). 16 ranks x 1 thread is the largest configuration
that does not oversubscribe this machine's logical processors.

## Launch-path check performed at 32/64/128/256 (not performance evidence)

Task 9 additionally ran real (not simulated) `mpiexec` launches at 32, 64,
128, and 256 ranks using the fast DEBUG workload, purely to check whether
the executable launches and completes correctly at these counts on this
16-logical-processor machine (all necessarily oversubscribed). 32, 64, and
128 ranks completed successfully and passed all correctness markers
(`integration_ok=yes`, `determinism_valid=yes`); wall-clock time grew
sharply with oversubscription (32.1s -> 100.1s -> 229.6s). 256 ranks (16x
oversubscription) did **not** complete within a 240-second timeout and was
terminated -- a genuine, disclosed limit observed on this specific
hardware under this degree of oversubscription, not a claim that 256 ranks
would fail on different hardware or genuine multi-node hardware. See
`FINAL_REPRODUCIBILITY_REPORT.txt` Section 16 for full detail. None of
these four counts are reported as performance evidence (see table above).

## What "Configuration test" at 32/64/128/256 means

`reproducibility\run_scaling_matrix.ps1` and the audit in Part 7 of
`FINAL_REPRODUCIBILITY_REPORT.txt` confirm the code does **not** contain an
artificial hard cap at 16 ranks (see that report's Section 15 for the exact
audit findings). `run_scaling_matrix.ps1 -PUs 32,64,128,256` **can** be
launched, and mpiexec **will** spawn that many ranks on a single machine
(oversubscribed, all sharing the same 16 logical processors) -- but a
same-machine oversubscribed run is not equivalent to genuine multi-node
scaling evidence, so its wall-clock numbers are not reported here as
"performance evidence." Real multi-node execution requires the cluster
setup documented in `run_multi_node.ps1` (identical executable per node,
matching MS-MPI installation, firewall rules, credentials, shared/deployment
paths), which was not available during this work.

## Do not claim beyond this table

Any document in this repository (README, demo docs, reports, poster/book
sources) that states or implies validated performance above 16 ranks, or
validated multi-node execution, without a citation to an actual run's raw
log, is describing a **template or design capability**, not a measured
result. See Part 10 of `FINAL_REPRODUCIBILITY_REPORT.txt` for specific
corrections made to overstated claims found during this task.
