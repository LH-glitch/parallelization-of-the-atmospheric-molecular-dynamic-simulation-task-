# Final Architecture Diagram

## RuntimeAIManager Decision Pipeline

```mermaid
flowchart TD
    A[Simulation metrics] --> B[Bottleneck classifier]
    B --> C1[Phase 33 recommendation]
    B --> C2[Phase 34 recommendation]
    B --> C3[Phase 36 recommendation]
    B --> C4[Phase 37 recommendation]
    B --> C5[Legacy recommendation adapters]
    C1 --> D[RuntimeAIManager]
    C2 --> D
    C3 --> D
    C4 --> D
    C5 --> D
    D --> E[Decision safety gate]
    E --> F[Conflict resolution]
    F --> G[DecisionPlan]
    G --> H[MPI_Bcast]
    H --> I[Apply once on all ranks]
    I --> J[Validate]
    J --> K[Monitor and rollback]
    K --> L[Persistent AI memory]
    L -.feeds back into.-> A
```

Notes on this pipeline (see final_report.md Sections 8-9 for full detail):
- The decision safety gate blocks harmful switches (negative-gain,
  low-confidence, cooldown-violating, dependency-violating, and
  unrelated-bottleneck switches) before they reach conflict resolution.
- `MPI_Bcast` + apply-once is preceded by an **unconditional** per-step
  `MPI_Allreduce(MAX)` "anything pending?" check (not shown above as a
  separate box because it gates entry into this whole pipeline, not a step
  within it) -- this exists specifically to prevent a per-rank-local-skip
  MPI deadlock class documented in this project's history; it is the
  dominant cost of the "ai_overhead" runtime component (Task 4).
- Phase 34 is one of the recommendation sources feeding RuntimeAIManager,
  and it also has the ability to toggle certain feature flags (e.g. Phase 35
  itself, via `bind_phase_flag`) -- see the Phase 35 section of
  final_report.md for the concrete case where this determines which ghost-
  exchange code path is actually active at runtime.

## Simulation / Communication Architecture

```mermaid
flowchart TD
    subgraph Node["Single machine (this benchmark environment)"]
        subgraph R0["MPI Rank 0"]
            T0["OpenMP threads (1-16, configurable)"]
        end
        subgraph R1["MPI Rank 1"]
            T1["OpenMP threads"]
        end
        subgraph RN["MPI Rank N-1"]
            TN["OpenMP threads"]
        end
    end
    HD[Hexagonal domain decomposition] --> R0
    HD --> R1
    HD --> RN
    R0 <-->|Ghost exchange| R1
    R1 <-->|Ghost exchange| RN
    R0 <-->|Particle migration| R1
    R1 <-->|Particle migration| RN
    FDI[Fixed-domain benchmark identity\n--fixed-domains N, auto-tune disabled] --> HD
```

- Hexagonal domain decomposition assigns a fixed set of hexagonal
  subdomains to each MPI rank; ghost exchange shares boundary-adjacent
  particle data between neighboring domains' owning ranks every step;
  migration transfers particles that cross a domain-ownership boundary.
- Fixed-domain benchmark identity (`--fixed-domains N`) disables the
  simulation's own auto-tuning of domain count, guaranteeing every run at a
  given N uses an identical decomposition -- the precondition for the
  controlled AI-comparison and scaling benchmarks in this report.
- OpenMP threads parallelize within a rank (force computation and other
  `#pragma omp parallel for` regions in forces.cpp/simulation.cpp); the
  final scaling table (Section 3 of final_report.md) holds total logical
  parallelism (MPI PUs x OpenMP threads = 16) constant while varying the
  split, to characterize this specific machine's MPI-vs-OpenMP tradeoff.
