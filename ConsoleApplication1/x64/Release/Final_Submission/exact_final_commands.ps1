# ============================================================================
# exact_final_commands.ps1 -- Authoritative commands for Gaz_cl4_BalancedEnergy2
# Project root: C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2
# Executable:   C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe
# These commands are documented reference commands (this file is not executed
# automatically as part of submission packaging).
# ============================================================================

# ---- 1. Release build ----
& "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe" `
  "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\ConsoleApplication1.sln" `
  /p:Configuration=Release /p:Platform=x64 /m /v:minimal

# ---- 2. Recommended run: 8 PU x 2 OpenMP threads/rank (best measured configuration
#         at fixed 16 total logical threads on this machine -- see final_report.md Section 3) ----
& "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe" -n 8 `
  "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe" `
  --fixed-domains 513 --workload heavy --seed 42 --determinism-check --summary-only --threads 2 `
  --phase6b --phase7 --phase8 --phase9 --phase10 --phase11 --phase12 --phase13 --phase14 `
  --phase16 --phase17 --phase18 --phase23 --phase29 --phase30 --phase31 --phase31b --phase32 --phase35 `
  --phase33 --phase34 --phase36 --phase37 `
  --ai-memory --ai-param-memory --ai-combo-memory `
  --reset-ai-memory --reset-ai-param-memory --reset-ai-combo-memory `
  --migration-mode improved --ghost-comm-mode improved

# ---- 3. 16 PU x 1 thread scaling demonstration (pure-MPI, matches this task
#         series' standard scaling-matrix configuration) ----
& "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe" -n 16 `
  "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe" `
  --fixed-domains 513 --workload heavy --seed 42 --determinism-check --summary-only --threads 1 `
  --phase6b --phase7 --phase8 --phase9 --phase10 --phase11 --phase12 --phase13 --phase14 `
  --phase16 --phase17 --phase18 --phase23 --phase29 --phase30 --phase31 --phase31b --phase32 --phase35 `
  --phase33 --phase34 --phase36 --phase37 `
  --ai-memory --ai-param-memory --ai-combo-memory `
  --reset-ai-memory --reset-ai-param-memory --reset-ai-combo-memory `
  --migration-mode improved --ghost-comm-mode improved

# ---- 4. Fixed 513-domain baseline (no AI, no migration/ghost-comm improvements --
#         the scientifically controlled reference configuration) ----
& "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe" -n 8 `
  "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe" `
  --fixed-domains 513 --workload heavy --seed 42 --determinism-check --summary-only --threads 2 `
  --phase6b --phase7 --phase8 --phase9 --phase10 --phase11 --phase12 --phase13 --phase14 `
  --phase16 --phase17 --phase18 --phase23 --phase29 --phase30 --phase31 --phase31b --phase32 --phase35

# ---- 5. Full AI run (Phase 33/34/36/37, cold memory, fixed 513-domain baseline) ----
& "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe" -n 8 `
  "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe" `
  --fixed-domains 513 --workload heavy --seed 42 --determinism-check --summary-only --threads 2 `
  --phase6b --phase7 --phase8 --phase9 --phase10 --phase11 --phase12 --phase13 --phase14 `
  --phase16 --phase17 --phase18 --phase23 --phase29 --phase30 --phase31 --phase31b --phase32 --phase35 `
  --phase33 --phase34 --phase36 --phase37 `
  --ai-memory --ai-param-memory --ai-combo-memory `
  --reset-ai-memory --reset-ai-param-memory --reset-ai-combo-memory

# ---- 6. Determinism validation (any configuration -- --determinism-check is
#         already included in every command above; this flag alone is what
#         triggers the [DETERMINISM] block and physical checksums) ----
& "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe" -n 8 `
  "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe" `
  --fixed-domains 513 --workload heavy --seed 42 --determinism-check --summary-only --threads 2

# ---- 7. Focused RuntimeAIManager test (small/fast smoke run) ----
& "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe" -n 4 `
  "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe" `
  --workload debug --seed 42 --determinism-check --summary-only --threads 1 `
  --phase33 --phase34 --phase36 --phase37 --ai-memory --ai-param-memory --ai-combo-memory `
  --reset-ai-memory --reset-ai-param-memory --reset-ai-combo-memory

# ---- 8. Decision-gate test (verify blocked-switch counters are populated,
#         i.e. the gate is live, not a stub) ----
& "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe" -n 4 `
  "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe" `
  --fixed-domains 513 --workload heavy --seed 42 --determinism-check --summary-only --threads 1 `
  --phase33 --phase34 --phase36 --phase37 --ai-memory --ai-param-memory --ai-combo-memory `
  --reset-ai-memory --reset-ai-param-memory --reset-ai-combo-memory
# Inspect output for [AI_DECISION_GATE_SUMMARY]: recommendations_evaluated,
# accepted_switches, rejected_switches, and the individual *_blocked counters.

# ---- 9. Fixed-domain test (confirm requested==actual domain count, identity
#         validation) ----
& "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe" -n 8 `
  "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe" `
  --fixed-domains 256 --workload heavy --seed 42 --determinism-check --summary-only --threads 2
# Inspect output for: fixed_mode=yes requested=256 actual=256 auto_tune_disabled=yes
# configuration_valid=yes

# ---- 10. Runtime-write audit (confirm no illegal runtime flag/parameter
#          writes occur outside the DecisionPlan apply point) ----
& "C:\Program Files\Microsoft MPI\Bin\mpiexec.exe" -n 8 `
  "C:\Users\MSI\Desktop\WeatherAppPlatformC++\Gaz_cl4_BalancedEnergy2\ConsoleApplication1\x64\Release\ConsoleApplication1.exe" `
  --fixed-domains 513 --workload heavy --seed 42 --determinism-check --summary-only --threads 2 `
  --phase33 --phase34 --phase36 --phase37 --ai-memory --ai-param-memory --ai-combo-memory `
  --reset-ai-memory --reset-ai-param-memory --reset-ai-combo-memory `
  --migration-mode improved --ghost-comm-mode improved
# Inspect output for: illegal_runtime_flag_writes=0, illegal_runtime_parameter_writes=0,
# duplicate_applications=0, rank_consistency_failures=0, runtime_ai_manager_validation=yes
