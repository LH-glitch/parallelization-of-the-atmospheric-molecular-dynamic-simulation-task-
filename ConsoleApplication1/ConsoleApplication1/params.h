// ==================== params.h (WITH THERMAL COLLISIONS) ====================
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#ifndef PARAMS_H
#define PARAMS_H

#include "vec3.h"
#include <string>

struct MoleculeType {
    std::string name;
    double mass;
    double sigma;
    double eps;
    std::string symbol;
};

enum class BenchmarkMode {
    DEBUG,
    MEDIUM,
    HEAVY,
    VERY_HEAVY
};

enum class DomainMode {
    SMALL,
    MEDIUM,
    LARGE,
    AUTO_TUNE_HEX,
    // Controlled benchmarking: exact domain count requested via --fixed-domains N,
    // resolved deterministically (see fixed_domain.h) instead of auto-tuned or preset.
    FIXED
};

struct Params {
    // Geometry
    double R = 10.0;
    double H = 5.0;

    // Domain decomposition
    int num_lat_bands = 4;
    int num_lon_sectors = 8;
    int num_z_layers = 2;

    // Particles
    int N = 1000;
    double rc = 2.5;
    double rc2 = rc*rc;

    // Dynamics
    double dt = 0.001;
    int steps = 20000;
    BenchmarkMode benchmark_mode = BenchmarkMode::DEBUG;

    // Output intervals
    int output_interval = 100;
    int checkpoint_interval = 10000;

    // Checkpoint settings
    std::string checkpoint_file = "checkpoint.json";
    bool restart_from_checkpoint = false;

    // Gravity
    double g = 0.1;

    // Adaptive damping
    double gamma_max = 500.0;
    double gamma_min = 0.1;
    double target_temperature = 1.0;
    double damping_power = 1.0;
    double damping_fadeout_time = 0.0;

    // Temperature gradient (deprecated)
    double temperature_gradient_strength = 0.0;

    // === NEW: THERMAL COLLISIONS PARAMETERS ===
    // How often to update mean flows in coarse cells
    int flow_update_interval = 100;

    // How often to apply thermal collisions
    int thermal_collision_interval = 10;

    // Rate of thermalization (inverse characteristic time)
    double thermal_collision_rate = 0.1;

    // Fraction of momentum exchange in collision (0 to 1)
    double thermal_collision_alpha = 0.5;

    // ==================== HOT SPOT (deprecated) ====================
    bool enable_hot_spot = false;
    Vec3 hot_spot_direction = Vec3(1.0, 0.0, 0.0);
    double hot_spot_cos_angle = 0.9;
    double hot_spot_height_min = 0.0;
    double hot_spot_height_max = 0.2;
    double hot_spot_temperature = 3.0;
    double hot_spot_heating_rate = 1.0;

    // ==================== ZONAL HEATING (deprecated) ====================
    bool enable_zonal_heating = false;
    double T_polar = 1.0;
    double polar_latitude_min = 60.0;
    double T_mid = 2.0;
    double mid_latitude_min = 30.0;
//    double T_equator = 3.0;
    double zonal_heating_rate = 1.0;

    // Solvent collisions
    double M_solvent = 10.0;
    double V_solvent = 1.0;
    int collision_interval_mean = 100;
    int collision_interval_spread = 20;

    // Random seed
    unsigned seed = 12345;

    // ==================== PLANETARY ROTATION ====================
    bool enable_rotation = false;
    double Omega = 0.05;

    // ==================== SOLAR HEATING ====================
//    bool enable_solar_heating = false;
//    Vec3 sun_direction = Vec3(1.0, 0.0, 0.0);
//    double solar_flux = 2.0;
//    double surface_heating_strength = 1.5;
//    double surface_layer_thickness = 1.0;
//    double optical_depth_scale = 2.0;
//    double lapse_rate = 0.3;
//    double density_reference = 5.0;
//    double night_emission_factor = 0.2;

    bool enable_flow_tracking = false;
    int flow_tracking_start_step = 40000;
    int flow_tracking_interval = 100;
    int n_tracked_cells = 1000;

    bool enable_atmosphere_analysis = false;

    // ==================== НОВАЯ МОДЕЛЬ: SURFACE TEMPERATURE ====================
// Граничное условие - температура поверхности
    double T_equator = 3.0;        // Средняя температура экватора (в единицах системы)
    double T_pole_offset = 1.5;    // Разница экватор-полюс
    double DT_daily_max = 1.0;     // Амплитуда суточного хода
    double daily_cycle_period = 1000.0;  // Период суточного цикла (в единицах времени)

    // Вертикальный профиль температуры
    double T_stratosphere = 1.0;   // Температура на большой высоте
    double height_scale_temp = 5.0;  // Характерная высота спада температуры

    double beta0       = 0.01;   // начальный шаг подгонки T
    double dE_tol_pct  = 0.10;   // критерий сходимости i2 (10%)
    int    i1_interval = 100;     // внешний цикл: каждые N шагов MD
    int    i2_max_iter = 20;     // максимум итераций i2


    double solar_flux = 0.3;  // подбирается при калибровке
    double cooling_flux = 0.3;  // подбирается при калибровке
    double H_absorption = 3.0;  // характерная высота поглощения
    double emission_base = 0.1;  // непрозрачность у поверхности

    int radiation_interval = 100;

    // Reduced-frequency hierarchical aggregation interval for global diagnostics.
    // Full domain->region->global sync runs every N steps; cached values are
    // reused between sync points. This affects diagnostics only.
    int global_sync_interval = 10;

    double alpha_T = 1.0;//5.0;
    double T_floor = 0.3;

    double gamma_cooling_k = 1.0;  // подбирается при калибровке

    double Q_surface_fraction = 0.5;  // доля solar_flux для приповерхностного нагрева
    double h_scale_surface = 2.0;     // характерная высота прогрева

    bool summary_only = false;  // suppress verbose output; print one clean summary table at end

    // ==================== GHOST-ZONE OWNERSHIP HYSTERESIS ====================
    // When true, a particle that crosses into a neighbouring domain but remains
    // inside that domain's ghost/boundary zone is NOT migrated immediately.
    // Ownership transfer is deferred until the particle leaves the ghost zone
    // and enters the confirmed interior of the new domain.
    // This reduces spurious MPI migration for particles oscillating near boundaries.
    bool   enable_migration_hysteresis = true;
    // Hysteresis depth as a fraction of domain width.
    // Negative value → auto-inherit the boundary_fraction used for ghost exchange.
    double hysteresis_depth_fraction   = -1.0;

    // ==================== DIRECTIONAL GHOST EXCHANGE (Phase 2) ====================
    // Number of timesteps ahead to sweep when predicting which neighbors a boundary
    // particle may need to be ghosted to.  Larger values improve recall at the cost
    // of a few extra assign_domain_id / is_within_boundary_margin calls per step.
    // Instrumentation only in Phase 2 — does not affect actual ghost exchange.
    int dir_prediction_horizon_steps = 3;

    // ==================== DIRECTIONAL GHOST EXCHANGE (Phase 3) ====================
    // When true, the conservative predictor from Phase 2 is used to skip ghost sends
    // that it deems unnecessary.  Safe to enable only after Phase 2 confirms
    // safe_for_filtering=yes (prediction_recall_percent=100%, false_negative_neighbors=0).
    // Leave false to run in instrumentation-only mode for A/B baseline comparison.
    bool enable_directional_ghost_filtering = false;

    // Every this many steps the filter is bypassed and a full ghost exchange is
    // performed regardless of predictor output.  This prevents long-term drift if
    // the predictor ever misses a send.  Also controls the domain-level directional
    // exchange full-sync interval (replaces the hardcoded constant of 5).
    int directional_full_sync_interval_steps = 10;

    // ==================== DETERMINISM CHECKING ====================
    // When true, prints a [DETERMINISM] block at end of run with per-particle
    // checksums ordered by original_id.  Identical checksums across runs with
    // the same rank count and thread count confirm bit-reproducibility.
    bool determinism_check = false;

    // Task 8, Part 6: opt-in, diagnostic-only per-step physical-state
    // checksum (reuses Simulation::compute_local_state_checksum(), the same
    // function that produces initial_state_checksum/[DETERMINISM]'s final
    // checksums, called once per step instead of only at start/end). Off by
    // default -- zero cost to production runs. Used to find the first step
    // at which two configurations' physical trajectories diverge, without
    // requiring full per-step checkpoint files.
    bool diagnostic_step_checksum = false;
    int  diagnostic_step_checksum_interval = 1; // print every Nth step when enabled

    // ==================== HIERARCHICAL GLOBAL SYNC (Phase 5) ====================
    // When true, replaces flat MPI_Allreduce for the per-step diagnostic aggregation
    // with a two-level reduction: local intra-group reduce → leader allreduce → bcast.
    // Reduces global synchronisation tree depth when ranks share NUMA/node locality.
    bool enable_hier_sync     = false;
    int  hier_sync_group_size = 4;   // ranks per local group (must be >= 1)

    // ==================== PHASE 6B: REAL-TIME ADAPTIVE SYNC INTERVAL ====================
    // When enabled, global_sync_interval is adjusted at runtime based on stability.
    // Rule: 2 consecutive stable syncs → interval += initial_interval (capped at max_interval).
    //       Any unstable sync          → interval reset to initial_interval.
    // Decision uses the globally-reduced aggregate so all ranks agree without extra MPI.
    bool   enable_phase6b              = false;
    double phase6b_stability_threshold = 0.10;  // 10%: relative change below this = stable
    int    phase6b_initial_interval    = 10;
    int    phase6b_max_interval        = 30;

    // ==================== PHASE 7: RECEIVER-SIDE PREDICTIVE MIGRATION ====================
    // When enabled, particles that were ghosted to the target rank in the preceding ghost
    // exchange use a compact CONFIRM message instead of a full particle wire payload.
    // The receiver promotes its existing ghost copy and overwrites all dynamic fields.
    // Falls back to full migration when no ghost copy is available.
    bool enable_phase7 = false;

    // ==================== PHASE 8: ADAPTIVE DYNAMIC GHOST REGIONS ====================
    // When enabled, each domain's effective ghost-zone fraction is adjusted at runtime
    // based on measured boundary-particle activity. Stable domains shrink toward
    // ghost_region_min; domains with heavy boundary flux grow toward ghost_region_max.
    // Values < 0 trigger auto-selection relative to the configured boundary_fraction.
    bool   enable_phase8               = false;
    double phase8_ghost_region_min     = -1.0;  // < 0: auto = 0.70 × boundary_fraction
    double phase8_ghost_region_default = -1.0;  // < 0: auto = boundary_fraction
    double phase8_ghost_region_max     = -1.0;  // < 0: auto = boundary_fraction
    int    phase8_eval_window_steps    = 10;    // steps between per-domain evaluations
    int    phase8_stable_windows_req   = 2;     // consecutive stable windows before shrink
    int    phase8_active_windows_req   = 2;     // consecutive active windows before grow
    double phase8_activity_threshold   = 0.15;  // relative boundary-count change = active
    double phase8_step_size            = 0.20;  // fraction of (max-min) range per resize event

    // ==================== PHASE 23: ADAPTIVE DYNAMIC GHOST REGIONS ====================
    // Independent per-domain ghost sizing with bidirectional adaptation.
    // Stable domains shrink; active domains expand. Max = max_multiple × min.
    // Uses the same set_p8_domain_fraction API as Phase 8.
    bool   enable_phase23               = false;
    int    phase23_eval_window_steps    = 20;   // steps between Phase 23 evaluations
    int    phase23_stable_windows_req   = 5;    // consecutive stable windows before shrink
    int    phase23_active_windows_req   = 2;    // consecutive active windows before expand
    double phase23_activity_threshold   = 0.10; // relative boundary-count change = active
    double phase23_ghost_weight         = 0.40; // ghost-change fraction in activity score
    double phase23_expand_factor        = 1.10; // multiply current size by this on expand
    double phase23_shrink_factor        = 0.90; // multiply current size by this on shrink
    double phase23_max_multiple         = 3.0;  // ghost_region_max = max_multiple × min

    // ==================== PHASE 24: EVENT-BASED SYNCHRONIZATION ====================
    // Continuous metric analysis: classify event magnitude into NONE/MINOR/MODERATE/MAJOR/CRITICAL.
    // MAJOR/CRITICAL trigger an extra global sync. NONE/MINOR skip it.
    // Complements Phase 13's discrete binary event detection.
    bool   enable_phase24                = false;
    int    phase24_eval_window_steps     = 10;  // steps between Phase 24 evaluations
    double phase24_minor_threshold       = 0.02; // max_delta >= this = MINOR
    double phase24_moderate_threshold    = 0.05; // max_delta >= this = MODERATE
    double phase24_major_threshold       = 0.15; // max_delta >= this = MAJOR
    double phase24_critical_threshold    = 0.30; // max_delta >= this = CRITICAL
    int    phase24_moderate_min_metrics  = 2;    // MINOR+ metric count required for MODERATE sync

    // ==================== PHASE 25: RECEIVER-SIDE PREDICTIVE MIGRATION ====================
    // Analyzes boundary candidates against ghost lists; counts migrations eligible for
    // lightweight ownership-transfer packets instead of full particle retransmission.
    // ownership_packet_bytes = 32 (header + checksum). full_packet_bytes = 128 (Phase 7 baseline).
    bool   enable_phase25                = false;
    int    phase25_eval_window_steps     = 1;   // run every step for accurate accounting
    int    phase25_max_ghost_age         = 1;   // ghost is current if age <= this (steps)
    int    phase25_ownership_packet_bytes = 32; // size of lightweight ownership-transfer packet
    int    phase25_full_packet_bytes     = 128; // baseline full-migration packet size (Phase 7)

    // ==================== PHASE 27: REAL ADAPTIVE HEX REFINEMENT / COARSENING ====================
    // Executes real topology changes: split overloaded domains toward underloaded neighbors,
    // merge pairs of persistently underloaded neighboring domains.
    // Uses geometric midplane split. Rollback on validation failure.
    bool   enable_phase27                    = false;
    int    phase27_eval_window_steps         = 50;   // steps between topology evaluations
    double phase27_refine_threshold          = 1.30; // load ratio to trigger split candidate
    double phase27_coarsen_threshold         = 0.70; // load ratio to trigger merge candidate
    int    phase27_refine_windows_req        = 3;    // consecutive windows to confirm split
    int    phase27_coarsen_windows_req       = 5;    // consecutive windows to confirm merge
    double phase27_confidence_min            = 0.85; // minimum confidence to execute change
    int    phase27_cooldown_windows          = 5;    // eval windows to wait after a change
    double phase27_min_particles_to_split    = 10.0; // domain must have > this to be split
    int    phase27_max_total_adaptations     = 20;   // hard cap on total splits+merges per run

    // ==================== Phase 29: Adaptive Ghost Communication Scheduling ====================
    // Decides WHEN ghost communication should happen, adapted independently per domain.
    // Orthogonal to Phase 8/23 (which decide WHAT to send); Phase 29 decides WHEN to send.
    bool   enable_phase29                    = false;
    double phase29_safety_fraction           = 0.15; // max accumulated disp as fraction of rc
    int    phase29_max_interval              = 5;    // max steps between ghost exchanges
    int    phase29_min_interval              = 1;    // minimum interval (always >= 1)
    int    phase29_stable_windows_to_grow    = 3;    // consecutive stable intervals before growing

    // Task 9 Part 4: ablation-only override to pin Phase 29's interval at a
    // fixed value (e.g. 1 = an exchange every step) and, when set, exclude
    // phase29_max_interval/min_interval from RuntimeAIManager's tunable
    // parameter set so Phase 34 cannot retune them away from the pinned
    // value. Used only to decompose the measured speedup into Phase 29's
    // own contribution; off by default, no effect on any normal run.
    bool   phase29_hold_interval              = false;

    // ==================== Phase 30: Adaptive Ghost Region Size ====================
    // Controls HOW WIDE the ghost zone is per domain, based on boundary particle velocities.
    // Orthogonal to Phase 8 (count-based fraction), Phase 23 (stability-window fraction).
    // Uses velocity-based risk ratio: predicted_travel / (rc * safety_margin).
    // risk > expand_threshold → expand ghost zone; risk < shrink_threshold → shrink.
    bool   enable_phase30                    = false;
    double phase30_safety_margin             = 0.50; // ghost width must cover at least rc*margin
    int    phase30_lookahead_steps           = 3;    // steps of predicted travel for risk estimate
    double phase30_shrink_threshold          = 0.30; // risk below this → allow shrink
    double phase30_expand_threshold          = 0.70; // risk above this → force expand
    double phase30_shrink_factor             = 0.95; // multiplicative shrink per eval window
    double phase30_expand_factor             = 1.10; // multiplicative expand per eval window
    int    phase30_eval_window               = 10;   // steps between evaluations
    int    phase30_stable_windows_req        = 3;    // consecutive stable windows before shrink
    double phase30_min_fraction_multiple     = 0.50; // minimum fraction as multiple of boundary_fraction
    double phase30_max_fraction_multiple     = 1.50; // maximum fraction as multiple of boundary_fraction

    // Phase 31: Receiver-Side Predictive Migration
    // Predicts which boundary particles will cross into a neighboring domain within a horizon
    // and shares those predictions with the receiving rank via MPI_Allgatherv so it can
    // prepare receive buffers. Sender keeps ownership until the normal migration rule fires.
    // No early ownership transfer; no physics change; purely advisory/measurement layer.
    bool   enable_phase31                    = false;
    int    phase31_horizon_steps             = 3;    // steps ahead to project particle position
    int    phase31_eval_window               = 5;    // steps between prediction scans
    int    phase31_max_predictions           = 256;  // max active outgoing predictions
    double phase31_latency_fraction          = 0.15; // fraction of per-particle migration time saved per hit (estimate)

    // Phase 31B: Adaptive Gaussian Receiver-Side Predictive Migration
    // Extends Phase 31: uses per-particle XY velocity history (Welford online Gaussian)
    // to generate higher-confidence predictions. Only particles with stable XY trajectories
    // (low coefficient-of-variation) produce a prediction. Adaptive per-rank horizon.
    // Receiver stores predictions in a hash map (unordered_map<original_id, cache_entry>)
    // for O(1) lookup when the particle actually arrives.
    bool   enable_phase31b                   = false;
    int    phase31b_horizon_min              = 1;    // minimum prediction horizon (steps)
    int    phase31b_horizon_max              = 10;   // maximum prediction horizon (steps)
    int    phase31b_horizon_init             = 3;    // initial horizon per target rank
    int    phase31b_eval_window              = 5;    // steps between prediction scans
    int    phase31b_feedback_interval        = 20;   // steps between feedback exchanges
    double phase31b_confidence_threshold     = 0.80; // min mean/|vel| ratio to send prediction
    double phase31b_use_threshold            = 0.50; // used_pct above this → increase horizon
    int    phase31b_max_cache_size           = 512;  // max entries in receiver hash map

    // ==================== PHASE 32: Adaptive Hexagonal Refinement and Coarsening ====================
    // Dynamically refines overloaded hex domains toward multiple neighbors simultaneously
    // (up to 6: the "7-child" pattern: center + 6 surrounding) and coarsens underloaded
    // groups by merging underloaded neighbors into a center domain.
    // Operates ABOVE Phase 27: uses same split_domain_toward / merge_domains_to API.
    // Separate eval window, thresholds, cooldown, and cap from Phase 27.
    bool   enable_phase32                    = false;
    double phase32_refine_threshold          = 1.40;  // load ratio > threshold -> overloaded
    double phase32_coarsen_threshold         = 0.60;  // load ratio < threshold -> underloaded
    int    phase32_refine_windows_req        = 2;     // consecutive overloaded windows before split
    int    phase32_coarsen_windows_req       = 3;     // consecutive underloaded windows before merge
    int    phase32_eval_window_steps         = 25;    // steps between evaluations
    int    phase32_cooldown_windows          = 3;     // eval windows to skip after topology change
    int    phase32_max_total_adaptations     = 8;     // hard cap: total splits + merges
    double phase32_confidence_min            = 0.70;  // minimum confidence before acting
    int    phase32_max_neighbors_to_split    = 6;     // max neighbors per refinement (hex = 6)

    // ==================== PHASE 33: AI Optimization Manager (Q-Learning) ====================
    // Online Q-learning agent that continuously decides which optimization phases to enable,
    // disable, or tune. State = discretized runtime metrics. Action = phase control.
    // Uses a deterministic seeded LCG for epsilon-greedy exploration.
    // No neural networks. No external libraries. All in-process, no file I/O during run.
    bool   enable_phase33                    = false;
    int    phase33_eval_window_steps         = 50;    // steps between AI evaluation windows
    double phase33_alpha                     = 0.20;  // Q-learning rate
    double phase33_gamma                     = 0.90;  // discount factor for future rewards
    double phase33_epsilon_start             = 0.40;  // initial exploration probability
    double phase33_epsilon_min               = 0.05;  // minimum exploration (floor)
    double phase33_epsilon_decay             = 0.95;  // per-window multiplicative decay
    int    phase33_warmup_windows            = 2;     // observe-only windows before first action

    // ==================== PHASE 33B: PERSISTENT AI LEARNING MEMORY ====================
    // When enable_ai_memory=true, loads Q-table from ai_memory_file at startup and
    // saves the updated Q-table at run end. Per-window metrics are appended to ai_history_file.
    // Context key encodes (pu_count, workload, particle_bucket, active_phase_bitmask) so
    // the AI learns separately for different configurations.
    // reset_ai_memory=true deletes old memory and starts fresh (ignores existing file).
    bool        enable_ai_memory            = false;
    bool        reset_ai_memory             = false;
    std::string ai_memory_file              = "ai_qtable.csv";
    std::string ai_history_file             = "ai_run_history.csv";

    // ==================== PHASE 34: AI PARAMETER TUNING MANAGER ====================
    // Tunes numeric parameters of phases 29-32 using per-parameter epsilon-greedy bandit.
    // 16 tunable parameters, each with 3 candidate values; selections are independent.
    // Candidates are chosen at startup; reward is computed at end of run.
    // Persists stats to ai_param_table.csv, context-separated by (pu,workload,np_bucket).
    bool        enable_phase34             = false;
    bool        enable_ai_param_memory     = false;
    bool        reset_ai_param_memory      = false;
    std::string ai_param_file              = "ai_param_table.csv";
    double      phase34_epsilon            = 0.30;  // exploration probability

    // ==================== TASK 10: AI OPERATING MODE + PERFORMANCE NO-REGRESSION ====================
    // Root cause of the Task 10 regression: Phase 34's cold-start candidate
    // selection (all trials=0) always ties out to array index 0 regardless of
    // exploration draw, so an untrained context silently overwrote the
    // validated manual defaults (e.g. phase29_max_interval 5->4) with zero
    // measured evidence. Fixed at the selection site (simulation.cpp); these
    // params add the operating-mode switch and the performance-guard knobs
    // that make "start from the validated manual configuration and only keep
    // a change that is actually proven better" an enforced, not assumed,
    // property. See reproducibility\AI_NO_REGRESSION_FINAL_REPORT.txt.
    enum class AIMode { Train, Safe, Frozen };
    AIMode      ai_mode                    = AIMode::Train;
    // Minimum accumulated trials an ALTERNATIVE (non-default) candidate must
    // have before it is even eligible to be selected over the validated
    // current/default value -- prevents a single noisy whole-run trial from
    // being treated as proof (Part 7: "require minimum trials before
    // persistence").
    int         p34_min_trials_for_persistence = 3;
    // Performance-guard noise margin, applied identically to the Phase 34
    // parameter-restoration path Task 10 adds onto Phase 37's existing
    // wall-clock rollback safeguard (see p37_noise_threshold_fraction_ in
    // simulation.h for the measured-CV derivation this reuses).
    std::string performance_blacklist_file = "ai_performance_blacklist.csv";

    // ==================== PHASE 35: NON-BLOCKING GHOST COMMUNICATION OVERLAP ====================
    // Replace blocking finalize_ghost_exchange() with MPI_Isend/MPI_Irecv.
    // While MPI data is in flight, classify interior vs boundary particles.
    // After MPI_Waitall, forces->compute() runs as normal.
    // Reports: interior_particles, boundary_particles, overlap_time_s, hidden_comm_percent.
    bool   enable_phase35                  = false;

    // ==================== PHASE 36: AI STRATEGY COMBINATION MANAGER ====================
    // Learns optimal COMBINATIONS of phases per workload/PU context from run history.
    // Stores (context, combo_mask) -> reward mapping in ai_combo_table.csv.
    // Advisory only: recommends best safe combination for the next run.
    bool        enable_phase36        = false;
    bool        ai_combo_memory       = false;
    bool        reset_ai_combo_memory = false;
    std::string ai_combo_file         = "ai_combo_table.csv";

    // ==================== PHASE 37: AUTONOMOUS AI RUNTIME CONTROLLER ====================
    // Transforms AI from advisory to actual runtime controller.
    // At each eval window: selects best known combo from ai_combo_table.csv, applies
    // phase flag changes, and rolls back if consecutive windows worsen by >= 10%.
    // Controlled phases: Phase8,12,23,27,29,30,31,31B,32,35 (same 10 bits as Phase 36).
    bool        enable_phase37         = false;
    bool        disable_ai_control     = false;  // disable switching even when Phase 37 is on
    int         p37_eval_window_steps  = 50;     // evaluation frequency (steps)
    int         p37_rollback_threshold = 3;      // consecutive worse windows to trigger rollback
    double      p37_min_confidence     = 0.40;   // minimum combo confidence to act on
    std::string workload_label         = "standard"; // full label (e.g. "debug", "heavy_hotspot") matching Phase 36 context key

    // ==================== DEBUG: EXECUTION TRACING ====================
    // When trace_stages=true, prints [EXECUTION_TRACE] and [MPI_TRACE] blocks to stderr
    // at every phase eval window and MPI collective site. Enables hang diagnosis.
    // Activated by --trace-stages flag (advisory only; no physics change).
    bool   trace_stages                      = false;

    // ==================== PHASE 26: DOUBLE BOUNDARY EVALUATION ====================
    // Analyzes per-boundary communication cost vs. duplicate force computation cost.
    // When comm_cost / comp_cost > threshold, classifies boundary as DOUBLE_EVALUATION candidate.
    // Measurement-only: ghost exchange is never bypassed in this phase.
    bool   enable_phase26                    = false;
    int    phase26_eval_window_steps         = 20;   // re-evaluate boundary costs every N steps
    double phase26_cost_ratio_threshold      = 1.15; // comm/comp ratio to prefer double eval
    int    phase26_max_double_eval_boundaries = 4;   // cap on double-eval boundary count
    double phase26_ghost_bytes_per_particle  = 80.0; // estimated bytes per ghost particle

    // ==================== PHASE 13: EVENT-BASED GLOBAL SYNCHRONIZATION ====================
    // ==================== PHASE 19A: STABLE BENCHMARK INFRASTRUCTURE ====================
    // Warmup run discards timing to settle caches and MPI. Repetitions collect N independent
    // wall-clock samples; median is the official metric; stable = cv_percent <= 5.0.
    int    benchmark_repetitions = 1;    // N measured runs (--benchmark-repetitions N)
    bool   benchmark_warmup      = true; // always perform one warmup before measuring

    // ==================== PHASE 18: GHOST COMMUNICATION REDUCTION PACKAGE ====================
    // Six sub-solutions: S1 prefetch interval gate, S2 send budget, S3 compact measurement,
    // S4 reuse cache measurement, S5 aggressiveness safety guard, S6 advisory decision gate.
    // S1+S2 reduce actual bytes sent. S3+S4 are measurement-only. S5 is a safety actuator.
    // S6 is advisory. All sub-solutions are individually enable/disable-able.
    bool   enable_phase18                       = false;
    // S1: Predictive Ghost Prefetch — gate predictive ghost sends to every N steps
    bool   enable_phase18_prefetch              = true;
    int    phase18_prefetch_interval            = 1;    // 1 = every step (no gate); >1 = coarser
    // S2: Ghost Send Budget — skip predictive sends if total bytes would exceed budget
    bool   enable_phase18_budget                = true;
    double phase18_budget_bytes                 = 1e9;  // 1 GB/step default (permissive start)
    // S3: Ghost Compact Packing — measurement of theoretical packed-field savings (no behavior change)
    bool   enable_phase18_compact               = true;
    // S4: Ghost Reuse Cache — measurement of ghost particle displacement (no behavior change)
    bool   enable_phase18_reuse                 = true;
    double phase18_reuse_threshold_fraction     = 0.05; // displacement < fraction × H = cache hit
    // S5: Ghost Aggressiveness Controller — safety guard on Phase 8 ghost shrink
    bool   enable_phase18_aggressiveness        = true;
    double phase18_aggr_step_size               = 0.05; // amount to raise phase8_ghost_region_min per FN event
    double phase18_aggr_min_floor               = 0.50; // never let phase8_ghost_region_min drop below this
    // S6: Ghost Decision Gate — advisory mode selection (no behavior change)
    bool   enable_phase18_gate                  = true;

    // ==================== PHASE 17: PREDICTIVE MIGRATION ====================
    // Sender-side prediction layer: scan boundary-candidate particles every
    // phase17_predict_interval steps and pre-prepare migration metadata for particles
    // predicted to leave within phase17_horizon_steps. Ownership transfer rules unchanged.
    bool   enable_phase17                     = false;
    int    phase17_predict_interval           = 5;   // steps between prediction scans
    int    phase17_horizon_steps              = 3;   // steps ahead to look for migration
    double phase17_accuracy_threshold         = 60.0;// disable if accuracy drops below this (%)
    double phase17_net_benefit_threshold_s    = 0.0; // disable if net_benefit drops below this

    // ==================== PHASE 16: MULTI-STRATEGY DECISION ENGINE ====================
    // Evaluates all active strategies together, detects benefit conflicts, resolves
    // them via margin-based comparison, and outputs a combined strategy selection with
    // a confidence score. Purely advisory — no physics modified.
    bool   enable_phase16                   = false;
    double phase16_conflict_margin_s        = 0.05;  // benefit gap required to resolve a conflict
    int    phase16_min_evals_for_confidence = 3;     // evals before confidence score is valid
    double phase16_benefit_weight           = 0.60;  // confidence: weight of positive-eval rate
    double phase16_stability_weight         = 0.40;  // confidence: weight of rec stability

    // ==================== PHASE 15: HOTSPOT / STORM WORKLOAD GENERATOR ====================
    // When hotspot_workload_type != "standard", initialize_positions places
    // hotspot_particle_fraction of all N particles within a spherical cap of
    // hotspot_cap_cos_angle (cos of angular radius) centered on (1,0,0).
    // The complementary fraction fills the rest of the sphere uniformly.
    // "storm" also adds a time-varying confinement force each step.
    std::string hotspot_workload_type        = "standard"; // "standard"|"hotspot"|"storm"
    double      hotspot_particle_fraction    = 0.65;       // fraction of N placed in cap
    double      hotspot_cap_cos_angle        = 0.70;       // cap edge: acos(0.7)≈45.6°, ~15% sphere
    bool        hotspot_motion               = false;      // set true when storm center moves
    double      hotspot_motion_rate          = 0.002;      // rad/step (≈0.11°/step)
    double      hotspot_storm_force_strength = 0.10;       // tangential force toward storm center

    // ==================== PHASE 14: DYNAMIC HELPER PROCESSING UNITS ====================
    // When enabled, overloaded ranks are paired with underloaded helper ranks at each
    // Phase 9 evaluation window. The helper performs a diagnostic handshake that
    // demonstrates the helper protocol overhead, measures load imbalance, and triggers
    // Phase 12 escalation if the imbalance persists beyond persist_escalate_windows.
    // Load ratio = max_rank_step_time / avg_rank_step_time; helper fires when > threshold.
    // Phase 13 event sync fires on every helper assignment/release (state change).
    bool   enable_phase14                         = false;
    double phase14_load_ratio_threshold           = 1.30;  // max/avg step time ratio to trigger helper
    int    phase14_persist_escalate_windows       = 3;     // windows before escalating to Phase 12
    int    phase14_max_active_helpers             = 4;     // max concurrent helper pairs (reserved)
    double phase14_release_ratio_threshold        = 1.10;  // release helper when load drops below this

    // Replaces interval-based global sync with event-driven synchronization.
    // Sync fires when any monitored metric exceeds its change threshold, a Phase 12
    // redistribution event occurs, or the safety timeout expires.
    // Compatible with Phase 6B (P6B still classifies stability inside each sync call).
    bool   enable_phase13                         = false;
    double phase13_temp_change_threshold          = 0.05;  // P6B instability signal → temp/vel event
    double phase13_vel_change_threshold           = 0.05;  // (shares P6B instability; reserved for future)
    double phase13_migration_burst_threshold      = 0.50;  // migration rate increase > 50% = event
    double phase13_ghost_spike_threshold          = 0.30;  // ghost rate increase > 30% = event
    double phase13_imbalance_change_threshold     = 0.10;  // Phase 11 CV change > 10% = event
    int    phase13_safety_timeout_steps           = 50;    // force sync at least every N steps

    // ==================== PHASE 12: REAL ADAPTIVE HEX REDISTRIBUTION ====================
    // When enabled, Phase 12 triggers domain ownership rebalancing when per-rank particle
    // count imbalance (CV > trigger threshold) is detected. It calls the existing
    // rebalance_domain_ownership_by_particle_count() API, which redistributes domain→rank
    // assignments so each rank processes an equal share of particles. Affected particles are
    // migrated to their new owner rank on the next integrate_step() call.
    // Requires --phase9 for the evaluation cadence; pairs with --phase11 for full stack.
    bool   enable_phase12                   = false;
    int    phase12_cooldown_windows         = 5;     // eval windows between redistribution events
    double phase12_trigger_cv_threshold     = 0.05;  // per-rank CV above this = trigger redistribution
    int    phase12_max_redistributions      = 10;    // safety cap on total redistribution events per run

    // ==================== PHASE 11: ADAPTIVE HEX REFINEMENT / COARSENING ====================
    // Virtual refinement layer: monitors per-domain load balance and adjusts virtual
    // refinement levels without restructuring MPI topology. Overloaded domains are
    // flagged as refined and protected from Phase 8 ghost shrinking. Underloaded domains
    // are flagged as coarsened and allowed more aggressive ghost shrinking.
    // Runs inside Phase 9's evaluation cadence when both are enabled.
    // Controllable by Phase 9 (monitoring), Phase 10 (auto-trigger), and future Phase 16.
    bool   enable_phase11                       = false;
    double phase11_overload_particle_threshold  = 1.40;  // ratio above mean count = overloaded
    double phase11_underload_particle_threshold = 0.60;  // ratio below mean count = underloaded
    int    phase11_refine_windows_req           = 2;     // consecutive overload windows before refine
    int    phase11_coarsen_windows_req          = 3;     // consecutive underload windows before coarsen
    int    phase11_max_refinement_level         = 2;     // max virtual subdivision depth
    bool   phase11_couple_phase8               = true;   // protect hot domains / aggressively shrink cold

    // ==================== PHASE 10: AUTOMATIC STRATEGY EXECUTION ====================
    // When enabled, the Phase 9 controller applies automatic parameter adjustments:
    //   Phase 6B: tunes phase6b_max_interval ceiling (sync-skip aggressiveness)
    //   Phase 8:  tunes phase8_ghost_region_min    (ghost-shrink aggressiveness)
    //   Phase 7:  reports priority signal only; behavior unchanged.
    // Adjustments are gradual (one step per activation) with hysteresis to prevent
    // oscillation. All decisions are made on rank 0 and broadcast to all ranks.
    bool   enable_phase10                 = false;
    int    phase10_hysteresis_windows     = 2;      // consecutive eval windows before acting
    int    phase10_p6b_interval_step      = 5;      // added/removed steps to phase6b_max_interval
    double phase10_p8_aggressiveness_step = 0.05;   // change in ghost_region_min per action (x boundary_fraction)
    double phase10_p8_min_floor           = -1.0;   // < 0: auto = 0.50 x boundary_fraction

    // ==================== PHASE 9: REAL-TIME OPTIMIZATION STRATEGY CONTROLLER ====================
    // Monitors per-window timing metrics and reports which optimization strategy the controller
    // would activate. Instrumentation + reporting ONLY — does NOT modify Phase 6B intervals,
    // Phase 8 fractions, or any other simulation behaviour. Identifies bottlenecks and prints
    // actionable decisions in [STRATEGY_CONTROLLER].
    bool   enable_phase9                         = false;
    int    phase9_eval_window_steps              = 25;    // steps between controller evaluations
    double phase9_ghost_bottleneck_threshold     = 0.30;  // ghost_time / total_time >= this = bottleneck
    double phase9_sync_bottleneck_threshold      = 0.20;  // sync_time  / total_time >= this = bottleneck
    double phase9_migration_bottleneck_threshold = 0.20;  // mig_time   / total_time >= this = bottleneck
    double phase9_force_bottleneck_threshold     = 0.50;  // force_time / total_time >= this = bottleneck

    // ==================== PHASE 6A: SYNC CHANGE ANALYSIS ====================
    // Relative-change threshold for classifying a sync call as potentially skippable.
    // A sync is "potentially skippable" when avg_temperature_kinetic, avg_speed, AND
    // particle_count all changed by less than this fraction since the prior sync.
    // Default 1% (0.01). No syncs are skipped in Phase 6A; this is analysis only.
    double phase6a_change_threshold = 0.01;

    // ==================== DIRECTIONAL GHOST EXCHANGE (Phase 4) ====================
    // Alignment threshold for the velocity-direction ghost predictor.
    // dot(vel_unit, src_to_tgt_unit) must be >= threshold to send ghost.
    // Set -1.0 to disable Phase 4 entirely (predictor and filtering off).
    // 0.0 filters sends to neighbors the particle is moving away from.
    // Higher values (0.1 – 0.3) filter more aggressively.
    // When > -1.0, Phase 3 ghost filtering is automatically activated.
    double phase4_alignment_threshold = 0.0;

    // Safety margin (fraction of domain width) for the boundary-safety check.
    // A particle within this fraction of ANY boundary of the target domain is
    // always sent regardless of alignment.  Must be >= boundary_fraction (0.15)
    // to guarantee zero false negatives vs the corrected ghost exchange.
    // Larger values are more conservative; 0.30 = 2× boundary_fraction.
    // Set -1.0 to auto-inherit boundary_fraction (minimum safe margin).
    double phase4_boundary_safety_margin = 0.30;

    // Velocity uncertainty factor for future-position expansion.
    // future_pos is tested at nominal ± (vel_mag * factor * dt) in the src→tgt
    // direction.  Catches particles whose velocity may change due to forces before
    // the next ghost exchange.  0.5 = half a timestep of velocity-magnitude spread.
    double phase4_velocity_uncertainty_factor = 0.5;

    // ============ GHOST SAFETY-FORCED-SEND IMPROVEMENT (periodic full-sync) ============
    // Root-cause audit found the ONLY mechanism producing a "safety-forced send" today is
    // the periodic full-sync bypass (directional_full_sync_interval_steps): on a full-sync
    // step, ANY pair the alignment filter (Phase 4 Condition A) would have skipped is sent
    // anyway, unconditionally. ghost_safety_mode gates a confidence/hysteresis-based
    // reduction of that blanket override; RuntimeAIManager may recommend
    // ghost_safety_confidence_steps later (see runtime_ai_manager.h), but never mutates
    // ghost_safety_mode itself (mode selection is an experiment control, not a tunable).
    //   0 = legacy   : unchanged behavior (always force-send); default, backward compatible.
    //   1 = shadow   : legacy sends unchanged; the improved rule's decisions and shadow
    //                  validation stats (would-skip / correct / false-negative) are computed
    //                  and reported but never change what is sent.
    //   2 = improved : the confidence/hysteresis rule is allowed to actually skip a
    //                  full-sync-forced send. NOT YET PROVEN SAFE: the original shadow
    //                  gate reused the same boundary/future-position formula already
    //                  computed by the predictor being tested, so it could never
    //                  disagree with it (a tautology) -- see
    //                  ghost_independent_oracle_needed() and
    //                  ghost_oracle_divergence_trace.csv for the follow-up
    //                  investigation. Checksums vs. legacy diverge in practice.
    //                  Opt-in only; disabled by default; automatically falls back to
    //                  legacy for the remainder of the run on any live disagreement.
    //   3 = full_reference : conservative correctness reference. No directional filter,
    //                  no safety predictor, no confidence/hysteresis skip, no Phase 8
    //                  zone skip -- every candidate in target_domains is sent
    //                  unconditionally. Used only to validate other modes; never the
    //                  default, never recommended by RuntimeAIManager.
    int ghost_safety_mode = 0;

    // Number of consecutive confirmed-safe (no false negative observed) evaluations a
    // specific (source_domain, target_domain) direction must accumulate — via the
    // existing Phase 4 false-negative validation loop, which runs every step — before the
    // improved rule will treat a full-sync-forced skip on that direction as trustworthy.
    int ghost_safety_confidence_steps = 20;

    // Validation-only, expensive per-pair audit ([SKIPPED_PAIR_ROW] lines + counters).
    // Computes an actual nearest-real-particle distance and stale-copy lookup for every
    // audited full-sync skip candidate (capped at 2000 rows/rank). Off by default; only
    // meant for the small reproduction workload, never for the official heavy benchmark.
    bool ghost_oracle_audit = false;

    // Per-step divergence trace ([GHOST_STEP_TRACE] + [PARTICLE_CONSERVATION_AUDIT] lines
    // every step). Expensive (gathers all owned particle IDs every step); only meant for
    // the small reproduction workload used to locate the first divergent step.
    bool ghost_divergence_trace = false;

    // ============ MIGRATION COMMUNICATION IMPROVEMENT (this task) ============
    // Root-cause audit found migration_sync_time_s (MPI_Allgather-based per-step peer
    // discovery, in both the full-migration and Phase 7 CONFIRM exchange paths) is the
    // dominant migration sub-bottleneck, and the one that scales worst with MPI rank
    // count -- see migration_final_report.txt. migration_mode replaces that per-step
    // collective discovery with a precomputed, geometry-derived static peer set
    // (DomainDecomposition::get_potential_migration_peer_ranks(), recomputed every
    // rebuild() so it always reflects the current domain-to-rank assignment).
    //   0 = legacy   : unchanged Allgather-based peer discovery; default, backward compatible.
    //   1 = improved : static-peer-set discovery. Every outbound migration's target rank is
    //                  checked against the peer set before use; if any target is NOT a
    //                  potential peer (a violation of the "particles only cross into an
    //                  adjacent domain per step" assumption the existing hysteresis/ghost
    //                  machinery already relies on), migration_mode automatically and
    //                  permanently falls back to legacy for the remainder of the run.
    int migration_mode = 0;

    // ============ GHOST-EXCHANGE COMMUNICATION IMPROVEMENT (this task) ============
    // Root-cause audit (runtime component breakdown, see runtime_breakdown_final_report.txt)
    // found ghost_exchange is the single largest runtime component at EVERY scale tested
    // (2/4/8/16 PU, 43-53% of total step time), and its total time scales far worse than
    // linearly with rank count (5.7x from 2PU to 16PU for 8x the ranks) with a U-shaped
    // per-step curve that gets WORSE again at 16PU -- the identical symptom, and the
    // identical root cause, as the migration bottleneck fixed in the prior task:
    // finalize_ghost_exchange()'s exchange_and_deliver lambda and
    // begin_nonblocking_ghost_exchange() (Phase 35) both use a per-step
    // MPI_Allgather-based peer-discovery collective. ghost_comm_mode reuses the SAME
    // precomputed static peer set already built for migration
    // (DomainDecomposition::get_potential_migration_peer_ranks()) -- valid here with an
    // EVEN STRONGER safety guarantee than migration's, because ghost packets are, by
    // construction, always targeted at exactly source_domain.neighbor_domain_ids
    // (see get_exchange_targets()/prepare_ghost_exchange()) -- never a
    // particle-position/velocity-dependent target the way a migrating particle's
    // destination is, so there is no physical "skip" edge case possible.
    //   0 = legacy   : unchanged Allgather-based peer discovery; default, backward compatible.
    //   1 = improved : static-peer-set discovery, applied to BOTH the blocking
    //                  (finalize_ghost_exchange) and non-blocking (Phase 35) ghost
    //                  exchange paths. A defense-in-depth safety check + automatic
    //                  same-run fallback to legacy is included even though the peer set
    //                  is provably exact by construction (not merely a safe superset).
    int ghost_comm_mode = 0;
};

#endif