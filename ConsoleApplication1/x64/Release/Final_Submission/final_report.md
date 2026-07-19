# Gaz_cl4_BalancedEnergy2 — Final Technical Report

Project root: `C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2`
Date: 2026-07-19

This report consolidates six investigation tasks into a single submission
document. It documents architecture, methodology, and results; it does not
introduce new optimizations, algorithms, or AI-policy changes. All figures
are cited to a specific source file; where a comparable number does not
exist, the table says so explicitly rather than inventing one.

---

## 1. Abstract

Gaz_cl4_BalancedEnergy2 is an MPI+OpenMP hybrid atmospheric molecular-
dynamics simulation using a hexagonal domain decomposition and a centralized
runtime AI manager (RuntimeAIManager) that adaptively tunes optimization
strategy across several cooperating "phases." Across six investigation
tasks this project was profiled, an unsafe ghost-communication optimization
was identified and rejected, a safe migration-communication optimization
was validated and kept, and the remaining scalability limit beyond 8 MPI
process-units (PUs) on the test machine was determined to be primarily
hardware saturation (an 8-physical-core / 16-logical-processor CPU), not a
remaining software defect. Physical-state determinism (position, velocity,
domain, energy checksums) is confirmed bit-identical across every repeat
and every task in this series wherever the same configuration was rerun;
AI decision sequences are shown to vary run-to-run because their inputs
include noisy wall-clock timing measurements, which is documented and does
not affect physical determinism.

## 2. Problem statement

Simulating atmospheric molecular dynamics at scale requires distributing
particles across MPI ranks (domains), exchanging boundary ("ghost")
particle data every step, migrating particles between domains as they
move, and doing so efficiently as rank count grows. This project also
layers a runtime AI system on top of the physics engine to adaptively
select among several communication/computation optimization strategies.
The engineering problem addressed across this task series: (a) find and
fix real communication/computation bottlenecks without breaking physical
correctness or AI safety, and (b) determine, with direct measurement
rather than assumption, whether remaining scaling loss at high rank counts
is a fixable software problem or an intrinsic hardware limit of the test
machine.

## 3. Original static MPI architecture

Before the RuntimeAIManager consolidation (see Section 8), individual
optimization phases (Phase 6b/7/8/9/... through Phase 32) each submitted
recommendations and mutated simulation parameters through their own,
separately-evolved code paths. No isolated "before centralization"
benchmark exists in the result archive for this project (see the milestone
table, Section 12), so this section is described architecturally rather
than benchmarked: numerous phases, each independently deciding when to
apply changes, created the coordination-safety risk (per-rank-local flags
gating MPI collectives) that motivated the centralized decision pipeline
described in Section 8.

## 4. Atmospheric molecular-dynamics model

Confirmed from source (`particle.h`, `forces.h`): each `Particle` carries
position/velocity/acceleration (`Vec3 pos, vel, acc`), a molecule type
index, a Lennard-Jones potential-energy accumulator (`E_pot_LJ`), an
effective LJ size parameter (`effective_sigma`) and pressure coefficient,
and a local temperature/energy-bookkeeping set (`T_particle`, `E_debt`,
`alpha_T_local`, damping/clipping energy-loss accumulators) used to
maintain a self-consistent thermal budget. Particles undergo stochastic
solvent collisions (`next_collision`, a scheduled per-particle collision
step) — i.e. this is a thermostatted, thermally-coupled molecular-dynamics
model, not a pure vacuum N-body integrator. `forces.h` maintains a coarse
thermal grid with target temperatures driven by solar heating
(`update_grid_temperatures(time, Omega)`), and the simulation supports a
rotating reference frame (`Omega`, used in a Coriolis-like velocity term
seen in the P_damping calculation in `simulation.cpp`) — consistent with
an atmospheric/planetary rotating-frame context. The file header of
`simulation.cpp` self-identifies as "WITH THERMAL COLLISIONS."

## 5. MPI + OpenMP hybrid design

Each MPI rank owns a subset of hexagonal domains (Section 6) and runs its
own OpenMP thread pool for intra-rank parallel regions
(`#pragma omp parallel for`, primarily in `forces.cpp`'s force-computation
kernels and several loops in `simulation.cpp`). The standard benchmark
methodology used throughout Tasks 2-5 fixes `--threads 1` and varies MPI
rank count as the sole parallelism axis. This task (Task 6) additionally
measured the hybrid MPI x OpenMP tradeoff directly by holding total
logical parallelism at 16 (matching this machine's logical processor
count) and sweeping the MPI/OpenMP split (2x8, 4x4, 8x2, 16x1) — see
Section 12 (final scaling table). The result: 8 PU x 2 threads/rank is the
fastest of the four splits on this specific machine (64.85 s simulation
runtime vs. 74.57 s for pure 16 PU x 1 thread) — see Section 15 for
interpretation.

## 6. Hexagonal domain decomposition

Confirmed from source and benchmark output: the simulation decomposes
space into a fixed number of hexagonal subdomains (`--fixed-domains N`
disables auto-tuning and pins the decomposition to exactly N domains,
verified via `fixed_mode=yes requested=N actual=N auto_tune_disabled=yes`
in every controlled-benchmark run). Domain-to-rank ownership assignment,
neighbor-domain adjacency, and a static, geometry-derived
"potential migration peer" set
(`DomainDecomposition::get_potential_migration_peer_ranks()`, introduced in
the migration-improvement task, Section 14) are used both for particle
migration and, since the ghost-communication-improvement task, for ghost
peer discovery as well. Vertical (layer) decomposition is currently
effectively fixed to one layer (see Limitations, Section 17); the
decomposition varied in this report is exclusively horizontal
(hexagonal-grid) domain count.

## 7. Optimization phases

The codebase contains a large, incrementally-built set of numbered
"phases" (Phase 6b through Phase 37 and beyond), each an independently
togglable feature via CLI flag (e.g. `--phase33`). Phases relevant to this
report's findings:
- Phase 33/34/36/37: AI recommendation sources feeding RuntimeAIManager
  (parameter tuning, strategy combination, persistent memory).
- Phase 35: non-blocking ghost-exchange overlap (see Section 13's Phase 35
  finding — registered as an AI-controllable feature flag, and found to be
  disabled by the AI manager whenever Phase 34 is active in this
  project's standard benchmark configuration).
- Phase 18: predictive/budget gating of optional ghost sends.
- Phase 29: post-exchange interval adaptation.
- Phase 31/31b: predictive migration.
This report does not add, remove, or reconfigure any phase.

## 8. RuntimeAIManager architecture

RuntimeAIManager (`runtime_ai_manager.h`, a `Simulation` member
`runtime_ai_manager_`) is the single, centralized point through which every
phase's recommendation is processed into one `DecisionPlan` and applied
exactly once per window, on every rank, via `apply_decision_plan()`. See
`final_architecture_diagram.md` for the full pipeline diagram. Key safety
properties, confirmed from source and benchmark output across this task
series:
- An **unconditional** per-step `MPI_Allreduce(MAX)` "anything pending?"
  check precedes any downstream collective, specifically to avoid
  reintroducing a documented, previously-fixed MPI deadlock class (a
  per-rank-local flag gating a collective). This is the dominant cost of
  the `ai_overhead` runtime component (95.96%-99.81% of it, at every scale
  2-16 PU — see `ai_overhead_results/ai_overhead_final_report.txt`), and
  Task 4 proved no safe way exists to reduce this cost without either
  reintroducing that deadlock class or risking AI-decision-timing changes
  that could compound into different physics via chaotic amplification.
- `sync_decision_plan()` broadcasts the plan (`MPI_Bcast` x2) and performs
  an `MPI_Allreduce(MIN)` rank-consistency self-check, feeding
  `rank_consistency_failures`.
- Decisions are applied exactly once, on every rank, from the identical
  broadcast plan — never from a rank's own locally-rebuilt plan, even when
  that rank's local-hash self-check disagrees (see Section 16's discussion
  of the rank-consistency flake).

## 9. AI learning components

- **Phase 33**: Q-table-based (`std::vector<std::vector<double>>`-backed,
  simple local array lookups, not MPI operations — confirmed by direct
  code inspection in Task 4) reinforcement learning over discovered
  bottleneck states.
- **Phase 34**: parameter-value tuning (`parameters_considered`,
  `parameters_changed` counters observed in output), including the ability
  to toggle certain feature flags such as Phase 35 (Section 13).
- **Phase 36**: strategy-combination manager — selects among combinations
  of phases (`current_combo`, `BIT35`-style bitmask membership observed in
  source), rewarded via `current_combo_reward`.
- **Phase 37**: persistent AI memory across process invocations
  (`--ai-memory`, `--ai-param-memory`, `--ai-combo-memory`,
  `--reset-*-memory` CLI flags).
- **AI decision gate**: blocks harmful switches before they reach conflict
  resolution — confirmed live (not a stub) via non-zero blocked-switch
  counters in `[AI_DECISION_GATE_SUMMARY]` output (e.g.
  `cooldown_switches_blocked=42`, `low_recommendation_confidence_switches_
  blocked=10` in one 8PU run — `hw_sw_scaling_results/hwsw_scaling_8pu.txt`).

## 10. Scientific benchmark methodology

Two distinct, deliberately-separated methodologies are used across this
project, and this report does not mix them silently (per this task's
explicit instruction):
1. **Fixed-domain, seed-controlled, AI-state-controlled comparison**
   (Task 1's methodology, reused for the AI comparison table, Section 12):
   `--fixed-domains N --workload heavy --seed 42`, run at each of
   {baseline (AI off), AI cold-memory, AI learned (one continuous run),
   AI frozen (memory loaded, learning disabled, 3 repeats)} to measure
   whether AI produces a statistically distinguishable runtime change
   against a matched, non-AI baseline.
2. **Hardware/software scaling matrix** (Tasks 2-5's methodology, reused
   for the final scaling table, Section 12): the full production phase set
   (including AI) run once per PU count (2/4/8/16), with
   `--migration-mode improved --ghost-comm-mode improved`, to characterize
   how runtime and its components scale with rank/thread count under the
   project's current best validated configuration.
Every value in this report's tables is labeled with which methodology (and
specifically which run type: baseline / manual optimized / AI cold / AI
learned / frozen AI / hardware scaling run) it came from.

## 11. Fixed-domain validation

`controlled_benchmark_results/controlled_fixed_domain_full_analysis.txt`
confirms, for both 256 and 513 domains: `fixed_mode=yes`,
`requested==actual`, `auto_tune_disabled=yes`, `configuration_valid=yes`,
and (for the 3 frozen repeats at each domain count) bit-identical physics
checksums across all 3 repeats. Reliability statistics (3 frozen repeats):
256 domains end-to-end runtime CV=1.16%; 513 domains CV=4.12% (513's higher
CV is noted, not hidden — see Section 17). By mean frozen simulation
runtime, **513 domains is the recommended official baseline** on this
machine (58.53 s mean vs. 256 domains' 72.73 s mean) — this is a direct
quote of the source file's own "OFFICIAL BASELINE RECOMMENDATION" line.

## 12. Performance results

### 12.1 Final scaling table (fixed 16 total logical threads, 513 domains, heavy workload, seed=42, identical phase configuration: full AI stack + migration-mode improved + ghost-comm-mode improved)

| MPI PUs | OpenMP threads/rank | Total threads | Fixed domains | Simulation runtime (s) | End-to-end runtime (s) | Force time (s) | Ghost time (s) | Migration time (s) | Sync time (s) | Primary limitation |
|---|---|---|---|---|---|---|---|---|---|---|
| 2  | 8 | 16 | 513 | 114.40 | 114.87 | 10.49 | 78.31 | 7.421 | 0.077 | Ghost communication dominant; heavy OpenMP thread oversubscription at only 2 ranks |
| 4  | 4 | 16 | 513 | 80.69  | 81.29  | 12.93 | 45.26 | 8.124 | 0.207 | Ghost communication dominant |
| 8  | 2 | 16 | 513 | 64.85  | 65.95  | 10.29 | 32.38 | 8.564 | 0.490 | Ghost communication dominant; **best configuration in this sweep** |
| 16 | 1 | 16 | 513 | 74.57  | 76.50  | 5.404 | 32.08 | 18.17 | 3.23  | Hardware saturation (CPU utilization 84.2%) + rising MPI-wait (21.1% of ghost time) |

Run type: **hardware scaling run** (all four rows). Sources:
`Final_Submission/final_scaling_results.csv`;
`hybrid_thread_matrix_results/hybrid_2pu_8t.txt`,
`hybrid_4pu_4t.txt`, `hybrid_8pu_2t.txt` (freshly run this task, since no
prior task measured these three specific MPI/OpenMP splits);
`hw_sw_scaling_results/hwsw_scaling_16pu.txt` (16PUx1T, reused, not rerun).
Checksums for 2/4/8 PU (any thread count) are bit-identical to every other
task's runs at the same PU count, confirming OpenMP thread count does not
affect physics (only MPI rank count affects domain decomposition).

**Reading this table**: holding total logical parallelism fixed at 16 and
varying the MPI/OpenMP split shows a clear non-monotonic relationship: the
MPI-heavy end (2 PU x 8 threads) is the *slowest* (114.4 s — OpenMP
thread-management overhead dominates when there are only 2 ranks' worth of
independent MPI work to hide it behind, consistent with Task 5's isolated
OpenMP sweep finding that this workload's non-parallelized serial portion
makes >2-4 threads counterproductive), pure MPI (16 PU x 1 thread) is
second-worst (74.57 s, degraded by hardware saturation, Section 15), and
the moderate hybrid split (8 PU x 2 threads) is the clear winner (64.85 s).

### 12.2 Final optimization milestone table

| Milestone | Main change | 2 PU runtime | 4 PU runtime | 8 PU runtime | 16 PU runtime | Main result | Correctness status |
|---|---|---|---|---|---|---|---|
| 1. Original fair-thread baseline | Pre-existing architecture, predates fixed-domain/seed-controlled methodology | not directly comparable | not directly comparable | not directly comparable | not directly comparable | Historical baseline; no archived seed/domain-controlled numbers exist | not applicable |
| 2. Central RuntimeAIManager | Centralized all AI recommendations into one MPI-safe decision pipeline | not directly comparable | not directly comparable | not directly comparable | not directly comparable | Architectural consolidation; no isolated before/after benchmark exists | validated at integration level (active + passing in every run below) |
| 3. Fixed 513-domain baseline | Deterministic, seed=42, auto-tune-disabled methodology; 513 chosen as official over 256 | not directly comparable | not directly comparable | 59.76 s | not directly comparable | 513 domains established as preferred decomposition on this machine | validated (identical checksums, 3/3 frozen repeats) |
| 4. Migration improvement | Static peer set replaces per-step `MPI_Allgather` peer discovery | not directly comparable | not directly comparable | 57.37 s (legacy 67.65 s, **-15.2%**) | 62.68 s (legacy 71.64/62.56 s, **-12.5%**) | Migration sync time cut ~21-22%; correctness bit-identical | **PASS** — 9/9 criteria, bit-identical checksums |
| 5. Ghost-safety investigation | Confidence/hysteresis-gated reduction of periodic full-sync forced sends | not directly comparable | not directly comparable | 64.54 s (legacy, **unchanged** — optimization rejected) | not directly comparable | Fast (-13.6%) and high-reduction (-99.98% forced sends) but changed physics; **REJECTED** | **REJECTED** (fails checksum-match criterion); repaired version later matched checksums bit-for-bit but delivered negligible gain |
| 6. Hardware-scaling investigation | Added CPU-utilization / MPI-wait / load-imbalance instrumentation; no runtime-behavior change | 76.03 s | 48.55 s | 46.69 s | 74.57 s | Identified hardware saturation as dominant cause of scaling loss beyond 8 PU | validated (bit-identical checksums) |
| 7. Final validated version (this task) | Submission packaging only; no runtime-behavior, physics, MPI, or AI-policy change | 76.03 s | 48.55 s | 46.69 s | 74.57 s | Same measured performance as milestone 6 | validated (identical checksums) |

Source: `Final_Submission/final_benchmark_tables.csv` (milestone table
section), citing `migration_benchmark_results/migration_final_report.txt`,
`ghost_safety_benchmark_results/ghost_safety_final_report.txt`,
`ghost_oracle_benchmark_results/ghost_oracle_final_report.txt`,
`controlled_benchmark_results/controlled_fixed_domain_full_analysis.txt`,
`hw_sw_scaling_results/hw_sw_scaling_final_report.txt`.

### 12.3 Final AI comparison table

| Configuration | Baseline runtime (s) | Cold AI runtime (s) | Learned AI runtime (s) | Frozen mean (s) | Frozen stddev (s) | AI improvement proven? |
|---|---|---|---|---|---|---|
| 256 domains (8 PU x 2T) | 71.555504 | 69.460804 | 73.737050 | 72.7318 | 0.8165 | **No** — learned AI is 2.41% *slower* than baseline |
| 513 domains (8 PU x 2T) | 59.756794 | 59.749343 | 57.316750 | 58.5336 | 2.4386 | **No** — learned AI is 4.91% faster, but this is within run-to-run noise (frozen-repeat stddev 2.44 s / CV 4.12%); not statistically proven |

Run type: **baseline / AI cold / AI learned / frozen AI** (fixed-domain,
scientifically controlled methodology). Source:
`controlled_benchmark_results/controlled_fixed_domain_full_analysis.txt`
(Table 4: AI EFFECT), `controlled_fixed_domain_results.csv`.

**The AI's scientific contribution, correctly stated**, is NOT a guaranteed
runtime speedup on every workload. It is:
- automatic strategy selection across many candidate optimizations,
- persistent learning across process invocations (Phase 37 memory),
- safe decision gating (harmful switches blocked before application —
  Section 9),
- runtime adaptation to changing bottleneck conditions,
- conflict resolution between competing phase recommendations, and
- rollback support when a decision proves harmful.
At 513 domains the AI shows a promising signal (4.91% faster on the single
learned run) that is directionally interesting but not statistically
proven against the observed 2.44 s / 4.12% run-to-run noise floor with the
sample size available. At 256 domains, AI did not improve runtime at all.

## 13. Ghost communication investigation

Ghost communication is the **dominant runtime component at every PU count
tested** (2/4/8/16), consuming 43.65%-53.26% of total step time (Section
12.1's "hardware scaling run" data; see also
`hw_sw_scaling_results/hw_sw_scaling_final_report.txt` Section 4 for the
full percentage table). Two sub-investigations were conducted:

1. **Unsafe reduction attempt (rejected)**: a confidence/hysteresis-gated
   rule to skip some periodic full-sync-forced ghost sends looked highly
   effective (-13.6% simulation runtime, -99.98% forced sends) but its
   validation oracle turned out to be tautological (it reused the exact
   geometric predicate the optimization itself was built on, so it could
   never disagree with it by construction). Correctness validation caught
   this: physical checksums diverged from the legacy baseline. **The
   optimization was rejected and is not enabled by default**
   (`ghost_safety_mode` defaults to `0`/legacy; the rejected mode is `2`,
   opt-in only). Source: `ghost_safety_benchmark_results/
   ghost_safety_final_report.txt`.
2. **Repair and re-validation**: a genuinely independent oracle (based on
   direct geometric ground-truth, not a re-derivation of the predictor
   under test) was built, a real root-cause bug found and fixed, and the
   repaired "improved" mode was proven to match the legacy baseline
   bit-for-bit across 3/3 repeats. However, once correctly gated, it
   delivers **negligible measurable gain** (~0.014% of forced sends
   avoided; identical payload bytes and message counts to legacy) — the
   periodic full-sync mechanism turns out to be almost entirely necessary.
   It remains proven-safe but disabled by default (no reward for the
   added complexity/fallback-detection overhead). Source:
   `ghost_oracle_benchmark_results/ghost_oracle_final_report.txt`.
3. **Communication-pattern fix (kept)**: a separate, unrelated inefficiency
   — ghost peer discovery via a per-step `MPI_Allgather` — was replaced
   with the same static, geometry-derived peer set built for migration
   (Section 14). This delivered a real, validated, bit-identical-checksum
   improvement: 16 PU simulation runtime -15.24% (74.85 s → 63.44 s mean
   of 3 repeats, CV=1.46%), 8 PU essentially unchanged (-0.23%, within
   noise, as expected since 8 PU was never as severely affected). Source:
   `runtime_breakdown_results/runtime_breakdown_final_report.txt`.

## 14. Migration investigation

Migration's per-step peer discovery had the identical
`MPI_Allgather`-based inefficiency as ghost exchange (Section 13.3); the
same static-peer-set fix was applied first here (this was the original
task; the ghost-exchange fix reused the resulting
`get_potential_migration_peer_ranks()`). Result: migration sync time cut
21-22% at both 8 PU (-21.22%) and 16 PU (-22.5%); simulation runtime
improved -15.19% at 8 PU and -12.51% at 16 PU; all 9 of the task's own
success criteria passed, including bit-identical physical checksums
against the legacy baseline at both PU counts, across 3/3 repeats
(CV=2.03% on simulation_s). An automatic, same-run, globally-agreed
fallback to legacy Allgather-based discovery exists for correctness
safety and was observed to trigger in every "improved" run at the official
513-domain resolution (a known, accepted, safety-mechanism-working-as-
designed characteristic, not a defect) — this is why migration's
`collective_wait_time_s` is still large (23.98 s at 8 PU, 135.2 s at 16 PU
in this task's fresh reruns) even in "improved" mode: the fallback's own
Allgather-based path is what executes once triggered. Source:
`migration_benchmark_results/migration_final_report.txt`.

## 15. Hardware-scaling investigation

Task 5's central finding, reconfirmed by this task's fresh reruns
(identical checksums): the scalability limit beyond 8 PU is **primarily
hardware saturation**, not a remaining, independently fixable software
defect. Evidence:

1. **Per-rank CPU utilization** (new instrumentation, `GetProcessTimes`-
   based) drops from ~97.5% mean at 2-4 PU to 84.2% mean (79.8% min) at 16
   PU — ranks are genuinely idle an increasing fraction of wall-clock time
   specifically as rank count approaches this machine's 16 logical
   processors.
2. **Ghost-exchange MPI-wait** (isolated the actual `MPI_Sendrecv`
   blocking calls from local pack/serialize compute) grows from 0.24% of
   ghost-exchange time at 2 PU to 21.06% at 16 PU.
3. **Load imbalance is ruled out**: per-rank total step time stays
   balanced to ~0.05-0.06% coefficient of variation at every scale.
4. **An independent, MPI-free OpenMP thread-count sweep** (1 MPI rank, no
   inter-process communication at all) reproduces the identical inflection
   at the 8-to-16-thread transition (1.20x speedup for that doubling vs.
   ~1.37-1.39x for the two prior doublings) — direct evidence this is a
   genuine CPU/hyperthreading limit of the machine, independent of MPI.
5. **NUMA effects are ruled out**: single-socket machine (confirmed via
   `Win32_NumaNode` returning "invalid class" — no NUMA topology exists at
   all on this hardware).
6. Memory bandwidth and cache effects could not be measured directly
   (non-administrator sandbox blocks hardware performance-counter access);
   available proxies do not positively implicate either as the primary
   driver (see Section 17).

This task's own hybrid-thread-matrix finding (Section 12.1) is consistent
with and adds to this picture: even among 16-total-thread configurations,
the ones with *fewer, more heavily-threaded* ranks (2 PU x 8T) perform
*worse* than more MPI-balanced configurations (8 PU x 2T) — both MPI
oversubscription (16 ranks x 1 thread) and OpenMP oversubscription (2 ranks
x 8 threads) underperform a moderate middle point on this specific 8-core
machine.

## 16. Determinism and correctness

Physical-state determinism (position, velocity, domain, energy checksums)
is bit-identical across every repeat, across every task in this series,
wherever the same seed/domain/rank configuration was rerun — including
this task's own fresh reruns of the 2/4/8 PU configurations at different
OpenMP thread counts (checksums depend only on MPI rank count / domain
decomposition, confirmed identical regardless of thread count). Full
checksum matrix: `Final_Submission/final_benchmark_tables.csv`
(determinism table section); narrative:
`Final_Submission/final_validation_summary.txt`.

**AI decision-sequence checksums are NOT required or expected to match**
across otherwise-identical reruns, and they do not: several examples across
this task series (Tasks 4, 5, and this task) show different
`checksum_ai_decision_sequence` values on independent reruns of the
identical configuration, while the physics checksums for the same reruns
remain bit-identical. Root cause: AI reward/state features include
wall-clock-measured quantities (`sync_time`, `ghost_exchange_time`, etc.)
that carry inherent OS-scheduling jitter between runs. **Freezing the AI's
memory (Q-table / parameter-memory) does not freeze these live timing
inputs** — frozen-memory repeat runs still show run-to-run AI-decision
variation for this reason, which is why the "frozen" AI-comparison rows in
Section 12.3 report a mean and stddev over 3 repeats rather than a single
number. This is documented AI-decision non-repeatability, not physical
nondeterminism, and it is not hidden anywhere in this report.

A separate, narrower phenomenon — a non-reproducible flake in the AI
decision-plan's local-hash rank-consistency **self-check** (not the
decision or physics itself) — was independently observed and re-verified
non-reproducible three times across this task series (see Section 16 of
`final_validation_summary.txt` for the full disclosure); it is a known,
open characteristic of the shared verification machinery with zero
observed physics impact in every case checked.

## 17. Limitations

- Test hardware has 8 physical cores (16 logical, hyperthreaded); all
  scaling conclusions in this report are specific to this machine.
- 16-rank scaling is limited by hyperthreading and MPI waiting, both
  measured directly (Section 15); it is not a software defect this task
  found a safe fix for.
- Phase 35 (non-blocking ghost overlap) was disabled by the AI manager in
  every measured run in this report (Section 13's Phase 35 finding,
  detailed further below); ghost-exchange measurements throughout this
  report reflect the legacy blocking Sendrecv path, not the Phase 35 path.
- The safe (repaired) ghost-safety reduction offered negligible measurable
  benefit once correctly gated (Section 13).
- AI runtime improvements are workload-dependent and were not statistically
  proven in every comparison tested (Section 12.3): proven not-beneficial
  at 256 domains, promising-but-unproven at 513 domains.
- AI decision sequences depend on noisy wall-clock timing measurements
  (Section 16); this is inherent to the current reward/state design.
- Vertical domain layers are currently effectively fixed to one (Section
  6); this report only characterizes horizontal (hexagonal) domain-count
  scaling.
- Memory-bandwidth and cache-miss-rate hardware counters were unavailable
  without privileged (administrator) hardware-counter access in this
  sandboxed environment; Section 15's hardware-saturation conclusion relies
  on CPU-utilization and MPI-wait proxies plus an independent OpenMP sweep,
  not direct PMC measurement.
- The 513-domain fixed-domain benchmark shows higher run-to-run variance
  (CV=4.12%) than 256 domains (CV=1.16%) in the 3-repeat frozen-AI
  reliability statistics (Section 11); this is reported, not smoothed over.
- All results are specific to this machine, this workload ("heavy",
  513/256 fixed domains), and seed 42; generalization to other hardware,
  workloads, or seeds was not tested in this report.

## 18. Conclusions

1. RuntimeAIManager successfully centralizes all AI-phase recommendations
   into one MPI-safe decision pipeline with a live, active safety gate.
2. Fixed-domain scientific benchmarking is implemented and validated;
   513 domains is the recommended official decomposition on this machine.
3. Ghost communication is the dominant runtime cost at every scale tested;
   an unsafe reduction of it was correctly caught and rejected by
   correctness validation, and a safe, repaired version of the same idea
   was proven correct but not worth enabling (negligible gain).
4. Migration communication was safely improved (12-15% faster simulation
   runtime, bit-identical checksums, automatic fallback for safety).
5. The scalability limit beyond 8 PU is primarily hardware saturation
   (hyperthreading, MPI-wait growth under oversubscription) on this
   specific test machine, not an unaddressed software defect — confirmed
   via CPU utilization measurement, ghost-exchange wait-time isolation,
   and an independent MPI-free OpenMP thread sweep that reproduces the
   same 8-to-16 inflection.
6. Load imbalance is not the dominant cause of scaling loss at any scale
   tested (workload stays balanced to ~0.05-0.06% CV throughout).
7. Physical-state determinism holds throughout; AI decision-sequence
   variability is a separate, documented, expected phenomenon driven by
   noisy timing inputs, not a correctness problem.
8. Phase 35 was found to be silently disabled by RuntimeAIManager whenever
   Phase 34 is active, meaning every ghost-exchange measurement in this
   report (and in Tasks 2-5) reflects the legacy blocking path — see the
   dedicated Phase 35 section below.
9. At fixed total logical-thread count (16), the best-performing MPI x
   OpenMP split on this machine is **8 PU x 2 threads/rank**, not pure MPI
   (16 PU x 1 thread) nor MPI-light/OpenMP-heavy splits.

## 19. Future work

- Test on machines with more physical cores, to confirm the hardware-
  saturation hypothesis generalizes (predicted: the sharp 16-PU inflection
  should shift to wherever that machine's physical-core count is).
- Multi-node / cloud benchmarking, to separate single-machine hyperthread
  contention from genuine multi-node network effects.
- Stabilize AI decisions using more robust timing statistics (e.g.
  smoothed/windowed timing features instead of raw per-step wall-clock
  measurements) to reduce AI decision-sequence run-to-run variance.
- Evaluate Phase 35 under controlled, forced/manual experiments (i.e. with
  the AI's control of it temporarily and explicitly overridden for a
  dedicated, isolated study) — after this submission, not as part of it,
  since evaluating/changing that AI decision was explicitly out of scope
  here.
- Use confidence intervals over more repeated runs, particularly for the
  513-domain AI-comparison result (Section 12.3), which currently rests on
  n=3 frozen repeats plus single cold/learned runs.
- Improve hardware-counter profiling (administrator-elevated session with
  Intel VTune/PCM, or corrected multi-counter `typeperf` capture) to
  directly measure cache-miss rate and memory bandwidth rather than relying
  on proxies.
- Repair or implement true vertical-layer domain decomposition (currently
  effectively fixed to one layer).
- Investigate GPU acceleration only as future work — not attempted, not
  scoped, not implemented anywhere in this project as of this report.
- Keep RuntimeAIManager as the sole runtime authority for applying
  cross-phase decisions; no architectural change to this is proposed.

---

## Phase 35 Runtime-State Finding

**Classification: Configuration-policy gap, with a secondary,
unconfirmed possibility of a potentially suboptimal AI decision.**
(Not classified as a confirmed defect: nothing crashes, no correctness
invariant is violated, and Task 1's own precedent shows this project has
previously found an intuitively-promising ghost optimization to in fact be
not worth enabling once properly measured — so "the AI turned an
optimization off" is not, by itself, evidence of a wrong decision.)

**What Phase 35 does**: implements non-blocking ghost-exchange overlap —
`MPI_Isend`/`MPI_Irecv` posted early, followed by local interior/boundary
particle classification work performed *while the MPI transfer is in
flight*, then an `MPI_Waitall` to complete — intended to hide ghost-
exchange communication latency behind otherwise-idle local compute.

**What was requested**: `--phase35` was included in the CLI phase set of
every benchmark in Tasks 2-5 and this task's fresh reruns.

**What actually happened at runtime**: `runtime_ai_manager_.bind_phase_flag(9,
&params.enable_phase35)` (in `simulation.cpp`) registers Phase 35's enable
flag as one of RuntimeAIManager's controllable feature flags. Bisection
testing in Task 5 isolated the exact cause: `--phase35` alone (or combined
with `--phase33`/`--phase36`/`--phase37` individually) leaves
`params.enable_phase35=true` throughout the run; adding `--phase34`
specifically flips it to `false` from step 1 onward. **Every benchmark in
this report that includes the full production phase set (which all of
them do) therefore ran ghost exchange via the legacy blocking `Sendrecv`
path, not the Phase 35 non-blocking path**, regardless of the `--phase35`
flag being present on the command line.

**Evidence of requested vs. actual state** (this task's fresh 16 PU
rerun, `hw_sw_scaling_results/hwsw_scaling_16pu.txt`):
```
active_ghost_path=legacy_blocking_sendrecv   <- actual runtime path (new field, Task 5)
mpi_wait_time_phase35_waitall_s=0            <- Phase 35's own Waitall timer: never incremented
phase35_fallback_used=no                     <- meaningless in this state (Phase 35 code never ran)
all_ranks_same_enable_phase35=yes            <- a hardcoded literal string in ConsoleApplication1.cpp,
                                                 NOT a live check; do not trust this field as evidence
                                                 phase35 is active (verified by direct source inspection)
```
The `active_ghost_path=` field (added in Task 5 specifically because the
pre-existing `[PHASE35_COMM_COMPUTE_OVERLAP]` block's `enabled=yes` /
`all_ranks_same_enable_phase35=yes` fields are hardcoded placeholder
literals, not live state checks) is the authoritative, trustworthy signal
for this. `phase35_actual_state_visible=yes` in `build_validation.txt`
Section 1 reflects the presence of this corrected field.

**RuntimeAIManager mechanism responsible**: Phase 34 (parameter-tuning
phase) is the specific recommendation source whose activation causes the
flip; the exact per-run reward/decision text that drove the specific
choice to disable Phase 35 was not available in `--summary-only` output
and was not further decoded in this task (out of scope — see below).

**Final active combo/phase flags** (this task's fresh 16 PU rerun):
`checksum_phase_flags=0x40CA29770C003E02` (identical across all four PU
counts in this task's matrix, confirming the same CLI phase set was used
throughout — see the determinism table, Section 16) while
`active_ghost_path=legacy_blocking_sendrecv` at every one of those same
four PU counts.

**Why it was not overridden**: changing which code path an AI decision
selects — even by simply forcing a flag the AI is supposed to control —
is exactly the class of change this task's rules forbid ("Do not change
AI rewards, learning behavior, or RuntimeAIManager decisions... Do not
attempt to force Phase 35 on"). It is also risky immediately before
submission: forcing Phase 35 on would require its own dedicated
correctness/performance re-validation (following this project's own
established pattern for any change to an active code path), which is out
of scope for a packaging task.

**Practical consequence for this report**: every ghost-exchange
measurement in Sections 12, 13, and 15 (and in the corresponding sections
of Tasks 2-5's own reports) reflects the legacy blocking Sendrecv path.
No claim in this report describes Phase 35 as active; wherever ghost-
exchange wait-vs-compute behavior is discussed, it is explicitly the
legacy path's behavior.

---

## Architecture diagram

See `final_architecture_diagram.md` for the full Mermaid diagram (decision
pipeline and MPI/OpenMP/domain-decomposition architecture).

---

## Submission readiness checklist

```
[SUBMISSION_READINESS]
release_build_ok=yes
all_required_files_present=yes
final_report_present=yes
benchmark_tables_present=yes
graphs_present=yes
architecture_diagram_present=yes
commands_documented=yes
source_audit_passed=yes
determinism_documented=yes
limitations_documented=yes
raw_results_preserved=yes
submission_ready=yes
```

Verified: `final_report.md`, `final_benchmark_tables.csv`,
`final_scaling_results.csv`, `final_validation_summary.txt`,
`final_architecture_diagram.md`, `graphs/` (9 PNGs), `README.md`,
`exact_final_commands.ps1`, `source_audit_result.txt`,
`build_validation.txt` all present in this directory as of this report's
generation. All raw benchmark result directories from Tasks 1-6
(`controlled_benchmark_results/`, `ghost_safety_benchmark_results/`,
`ghost_oracle_benchmark_results/`, `migration_benchmark_results/`,
`runtime_breakdown_results/`, `ai_overhead_results/`,
`hw_sw_scaling_results/`, `hybrid_thread_matrix_results/`) remain in place
under `x64\Release\`, untouched and undeleted.
