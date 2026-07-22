// ==================== simulation.h (WITH THERMAL COLLISIONS) ====================
#ifndef SIMULATION_H
#define SIMULATION_H

#include "particle.h"
#include "params.h"
#include "geometry.h"
#include "forces.h"
#include "collisions.h"
#include "domain_decomposition.h"
#include "io.h"
#include <vector>
#include <memory>
#include <fstream>
#include "atmosphere_analyzer.h"
#include "flow_tracker.h"
#include "hier_sync.h"
#include "ai_decision_gate.h"
#include "runtime_ai_manager.h"
#include <unordered_map>
#include <cstdint>

// Timing snapshot returned to the auto-tuner after a benchmark run.
struct SimTimingResult {
    double    total_elapsed_s          = 0.0;
    double    migration_s              = 0.0;
    double    ghost_exchange_s         = 0.0;
    double    force_compute_s          = 0.0;
    double    sync_barriers_s          = 0.0;
    int       local_particles          = 0;
    int       local_domains            = 0;
    int       cross_rank_edges_after   = 0;
    // Ghost-zone ownership hysteresis counters (rank-local; caller aggregates)
    long long hysteresis_avoided       = 0;    // migrations deferred by hysteresis
    long long hysteresis_confirmed     = 0;    // migrations that actually happened
    double    hysteresis_reduction_pct = 0.0;  // avoided / (avoided+confirmed) * 100
};

// ==================== Phase 34: AI Parameter Tuning — per-candidate statistics ====================
struct P34Candidate {
    double value          = 0.0;
    int    trials         = 0;
    double avg_reward     = 0.0;
    double best_reward    = -1e30;
    double last_reward    = 0.0;
    int    selected_count = 0;
};

struct P34Param {
    std::string              phase;         // "p29","p30","p31","p31b","p32"
    std::string              name;          // exact params.h field name
    std::vector<double>      candidates;    // always 3 values
    int                      selected_idx  = 0;
    bool                     was_changed   = false;
    double                   old_value     = 0.0;
    std::vector<P34Candidate> stats;        // per-candidate bandit stats
    // Task 10, Part 3: index into `candidates` matching the VALIDATED
    // manual/default value captured before Phase 34 changes anything this
    // run -- the "best known configuration" floor for this one parameter.
    int                      best_known_idx = 0;
};

// Task 10, Part 6: one quarantined (PU/threads/workload/domain/parameter)
// combination that was measured to regress performance. Persisted to
// params.performance_blacklist_file, a NEW file (existing ai_*.csv formats
// are untouched -- Part 6's backward-compatibility requirement).
struct PerformanceBlacklistEntry {
    std::string context_key;     // pu/threads/workload/domain signature
    std::string param_name;
    double      candidate_value  = 0.0;
    double      observed_regression_pct = 0.0;
    int         trials           = 1;
    double      confidence       = 0.0;
    std::string date_time;
    std::string run_id;
};

// ==================== Phase 33B: per-window record for persistent AI history ====================
// One entry is appended per Phase 33 eval window when --ai-memory is active.
// Written to ai_run_history.csv at end of run() by rank 0.
struct P33BWindowRecord {
    std::string context_key;
    int         pu_count          = 0;
    std::string workload;
    int         particle_count    = 0;
    int         step_count        = 0;
    int         state_id          = 0;
    int         action_id         = 0;
    double      reward            = 0.0;
    double      q_before          = 0.0;
    double      q_after           = 0.0;
    std::string selected_phases;
    double      ghost_time        = 0.0;
    double      mig_time          = 0.0;
    double      force_time        = 0.0;
    double      sync_time         = 0.0;
    double      load_cv           = 0.0;
    double      phase29_skip_rate = 0.0;
    double      phase30_reduction = 0.0;
    double      phase31_accuracy  = 0.0;
    double      phase31b_used_pct = 0.0;
    int         phase32_splits    = 0;
    int         phase32_merges    = 0;
    int         integration_ok    = 1;  // filled at end-of-run from RunSummary
    int         determinism_valid = 1;  // filled at end-of-run from RunSummary
};

// ==================== Phase 37: per-window decision record ====================
struct P37ComboRec {
    int    trials      = 0;
    double avg_reward  = 0.0;
    double best_reward = -1.0e30;
    double last_rt     = 0.0;
    int    val_ok      = 0;
    int    val_fail    = 0;
};

struct P37Decision {
    int         window         = 0;
    std::string bottleneck;
    double      expected_gain  = 0.0;
    std::string chosen_action;
    std::string reason;
    double      confidence     = 0.0;
    bool        safe_switch    = true;
    uint32_t    prev_combo     = 0;
    uint32_t    new_combo      = 0;
    double      current_reward = 0.0;

    // ---- Runtime bottleneck classifier (reporting only; see integrate_step()) ----
    double      force_share               = 0.0;
    double      ghost_share               = 0.0;
    double      migration_share           = 0.0;
    double      sync_share                = 0.0;
    double      imbalance_ratio           = 0.0;
    double      classification_confidence = 0.0;
    bool        rank_consistency          = true;
    bool        classifier_validation     = true;
};

// ==================== Shared AI decision-gate per-window log ====================
// One record per gate evaluation (see ai_decision_gate.h). A given window can
// produce zero, one, or two records (Phase 33 and Phase 37 each fire on their
// own eval-window cadence and each call the shared gate independently).
struct AIGateDecisionLog {
    int                   window                    = 0;
    AIDecisionSourcePhase source_phase              = AIDecisionSourcePhase::Phase37;
    std::string           recommended_action;
    AIDecisionMode        decision_mode             = AIDecisionMode::Exploitation;
    AIBottleneckCategory  selected_bottleneck       = AIBottleneckCategory::Unknown;
    double                classifier_confidence     = 0.0;
    int                   bottleneck_persistence    = 0;
    double                expected_gain_raw         = 0.0;
    double                expected_gain_normalized  = 0.0;
    AIExpectedGainUnit    expected_gain_unit        = AIExpectedGainUnit::Score;
    double                recommendation_confidence = 0.0;
    double                minimum_expected_gain             = 0.0;
    double                minimum_recommendation_confidence = 0.0;
    double                minimum_classifier_confidence      = 0.0;
    int                   cooldown_remaining_before = 0;
    AIGateResult          gate_result               = AIGateResult::Reject;
    AIRejectionReason     rejection_reason          = AIRejectionReason::None;
    std::string           final_action;
    int                   cooldown_remaining_after  = 0;
    bool                  rank_consistency          = true;
    bool                  validation                = true;
};

// ==================== RuntimeAIManager per-window / per-recommendation log ====================
// See runtime_ai_manager.h. Human-readable target/action strings are built
// only for THIS reporting log -- the DecisionPlan itself (the thing that's
// actually MPI-transported and applied) stays string-free.
struct RAIRecommendationLogEntry {
    int               rec_id             = -1;
    RecSource         source             = RecSource::Phase37;
    RecCategory       category           = RecCategory::NoOp;
    std::string       target;
    std::string       requested_action;
    bool              accepted           = false;
    AIRejectionReason rejection_reason   = AIRejectionReason::None;
    int               conflict_winner_id = -1;
    double            expected_gain      = 0.0;
    double            confidence         = 0.0;
    AIDecisionMode    decision_mode      = AIDecisionMode::Exploitation;
};

struct RAIManagerWindowLog {
    int       window                    = 0;
    long long plan_sequence             = 0;
    int       recommendations_received  = 0;
    int       recommendations_valid     = 0;
    int       recommendations_accepted  = 0;
    int       recommendations_rejected  = 0;
    int       phase33_recommendations   = 0;
    int       phase34_recommendations   = 0;
    int       phase36_recommendations   = 0;
    int       phase37_recommendations   = 0;
    int       legacy_recommendations    = 0;
    int       conflicts_detected        = 0;
    int       conflicts_resolved        = 0;
    int       gate_rejections           = 0;
    std::string final_action;
    uint32_t  final_combo_before        = 0;
    uint32_t  final_combo_after         = 0;
    int       phase_changes_count       = 0;
    int       parameter_changes_count   = 0;
    bool      rollback_planned          = false;
    uint64_t  decision_hash             = 0;
    bool      broadcast_complete        = true;
    bool      applied_once              = true;
    bool      rank_consistency          = true;
    bool      validation                = true;
    std::vector<RAIRecommendationLogEntry> recommendation_results;
};

// ==================== Phase 19B: per-run summary for KB write ====================
// Populated at the end of run() using MPI-max timing values.
// All fields are safe to read from ConsoleApplication1.cpp after run() returns.
struct RunSummary {
    double runtime_s             = 0.0;
    double ghost_exchange_time_s = 0.0;
    double migration_time_s      = 0.0;
    double sync_time_s           = 0.0;
    double force_time_s          = 0.0;
    double load_ratio            = 1.0;
    double net_phase12_s         = 0.0;
    double net_phase13_s         = 0.0;
    double net_phase14_s         = 0.0;
    double net_phase17_s         = 0.0;
    double net_phase18_s         = 0.0;
    double net_phase23_s         = 0.0;
    double net_phase24_s         = 0.0;
    double net_phase25_s         = 0.0;
    double net_phase26_s         = 0.0;
    double net_phase27_s         = 0.0;
    std::string rec_phase12;
    std::string rec_phase13;
    std::string rec_phase14;
    std::string rec_phase17;
    std::string rec_phase18;
    std::string rec_phase23;
    std::string rec_phase24;
    std::string rec_phase25;
    std::string rec_phase26;
    std::string rec_phase27;
    double phase23_ghost_reduction_pct = 0.0;
    bool   phase23_safe          = true;
    int    phase23_adapted_domains = 0;
    double phase24_sync_reduction_pct = 0.0;
    bool   phase24_safe          = true;
    int    phase24_syncs_triggered = 0;
    double phase25_comm_reduction_pct = 0.0;
    long long phase25_bytes_saved = 0;
    bool   phase25_safe          = true;
    long long phase25_ownership_transfers = 0;
    double phase26_comm_reduction_pct = 0.0;
    long long phase26_bytes_saved = 0;
    bool   phase26_safe          = true;
    int    phase26_double_eval_boundaries = 0;
    int    phase27_splits        = 0;
    int    phase27_merges        = 0;
    double phase27_load_improvement = 0.0;
    int    phase27_rollback_count = 0;
    bool   phase27_safe          = true;
    double phase27_comm_overhead_s = 0.0;
    long long phase27_bytes_sent = 0LL;
    int    phase27_hops_avoided  = 0;
    bool   phase27_comm_safe     = true;
    bool determinism_valid       = true;
    bool integration_ok          = true;
    // Non-local integration diagnostic (ghost particles detected in integrate_step)
    int    nonlocal_warn_count     = 0;   // steps where a non-local particle was found
    int    nonlocal_first_rank     = -1;
    int    nonlocal_first_domain   = -1;
    int    nonlocal_first_particle = -1;
    // Low-PU integration diagnosis: Phase 12 rebalance migration stats
    int    domains_per_rank        = 0;   // domains on rank 0 at end of run
    long long p12_rebalance_migrated = 0; // particles migrated immediately after Phase 12 rebalance
    // First-nonlocal failure trace
    int    nonlocal_first_step         = -1;  // step when first nonlocal warning fired
    int    nonlocal_first_expected_rank = -1; // rank that should own the failing domain (-1=invalid)
    bool   nonlocal_first_is_ghost     = false;
    int    last_p12_step               = -1;  // step when Phase 12 last rebalanced
    int    last_p23_step               = -1;  // step when Phase 23 last resized ghost
    int    last_p25_step               = -1;  // step when Phase 25 last transferred ownership
    int    last_p27_step               = -1;  // step when Phase 27 last split/merged
    // Phase 29: Adaptive Ghost Communication Scheduling
    int    phase29_total_saved         = 0;   // ghost exchanges skipped this run
    double phase29_avg_interval        = 1.0; // mean interval between exchanges
    int    phase29_max_interval_seen   = 1;   // largest interval achieved
    int    phase29_min_interval_seen   = 1;   // smallest interval observed
    int    phase29_emergency_syncs     = 0;   // safety-gate-triggered forced exchanges
    double phase29_ghost_time_saved    = 0.0; // estimated ghost time saved (s)
    double phase29_prediction_accuracy = 1.0; // displacement-based accuracy proxy
    bool   phase29_safe                = true;// no correctness violations
    std::string rec_phase29;                  // "continue" | "tune" | "not_evaluated"
    double net_phase29_s               = 0.0; // net benefit estimate (s)
    // Phase 30: Adaptive Ghost Region Size
    int    phase30_regions_expanded    = 0;   // domains where ghost zone was widened
    int    phase30_regions_shrunk      = 0;   // domains where ghost zone was narrowed
    double phase30_avg_ghost_width     = 1.0; // avg ghost fraction (multiple of boundary_fraction)
    double phase30_min_ghost_width     = 1.0; // min ghost fraction seen
    double phase30_max_ghost_width     = 1.0; // max ghost fraction seen
    long long phase30_ghost_before     = 0;   // cumulative ghost count at first eval
    long long phase30_ghost_after      = 0;   // cumulative ghost count at run end
    double phase30_ghost_reduction_pct = 0.0; // estimated reduction vs boundary_fraction baseline
    double phase30_missed_neighbor_risk= 0.0; // max velocity-based risk ratio seen
    bool   phase30_safe                = true;// no false negatives or ownership errors
    std::string rec_phase30;
    double net_phase30_s               = 0.0; // estimated ghost time saved (s)
    // Phase 31: Receiver-Side Predictive Migration
    int    phase31_predicted_incoming        = 0;   // total predictions made (outgoing)
    int    phase31_confirmed_predictions     = 0;   // outgoing predictions that materialized
    int    phase31_false_predictions         = 0;   // outgoing predictions that expired without migration
    double phase31_prediction_accuracy_pct   = 0.0; // confirmed / (confirmed + false) × 100
    int    phase31_receiver_prepared_hits    = 0;   // incoming predictions verified on receiver
    int    phase31_receiver_prepared_misses  = 0;   // incoming predictions expired without arrival
    double phase31_migration_latency_saved_s = 0.0; // estimated latency saved by preparation
    double phase31_migration_time_before     = 0.0; // migration_time_s snapshot before Phase 31 steady-state
    double phase31_migration_time_after      = 0.0; // migration_time_s at end of run
    bool   phase31_safe                      = true;// no early ownership or duplicates
    std::string rec_phase31;
    double net_phase31_s                     = 0.0;
    // Phase 31B: Adaptive Gaussian Receiver-Side Predictive Migration
    int    phase31b_predictions_sent         = 0;   // high-confidence Gaussian predictions sent
    int    phase31b_predictions_used         = 0;   // predictions confirmed as arrivals (hashmap hits)
    int    phase31b_predictions_expired      = 0;   // cache entries evicted without use
    double phase31b_used_prediction_percent  = 0.0; // used/sent × 100
    int    phase31b_horizon_increases        = 0;   // horizon up-adjustments (good feedback)
    int    phase31b_horizon_decreases        = 0;   // horizon down-adjustments (poor feedback)
    int    phase31b_hashmap_hits             = 0;   // arrivals found in recv cache
    int    phase31b_hashmap_misses           = 0;   // arrivals NOT in recv cache
    double phase31b_avg_horizon              = 3.0; // avg adaptive horizon (steps)
    int    phase31b_min_horizon              = 3;   // min horizon seen
    int    phase31b_max_horizon              = 3;   // max horizon seen
    bool   phase31b_safe                     = true;
    std::string rec_phase31b;
    double net_phase31b_s                    = 0.0;

    // Phase 32: Adaptive Hexagonal Refinement and Coarsening
    int    phase32_splits                = 0;   // total refinement events (multi-neighbor splits)
    int    phase32_merges                = 0;   // total coarsening events (multi-neighbor merges)
    int    phase32_domains_before        = 0;   // non-empty local domains at last eval
    int    phase32_domains_after         = 0;   // non-empty local domains after Phase 32 actions
    int    phase32_ghost_edges_before    = 0;   // sum of neighbor_domain_ids sizes (directed edges)
    int    phase32_ghost_edges_after     = 0;
    double phase32_avg_particles_before  = 0.0; // avg particles per non-empty local domain
    double phase32_avg_particles_after   = 0.0;
    double phase32_load_cv_before        = 0.0;
    double phase32_load_cv_after         = 0.0;
    bool   phase32_safe                  = true;
    std::string rec_phase32;
    double net_phase32_s                 = 0.0;

    // Phase 33: AI Optimization Manager (Q-learning)
    int    phase33_windows_evaluated     = 0;   // total eval windows completed
    int    phase33_last_state            = 0;   // state index at last eval
    int    phase33_last_action           = 0;   // action index at last eval
    double phase33_last_reward           = 0.0; // reward received at last eval
    double phase33_q_before              = 0.0; // Q(s,a) before last update
    double phase33_q_after               = 0.0; // Q(s,a) after update
    double phase33_confidence            = 0.0; // max Q / (max-min Q range) for current state
    int    phase33_learning_iteration    = 0;   // total Q-table updates
    bool   phase33_safe                  = true;
    bool   phase33_mpi_safe              = true;  // all-rank phase-flag agreement
    int    phase33_global_decisions      = 0;     // windows that used global state
    std::string rec_phase33;
    double net_phase33_s                 = 0.0;

    // Phase 33B: Persistent AI Learning Memory
    bool   phase33b_loaded_existing  = false;
    int    phase33b_entries_loaded   = 0;
    int    phase33b_entries_saved    = 0;
    bool   phase33b_save_success     = false;
    bool   phase33b_history_success  = false;
    bool   phase33b_load_success     = true;
    bool   phase33b_safe             = true;
    std::string rec_phase33b;

    // Phase 34: AI Parameter Tuning Manager
    bool        phase34_enabled            = false;
    bool        phase34_mem_loaded         = false;
    int         phase34_params_total       = 0;
    int         phase34_params_changed     = 0;
    bool        phase34_reverted           = false;
    double      phase34_reward             = 0.0;
    bool        phase34_safe               = true;
    int         phase34_unsafe_reverts     = 0;
    std::string phase34_param_decisions;   // "|"-delimited records, ";" between params
    // Phase 35
    bool   phase35_enabled          = false;
    int    phase35_interior_count   = 0;
    int    phase35_boundary_count   = 0;
    double phase35_overlap_time_s   = 0.0;
    double phase35_mpi_wait_time_s  = 0.0;
    double phase35_hidden_comm_pct  = 0.0;
    bool   phase35_fallback_used    = false;
    bool   phase35_integration_ok   = true;
    bool   phase35_determinism_ok   = true;
    long long phase35_steps_overlapped = 0;

    // Phase 36: AI Strategy Combination Manager (populated in ConsoleApplication1.cpp)
    bool        phase36_enabled           = false;
    int         phase36_combo_mask        = 0;
    std::string phase36_selected_phases;
    double      phase36_combo_reward      = 0.0;
    double      phase36_combo_confidence  = 0.0;
    bool        phase36_safe_default_used = false;
    bool        phase36_validation        = false;

    // Phase 37: Autonomous AI Runtime Controller
    bool                     phase37_enabled                = false;
    int                      phase37_phase_changes          = 0;
    int                      phase37_parameter_changes      = 0;
    int                      phase37_rollbacks              = 0;
    std::string              phase37_current_configuration;
    double                   phase37_confidence             = 0.0;
    bool                     phase37_validation             = false;
    std::vector<P37Decision> phase37_decisions;

    // Shared AI decision gate (see ai_decision_gate.h)
    std::vector<AIGateDecisionLog> ai_gate_decisions;
    long long ai_gate_recommendations_evaluated                     = 0;
    long long ai_gate_accepted_switches                             = 0;
    long long ai_gate_rejected_switches                             = 0;
    long long ai_gate_negative_gain_switches_blocked                = 0;
    long long ai_gate_low_gain_switches_blocked                     = 0;
    long long ai_gate_low_recommendation_confidence_switches_blocked = 0;
    long long ai_gate_low_classifier_confidence_switches_blocked    = 0;
    long long ai_gate_insufficient_persistence_switches_blocked     = 0;
    long long ai_gate_cooldown_switches_blocked                     = 0;
    long long ai_gate_dependency_switches_blocked                   = 0;
    long long ai_gate_unrelated_bottleneck_switches_blocked         = 0;
    long long ai_gate_exploration_switches                          = 0;
    long long ai_gate_exploitation_switches                         = 0;
    long long ai_gate_negative_gain_exploitation_switches           = 0;
    long long ai_gate_rank_consistency_failures                     = 0;
    bool      ai_gate_validation                                    = true;

    // RuntimeAIManager (see runtime_ai_manager.h)
    std::vector<RAIManagerWindowLog> rai_window_logs;
    long long rai_plans_created               = 0;
    long long rai_plans_broadcast             = 0;
    long long rai_plans_applied               = 0;
    long long rai_rollbacks_created           = 0;
    long long rai_recommendations_received    = 0;
    long long rai_recommendations_accepted    = 0;
    long long rai_recommendations_rejected    = 0;
    long long rai_conflicts_detected          = 0;
    long long rai_conflicts_resolved          = 0;
    long long rai_illegal_runtime_flag_writes      = 0;
    long long rai_illegal_runtime_parameter_writes = 0;
    long long rai_duplicate_applications       = 0;
    long long rai_rank_consistency_failures    = 0;
    // Task 7: benign, non-gating -- see ManagerStats::local_recommendation_disagreement_count.
    long long rai_local_recommendation_disagreement_count = 0;
    bool      rai_validation                   = true;
    // Task 7: explicit, separately-reported markers for the two checks that
    // now actually gate rai_validation (see process_and_apply_recommendations).
    bool      rai_received_plan_consistency    = true;
    bool      rai_applied_state_consistency    = true;

    // Task 10: performance no-regression guarantee markers (Part 12).
    bool        performance_baseline_initialized  = false;
    bool        best_known_configuration_valid    = false;
    bool        performance_candidate_evaluated   = false;
    std::string candidate_outcome                 = "noop";  // accepted|rejected|rollback|noop
    bool        performance_regression_detected    = false;
    bool        performance_rollback_applied       = false;
    bool        harmful_configuration_quarantined  = false;
    bool        safe_mode_exploration_disabled     = false;
    bool        performance_no_regression_validation = true;
    std::string ai_mode_label = "train";
    int         p34_rollbacks_created = 0;
    int         p34_noop_count        = 0;
};

class Simulation {
public:
    Simulation(Params& params, const std::vector<MoleculeType>& types, int mpi_rank = 0, int mpi_world_size = 1);

    void initialize();
    void run();
    bool restart_from_checkpoint(const std::string& filename);

    // Auto-tuner accessors — do not call during normal simulation run.
    SimTimingResult get_timing_result(double total_elapsed_s) const;
    int  get_local_particle_count()  const { return static_cast<int>(particles.size()); }
    bool domain_assignment_valid()   const;
    bool ghost_exchange_valid()      const;

    // Controlled benchmarking (Section 6/13): this rank's LOCAL contribution
    // to the state checksum, computed the same way as the existing
    // [DETERMINISM] block's post-run checksums (weighted sums keyed by
    // original_id+1, domain XOR) -- the caller MPI-reduces across ranks and
    // combines into one hash. Exposed as a public method so it can be called
    // right after initialize() (for CONTROLLED_BENCHMARK_IDENTITY's
    // initial_state_checksum) as well as reused by future repeatability
    // tooling, without duplicating the weighting logic a second time.
    struct StateChecksumLocal {
        double   sum_pos   = 0.0;
        double   sum_vel   = 0.0;
        double   sum_kin   = 0.0;
        uint64_t xor_domain = 0;
        int      local_particle_count = 0;
    };
    StateChecksumLocal compute_local_state_checksum() const;

    // End-to-end timing (Section 12): AI memory CSV load/save wall time
    // accumulated across Phase 33B/34/37's calls (see the members' own
    // comment for what is and is not included).
    double get_ai_memory_load_s() const { return ai_memory_load_s_; }
    double get_ai_memory_save_s() const { return ai_memory_save_s_; }

private:
    Params& params;
//    Params params;
    std::vector<MoleculeType> mol_types;
    std::vector<Particle> particles;
    int mpi_rank = 0;
    int mpi_world_size = 1;
    int  nonlocal_warn_count_          = 0;    // steps with non-local particle found (diagnostic)
    int  nonlocal_first_rank_          = -1;
    int  nonlocal_first_domain_        = -1;
    int  nonlocal_first_particle_      = -1;
    int  nonlocal_first_step_          = -1;   // step index of first warning
    int  nonlocal_first_expected_rank_ = -1;   // rank that owns the failing domain
    bool nonlocal_first_is_ghost_      = false;
    int  last_p12_step_                = -1;
    int  last_p23_step_                = -1;
    int  last_p25_step_                = -1;
    int  last_p27_step_                = -1;
    int  last_p32_step_                = -1;
    double timing_migration_exchange_s = 0.0;
    double timing_ghost_exchange_s = 0.0;
    double timing_force_compute_s = 0.0;
    double timing_sync_barriers_s = 0.0;
    // Runtime component breakdown (this task): additive, read-only wall-clock timers
    // around EXISTING call boundaries -- none of these change what the wrapped code
    // does, only measure it. Do not touch AI decision logic or phase internals when
    // reading these; they wrap process_and_apply_recommendations() and
    // assign_particles_to_grid() from the OUTSIDE only.
    double timing_ai_overhead_s   = 0.0; // process_and_apply_recommendations() wall time (total, unchanged from prior task)
    double timing_grid_rebin_s    = 0.0; // assign_particles_to_grid() wall time (memory/reorg proxy)

    // AI overhead sub-component breakdown (this task): additive, read-only timers
    // wrapping EXISTING call boundaries inside process_and_apply_recommendations() and
    // sync_decision_plan() from the outside only -- no AI decision logic touched.
    double timing_ai_pending_check_s     = 0.0; // the unconditional per-step MPI_Allreduce(MAX) "anything pending?" check
    double timing_ai_build_plan_s        = 0.0; // build_plan() -- local, no MPI (gate eval, dedup, Q/param/combo-table reads happen upstream in each phase's own submission code, not here)
    double timing_ai_sync_bcast_s        = 0.0; // sync_decision_plan(): the 2 MPI_Bcast calls (ints + doubles payload)
    double timing_ai_sync_consistency_s  = 0.0; // sync_decision_plan(): the MPI_Allreduce(MIN) rank-consistency check
    double timing_ai_apply_s             = 0.0; // apply_decision_plan() -- local parameter/flag writes, no MPI
    double timing_ai_logging_s           = 0.0; // rank-0-only RAIManagerWindowLog construction/print
    long long ai_step_checks_count       = 0;   // process_and_apply_recommendations() call count (== steps it was called)
    long long ai_plan_processed_count    = 0;   // subset where global_pending!=0 (build_plan/sync/apply actually ran)
    double timing_total_step_s = 0.0;
    long long local_integrated_particle_updates = 0;
    int total_steps_completed = 0;

    // Speculative force prediction diagnostics
    struct SpeculativeForceStats {
        long long predicted_force_used_count = 0;
        long long force_recompute_count      = 0;
        double    total_prediction_error     = 0.0;
        long long error_sample_count         = 0;
        double    saved_wait_time_estimate_s = 0.0;
    };
    static constexpr double PREDICTION_ERROR_THRESHOLD = 0.5;
    SpeculativeForceStats spec_stats_;
    std::vector<Vec3> spec_ghost_acc_buffer_;

    // Ghost-zone ownership hysteresis counters (accumulated over all steps)
    struct HysteresisStats {
        long long avoided_migrations   = 0;  // cross-boundary moves deferred
        long long confirmed_migrations = 0;  // cross-boundary moves executed
    };
    HysteresisStats hysteresis_stats_;

    // ==================== Migration pipeline profiling (this task) ====================
    // All *_time_s_ fields are cumulative, full-run, rank-local wall-clock seconds
    // (MPI_Wtime deltas summed over every step); reduced (SUM/MAX/MIN) across ranks only
    // at report time. Counters are cumulative full-run counts unless noted otherwise.
    double mig_detect_time_s_            = 0.0; // assign_domain_id() pass over all local particles
    double mig_hysteresis_time_s_        = 0.0; // is_in_hysteresis_zone() calls (boundary-crossers only)
    double mig_prediction_lookup_time_s_ = 0.0; // has_prefetched_ghost()+consume_predicted_migration()
    double mig_packing_time_s_           = 0.0; // building MigrationWireParticle / grouping by rank
    double mig_confirmation_time_s_      = 0.0; // Phase 7 MigrationConfirmPacket build+exchange+promote
    double mig_mpi_post_time_s_          = 0.0; // legacy Sendrecv: fused with wait, stays 0 (see report)
    double mig_mpi_wait_time_s_          = 0.0; // point-to-point Sendrecv (count+payload) blocking time
    double mig_unpack_time_s_            = 0.0; // inbound particle validate+push_back (== ownership insert)
    double mig_map_rebuild_time_s_       = 0.0; // domain_decomposition->rebuild() (full O(N) rebuild)
    double mig_ghost_invalidation_time_s_= 0.0; // reset_ghost_exchange_state() portion of rebuild()
    double mig_sync_time_s_              = 0.0; // MPI_Allgather neighbor-flag collectives

    long long mig_particle_records_sent_local_ = 0; // full-run, local, particle units (this rank's sends)
    long long mig_message_count_local_         = 0; // full-run, local, particle-destination-pair units
                                                       // (one message == one nonzero-size Sendrecv payload
                                                       // to one peer rank in one step)
    long long mig_confirmation_requests_local_  = 0;
    long long mig_confirmation_responses_local_ = 0;

    // Message-size distribution buckets (full-run, local, per-message particle counts).
    long long mig_msg_bucket_1_       = 0;
    long long mig_msg_bucket_2_4_     = 0;
    long long mig_msg_bucket_5_16_    = 0;
    long long mig_msg_bucket_17_64_   = 0;
    long long mig_msg_bucket_over64_  = 0;
    long long mig_msg_max_particles_  = 0;

    // Ownership-map profile (full-run, local).
    long long mig_map_full_rebuild_count_        = 0; // rebuild() calls
    long long mig_map_incremental_update_count_  = 0; // stays 0 unless improved mode active
    long long mig_map_particles_reprocessed_     = 0; // sum of particles.size() across all rebuild() calls
    long long mig_map_unchanged_reprocessed_     = 0; // reprocessed - actually-migrated, i.e. avoidable work

    // Predictive migration (Phase 31/31B, and the underlying DomainDecomposition
    // predicted_migration_* diagnostics) profiling. DomainDiagnostics is reset every
    // step by rebuild(), so these are accumulated here, once per step, right after
    // finalize_migration_prediction() and before that step's own rebuild() call.
    long long mig_predicted_candidates_cum_  = 0;
    long long mig_predicted_confirmed_cum_   = 0;
    long long mig_predicted_discarded_cum_   = 0;
    long long mig_prefetched_hits_cum_       = 0;

    // Section 9 (this task): per-step migration conservation validation counters.
    long long mig_conservation_steps_checked_ = 0;
    long long mig_conservation_failures_      = 0;

    // Migration communication improvement: same-run automatic fallback to legacy if a
    // migration ever targets a rank outside the precomputed static peer set.
    bool migration_fallback_triggered_ = false;

    std::unique_ptr<Geometry> geometry;
    std::unique_ptr<Forces> forces;
    std::unique_ptr<Collisions> collisions;
    std::unique_ptr<DomainDecomposition> domain_decomposition;
    std::unique_ptr<IO> io;

    int current_step;
    double current_time;

    Vec3 hot_spot_dir_normalized;

    // === NEW: THERMAL COLLISIONS ===
    void apply_thermal_collisions(double collision_probability);

    // Velocity Verlet integration step
    void integrate_step();
    // Ghost-safety divergence investigation (task: independent oracle / first-divergence
    // trace). tag distinguishes the two checkpoints requested: "pre_integration" (right
    // after forces->compute(), before positions/velocities change -- Section 6) and
    // "post_step" (end of step, after integration -- Section 3's per-step trace). Gated
    // behind params.ghost_divergence_trace; a no-op otherwise. Expensive (gathers all
    // owned particle IDs across ranks every call) -- only for the small reproduction
    // workload, never the official heavy benchmark.
    void print_ghost_step_trace(const char* tag);
    long long expected_particle_count_for_conservation_ = -1;

    // Initialize velocities
    void initialize_velocities(double temperature);

    // Legacy methods (deprecated)
    double compute_environment_temperature(double h) const;
    bool is_in_hot_spot(const Vec3& pos) const;
    double compute_zonal_temperature(const Vec3& pos) const;
    double get_latitude_degrees(const Vec3& pos) const;

    // Initialize with co-rotation
    void initialize_velocities_with_rotation(double temperature);

    // Stability checks
    bool check_timestep_stability() const;
    double compute_total_energy() const;
    double last_total_energy = 0.0;
    int energy_check_counter = 0;
    void check_timestep_quality();

    std::ofstream log_file;

    std::unique_ptr<AtmosphereAnalyzer> atmosphere_analyzer;
    std::unique_ptr<FlowTracker> flow_tracker;

    void update_particle_temperatures();

    double compute_Epot_from_neighbor_list(int);
    double compute_Epot_with_temp(int, double);
    void apply_temperature_iteration();

    void init_particle_tracking(int n_tracked = 500);
    void write_particle_log(int step, double time);

    std::vector<int>         tracked_ids;       // индексы отслеживаемых частиц
    std::vector<std::ofstream> particle_logs;   // файлы, по одному на частицу
    
    std::vector<std::string> particle_fnames;

    struct DomainAggregate {
        int domain_id = -1;
        int region_id = -1;
        int particle_count = 0;
        double sum_temperature_kinetic = 0.0;
        double min_temperature_kinetic = 0.0;
        double max_temperature_kinetic = 0.0;
        double sum_speed = 0.0;
        double max_speed = 0.0;
        double sum_acceleration = 0.0;
        double max_acceleration = 0.0;
        double sum_pressure_like = 0.0;
        double sum_kinetic_energy = 0.0;
    };

    struct RegionalAggregate {
        int region_id = -1;
        int domain_count = 0;
        int particle_count = 0;
        double sum_temperature_kinetic = 0.0;
        double min_temperature_kinetic = 0.0;
        double max_temperature_kinetic = 0.0;
        double sum_speed = 0.0;
        double max_speed = 0.0;
        double sum_acceleration = 0.0;
        double max_acceleration = 0.0;
        double sum_pressure_like = 0.0;
        double sum_kinetic_energy = 0.0;
    };

    struct GlobalAggregate {
        int sync_step = -1;
        int region_count = 0;
        int domain_count = 0;
        int particle_count = 0;
        double sum_temperature_kinetic = 0.0;
        double min_temperature_kinetic = 0.0;
        double max_temperature_kinetic = 0.0;
        double avg_temperature_kinetic = 0.0;
        double sum_speed = 0.0;
        double max_speed = 0.0;
        double avg_speed = 0.0;
        double sum_acceleration = 0.0;
        double max_acceleration = 0.0;
        double avg_acceleration = 0.0;
        double sum_pressure_like = 0.0;
        double avg_pressure_like = 0.0;
        double sum_kinetic_energy = 0.0;
        double total_q_in = 0.0;
        double total_q_out = 0.0;
    };

    HierarchicalSync hier_sync_;
    bool hier_sync_validated_ = false;

    // Phase 6A: sync-change analysis (analysis-only counters, no skips performed)
    long long p6a_total_sync_count_      = 0;
    long long p6a_potentially_skippable_ = 0;
    GlobalAggregate p6a_prev_aggregate_{};
    bool p6a_have_prev_                  = false;

    // Phase 6B: real-time adaptive sync interval
    long long p6b_syncs_performed_     = 0;
    long long p6b_syncs_skipped_       = 0;
    long long p6b_stable_windows_      = 0;
    long long p6b_unstable_windows_    = 0;
    long long p6b_interval_increases_  = 0;
    long long p6b_interval_resets_     = 0;
    int       p6b_consecutive_stable_  = 0;
    bool      p6b_have_prev_           = false;
    bool      p6b_event_sync_ok_       = true;

    // Phase 7: receiver-side predictive migration
    long long p7_full_migrations_        = 0;  // particles sent via full wire payload
    long long p7_confirm_migrations_     = 0;  // particles sent via compact CONFIRM packet
    long long p7_fallback_migrations_    = 0;  // reserved: CONFIRMs that fell back (currently 0)
    long long p7_promoted_ghosts_        = 0;  // successful ghost promotions on receiver side
    long long p7_stale_ghost_failures_   = 0;  // CONFIRMs received with no matching ghost
    bool      p7_validation_ok_          = true;

    // Ghost outbound index: original_id -> list of target ranks this particle was ghosted to.
    // Rebuilt after each ghost exchange; consumed by next step's migration.
    std::unordered_map<int, std::vector<int>> p7_ghost_outbound_ranks_;

    // Ghost inbound index: original_id -> particle snapshot from remote sender.
    // Rebuilt after each ghost exchange; used by receiver to promote ghosts on CONFIRM receipt.
    std::unordered_map<int, Particle> p7_ghost_inbound_map_;

    // Phase 7 analysis (always-on instrumentation, independent of enable_phase7)
    long long p7a_total_mpi_sent_ = 0;  // cumulative FULL migration packets sent across all steps

    // Phase 8: adaptive ghost region per-domain state
    long long p8_resize_events_   = 0;
    long long p8_increase_events_ = 0;
    long long p8_decrease_events_ = 0;
    double    p8_sum_region_size_ = 0.0;  // sum of per-eval effective fractions (for average)
    long long p8_region_count_    = 0;    // number of (domain, eval) samples accumulated
    double    p8_min_region_seen_ = 1e9;
    double    p8_max_region_seen_ = 0.0;
    bool      p8_validation_ok_   = true;
    long long p8_total_ghost_sent_ = 0;   // cumulative ghost particles sent (per-step accumulation)
    int       p8_last_eval_step_   = -1;
    std::vector<long long> p8_prev_boundary_count_;  // boundary count at previous eval (by domain-vector index)
    std::vector<int>       p8_stable_windows_;        // consecutive stable eval windows per domain
    std::vector<int>       p8_active_windows_;        // consecutive active eval windows per domain

    // Phase 23: adaptive dynamic ghost regions (independent of Phase 8)
    long long p23_expand_events_      = 0;
    long long p23_shrink_events_      = 0;
    long long p23_resize_events_      = 0;
    long long p23_ghost_snap_count_   = 0;   // cumulative ghost sent at first eval
    long long p23_ghost_final_count_  = 0;   // cumulative ghost sent at last eval
    int       p23_ghost_snap_step_    = -1;  // step at first eval (-1 = not yet taken)
    long long p23_false_negatives_    = 0;
    long long p23_missing_ghosts_     = 0;
    long long p23_ownership_errors_   = 0;
    bool      p23_safe_               = true;
    int       p23_last_eval_step_     = -1;
    int       p23_adapted_domain_count_ = 0;
    bool      p23_recommend_disable_  = false;
    int       p23_negative_windows_   = 0;   // consecutive windows with negative benefit estimate
    std::vector<long long> p23_prev_boundary_count_;
    std::vector<double>    p23_activity_scores_;
    std::vector<int>       p23_stable_windows_;
    std::vector<int>       p23_active_windows_;
    std::vector<int>       p23_last_action_;   // 0=hold 1=shrink 2=expand
    std::vector<double>    p23_old_size_;      // ghost fraction before last action (for reporting)
    std::vector<double>    p23_new_size_;      // ghost fraction after last action

    // Phase 24: event-based synchronization — continuous metric classification
    // Metrics tracked: energy(boundary proxy), load, migration, ghost, density
    double p24_prev_energy_       = -1.0;  // boundary candidate count proxy
    double p24_prev_load_ratio_   = -1.0;
    double p24_prev_mig_rate_     = -1.0;
    double p24_prev_ghost_rate_   = -1.0;
    double p24_prev_density_      = -1.0;
    // Current deltas (filled at each eval, used for output blocks)
    double p24_energy_delta_      = 0.0;
    double p24_load_delta_        = 0.0;
    double p24_migration_delta_   = 0.0;
    double p24_ghost_delta_       = 0.0;
    double p24_density_delta_     = 0.0;
    double p24_event_score_       = 0.0;
    int    p24_event_type_        = 0;  // 0=NONE 1=MINOR 2=MODERATE 3=MAJOR 4=CRITICAL
    // Sync accounting
    long long p24_sync_opportunities_ = 0;
    long long p24_syncs_triggered_    = 0;
    long long p24_syncs_major_        = 0;
    long long p24_syncs_critical_     = 0;
    // Safety counters
    long long p24_missed_syncs_       = 0;
    long long p24_consistency_errors_ = 0;
    long long p24_ownership_errors_   = 0;
    long long p24_determinism_fails_  = 0;
    bool      p24_safe_               = true;
    bool      p24_recommend_disable_  = false;
    int       p24_last_eval_step_     = -1;
    // Event history accumulation
    long long p24_total_events_       = 0;
    long long p24_major_events_       = 0;
    long long p24_critical_events_    = 0;

    // Phase 25: Receiver-side predictive migration — ghost ownership analysis
    // Counts boundary candidates that have ghost copies in neighboring domains.
    // Those candidates are eligible for lightweight ownership-transfer packets.
    long long p25_candidates_analyzed_     = 0;  // total boundary candidates examined
    long long p25_ownership_transfers_     = 0;  // candidates with valid ghost copy
    long long p25_full_transfers_          = 0;  // candidates without ghost (need full send)
    long long p25_validation_failures_     = 0;  // ghost found but original_id mismatch
    long long p25_fallback_count_          = 0;  // = full_transfers_ + validation_failures_
    long long p25_bytes_saved_             = 0;  // cumulative bytes saved estimate
    long long p25_bytes_total_before_      = 0;  // bytes if all migrations were full
    long long p25_ownership_errors_        = 0;
    long long p25_duplicate_particles_     = 0;
    long long p25_missing_particles_       = 0;
    long long p25_ghost_validation_fails_  = 0;
    bool      p25_safe_                    = true;
    bool      p25_recommend_disable_       = false;
    // Per-sample reporting (first eligible candidate found this eval)
    int       p25_sample_particle_id_      = -1;
    int       p25_sample_receiver_rank_    = -1;
    bool      p25_sample_ghost_exists_     = false;
    bool      p25_sample_ghost_current_    = false;
    int       p25_sample_ghost_age_        = -1;
    bool      p25_sample_ghost_valid_      = false;
    bool      p25_sample_checksum_match_   = false;
    bool      p25_sample_gen_match_        = false;
    std::string p25_sample_transfer_mode_; // "ownership_transfer" | "full_particle_transfer"
    std::string p25_sample_reason_;
    int       p25_sample_src_domain_       = -1;
    int       p25_sample_tgt_domain_       = -1;
    bool      p25_fallback_required_       = false;

    // ---- Phase 26: Double Boundary Evaluation ----
    // Measurement-only: classifies per-boundary cost ratio; ghost exchange unchanged.
    long long p26_bytes_before_            = 0;  // cumulative estimated ghost bytes
    long long p26_bytes_saved_             = 0;  // estimated bytes that DOUBLE_EVAL would save
    int    p26_ghost_messages_before_      = 0;  // cumulative boundary pair exchange count
    int    p26_ghost_messages_saved_       = 0;  // boundary pairs where double-eval applies
    int    p26_total_boundaries_           = 0;  // last-eval boundary pair count
    int    p26_double_eval_count_          = 0;  // last-eval DOUBLE_EVALUATION count
    int    p26_ghost_particles_total_      = 0;  // last-eval total ghost particles
    int    p26_eval_count_                 = 0;  // number of eval windows completed
    int    p26_last_eval_step_             = -1;
    bool   p26_safe_                       = true;
    bool   p26_recommend_disable_          = false;
    int    p26_ownership_errors_           = 0;
    int    p26_duplicate_force_errors_     = 0;  // always 0: measurement-only
    int    p26_ghost_errors_               = 0;
    int    p26_missing_neighbors_          = 0;
    // Sample for output blocks (highest-benefit boundary from last eval)
    int    p26_sample_boundary_id_         = -1;
    int    p26_sample_neighbor_rank_       = -1;
    int    p26_sample_ghost_particles_     = 0;
    long long p26_sample_ghost_bytes_      = 0;
    double p26_sample_comm_cost_           = 0.0;
    double p26_sample_comp_cost_           = 0.0;
    double p26_sample_cost_ratio_          = 0.0;
    double p26_sample_benefit_score_       = 0.0;
    std::string p26_sample_decision_;
    std::string p26_sample_reason_;
    // Hotspot top-3 boundaries (by benefit score)
    std::vector<int>    p26_hotspot_ids_;
    std::vector<double> p26_hotspot_scores_;
    std::vector<bool>   p26_hotspot_selected_;

    // ---- Phase 27: Real Adaptive Hex Topology Controller ----
    int    p27_splits_              = 0;   // total split operations executed
    int    p27_merges_              = 0;   // total merge operations executed
    int    p27_rollback_count_      = 0;   // topology changes rolled back
    bool   p27_safe_                = true;
    bool   p27_recommend_disable_   = false;
    int    p27_eval_count_          = 0;
    int    p27_last_eval_step_      = -1;
    int    p27_cooldown_            = 0;   // remaining cooldown steps
    // Load metrics (snapshot before/after topology change)
    double p27_load_cv_before_      = 0.0;
    double p27_load_cv_after_       = 0.0;
    double p27_avg_load_before_     = 0.0;
    double p27_avg_load_after_      = 0.0;
    double p27_ghost_time_snap_     = 0.0; // ghost time at last topology change
    // Per-domain consecutive load window counters (sized at first eval)
    std::vector<int>    p27_overloaded_windows_;  // windows above high threshold
    std::vector<int>    p27_underloaded_windows_; // windows below low threshold
    std::vector<double> p27_domain_load_;          // current load ratio per domain
    // Last action metadata (for output blocks)
    int    p27_last_split_src_      = -1;
    int    p27_last_split_tgt_      = -1;
    int    p27_last_split_moved_    = 0;
    int    p27_last_merge_dst_      = -1;
    int    p27_last_merge_src_      = -1;
    int    p27_last_merge_moved_    = 0;
    double p27_confidence_          = 0.0;
    std::string p27_controller_action_; // "split" | "merge" | "hold"
    // Rollback info
    bool   p27_last_rollback_       = false;
    std::string p27_rollback_reason_;
    // Particle count integrity
    int    p27_particles_before_    = 0;
    int    p27_particles_after_     = 0;
    bool   p27_ownership_valid_     = true;
    bool   p27_neighbor_valid_      = true;
    bool   p27_ghost_valid_         = true;

    // ---- Phase 27B: Communication-Efficient Transfer ----
    double p27b_candidate_score_  = 0.0;   // winning score in PU planner
    int    p27b_selected_pu_      = -1;    // selected destination rank
    bool   p27b_prediction_valid_ = false; // true after 2+ eval windows
    double p27b_est_comm_s_       = 0.0;   // estimated ghost overhead (budget check)
    double p27b_est_benefit_s_    = 0.0;   // estimated benefit (budget check)
    bool   p27b_budget_exceeded_  = false; // true if budget check suppressed change
    std::string p27b_decision_;            // "proceed" | "hold"
    int    p27b_local_moves_      = 0;     // in-memory particle reassignments
    int    p27b_mpi_particles_    = 0;     // cross-rank particles (always 0 for local)
    long long p27b_bytes_sent_    = 0LL;   // total bytes moved (in-memory)
    int    p27b_hops_avoided_     = 0;     // intermediate hops avoided (always 0)
    int    p27b_batched_messages_ = 0;     // distinct destination ranks
    double p27b_comm_raw_s_       = 0.0;   // chrono time of topology op
    double p27b_hidden_s_         = 0.0;   // theoretically hidden by interior compute
    double p27b_visible_s_        = 0.0;   // visible comm time after overlap
    double p27b_overlap_pct_      = 0.0;   // overlap efficiency %
    double p27b_metadata_bytes_   = 0.0;   // delta metadata size (bytes)
    int    p27b_metadata_domains_ = 0;     // domains with updated metadata
    bool   p27b_comm_safe_        = true;
    double p27b_recent_transfer_  = 0.0;   // running avg transfer time (history)

    // ---- Phase 29: Adaptive Ghost Communication Scheduling ----
    // Per-domain accumulated displacement since last ghost exchange (conservative upper bound).
    // step_max[di] is added each step; reset to 0 after each actual exchange.
    std::vector<double> p29_domain_disp_accum_;   // accumulated displacement per domain (s.u.)
    std::vector<int>    p29_domain_interval_;      // current scheduled interval per domain (steps)
    std::vector<int>    p29_domain_steps_since_;   // steps since last exchange per domain
    std::vector<int>    p29_domain_stable_count_;  // consecutive stable exchange windows per domain
    // Global counters
    bool   p29_skip_this_step_   = false; // scheduling decision for current step
    int    p29_total_saved_      = 0;     // ghost exchanges skipped
    int    p29_emergency_syncs_  = 0;     // forced exchanges when safety threshold exceeded
    int    p29_exchange_count_   = 0;     // actual exchanges performed
    int    p29_max_interval_seen_= 1;     // max interval ever achieved this run
    int    p29_min_interval_seen_= 1;     // min interval (initialized on first exchange)
    double p29_sum_intervals_    = 0.0;   // cumulative interval values (for avg)
    int    p29_interval_count_   = 0;     // number of interval samples
    double p29_avg_ghost_time_   = 0.0;   // rolling average single-exchange time (s)
    int    p29_avg_ghost_count_  = 0;     // samples in rolling average
    double p29_ghost_time_saved_ = 0.0;   // estimated total ghost time saved (s)
    double p29_safety_threshold_ = 0.0;   // rc * phase29_safety_fraction (computed at init)

    // ---- Phase 30: Adaptive Ghost Region Size ----
    // Per-domain tracking for velocity-based ghost zone sizing.
    std::vector<double> p30_domain_max_vel_;        // max boundary velocity seen this eval window
    std::vector<int>    p30_domain_stable_windows_; // consecutive stable eval windows per domain
    std::vector<int>    p30_domain_active_windows_; // consecutive active eval windows per domain
    int    p30_last_eval_step_    = -1;
    int    p30_regions_expanded_  = 0;
    int    p30_regions_shrunk_    = 0;
    double p30_sum_fractions_     = 0.0;  // sum of ghost fractions tracked (for avg)
    int    p30_fraction_count_    = 0;    // number of fraction samples
    double p30_min_frac_seen_     = 1e9;  // minimum fraction ever set
    double p30_max_frac_seen_     = 0.0;  // maximum fraction ever set
    double p30_max_risk_seen_     = 0.0;  // max velocity-risk ratio over the run
    long long p30_ghost_initial_  = -1;   // cumulative ghost count at first Phase 30 eval
    long long p30_ghost_final_    = 0;    // cumulative ghost count at last Phase 30 eval
    int    p30_initial_step_      = -1;   // step of first Phase 30 eval
    long long p30_false_negatives_ = 0;  // accumulated false-negative neighbor misses
    long long p30_ownership_errors_= 0;  // accumulated ownership errors
    bool   p30_initialized_       = false;

    // ---- Phase 31: Receiver-Side Predictive Migration ----
    // Predicts which local boundary particles will cross into neighboring domains soon,
    // shares those predictions with receiving ranks, and tracks hit/miss rates.
    struct P31PredEntry {
        int original_id;    // uniquely identifies the particle
        int to_domain_id;   // predicted target domain
        int from_rank;      // rank that made the prediction
        int made_at_step;   // step number when prediction was made
    };
    std::vector<P31PredEntry> p31_outgoing_;    // predictions made by this rank
    std::vector<P31PredEntry> p31_incoming_;    // predictions received from other ranks
    int    p31_predicted_total_   = 0;   // total outgoing predictions made
    int    p31_confirmed_total_   = 0;   // outgoing predictions that materialized
    int    p31_false_total_       = 0;   // outgoing predictions that expired without migration
    int    p31_recv_hits_         = 0;   // incoming predictions confirmed (particle arrived)
    int    p31_recv_misses_       = 0;   // incoming predictions that expired without arrival
    double p31_latency_saved_     = 0.0; // estimated migration latency saved (s)
    double p31_mig_time_snapshot_ = 0.0; // timing_migration_exchange_s at Phase 31 first activation
    int    p31_last_eval_step_    = -1;  // step of last prediction scan
    bool   p31_mig_snapshot_done_ = false;

    // ---- Phase 31B: Adaptive Gaussian Receiver-Side Predictive Migration ----
    // Extends Phase 31 with XY-only Welford Gaussian history per particle and
    // an O(1) receiver-side hash map keyed by original_id.
    struct P31BHistory {
        double mean_dx = 0.0;   // rolling mean of vel.x*dt
        double mean_dy = 0.0;   // rolling mean of vel.y*dt
        double m2_dx   = 0.0;   // Welford M2 for variance in X
        double m2_dy   = 0.0;   // Welford M2 for variance in Y
        int    count   = 0;     // number of updates
    };
    struct P31BCacheEntry {
        int from_rank    = -1;
        int to_domain_id = -1;
        int made_at_step = -1;
    };
    std::unordered_map<int, P31BHistory>    p31b_hist_;        // per-particle XY history (orig_id key)
    std::unordered_map<int, P31BCacheEntry> p31b_recv_cache_;  // receiver prediction cache (orig_id key)
    std::vector<int>  p31b_rank_horizon_;   // adaptive horizon per target rank
    std::vector<int>  p31b_recv_total_;     // total predictions received from each source rank
    std::vector<int>  p31b_recv_used_;      // used predictions from each source rank
    int    p31b_predictions_sent_   = 0;
    int    p31b_predictions_used_   = 0;
    int    p31b_predictions_expired_= 0;
    int    p31b_horizon_increases_  = 0;
    int    p31b_horizon_decreases_  = 0;
    int    p31b_hashmap_hits_       = 0;
    int    p31b_hashmap_misses_     = 0;
    int    p31b_last_eval_step_     = -1;
    int    p31b_last_feedback_step_ = -1;
    double p31b_sum_horizons_       = 0.0;
    int    p31b_horizon_count_      = 0;
    bool   p31b_initialized_        = false;

    // Phase 33: AI Optimization Manager (Q-learning)
    // State space: 5 metrics × 3 bins = 3^5 = 243 states.
    // Action space: 12 actions (see P33_ACTION_* constants in simulation.cpp).
    // Q-table is per-rank but uses globally consistent (allreduced) inputs so all
    // ranks compute the same state and select the same action independently.
    static constexpr int P33_NUM_STATES  = 243;
    static constexpr int P33_NUM_ACTIONS = 12;
    std::vector<std::array<double, P33_NUM_ACTIONS>> p33_q_table_;
    bool     p33_initialized_        = false;
    int      p33_prev_state_         = -1;   // state index at previous eval
    int      p33_prev_action_        = -1;   // action at previous eval
    double   p33_prev_ghost_s_       = 0.0;  // timing snapshot at eval start
    double   p33_prev_mig_s_         = 0.0;
    double   p33_prev_force_s_       = 0.0;
    double   p33_prev_sync_s_        = 0.0;
    double   p33_prev_load_cv_       = 1.0;
    double   p33_prev_wtime_         = 0.0;  // wall clock at eval start
    int      p33_last_eval_step_     = -1;
    int      p33_windows_evaluated_  = 0;
    int      p33_learning_iter_      = 0;
    double   p33_epsilon_            = 0.40; // current exploration rate
    double   p33_last_reward_        = 0.0;
    double   p33_last_q_before_      = 0.0;
    double   p33_last_q_after_       = 0.0;
    double   p33_last_confidence_    = 0.0;
    int      p33_last_state_out_     = 0;
    int      p33_last_action_out_    = 0;
    std::string p33_last_action_name_;
    std::string p33_reasoning_;
    uint64_t p33_rng_state_          = 0xDEADBEEFCAFE1337ULL; // seeded LCG
    bool     p33_safe_               = true;
    bool     p33_mpi_safe_           = true;  // all-rank flag consistency check
    int      p33_global_decisions_   = 0;     // windows where global state was applied

    // End-to-end timing (Section 12): wall-clock time spent inside AI memory
    // CSV load/save calls (Phase 33B/34's ai_qtable.csv/ai_param_table.csv,
    // Phase 37's read of ai_combo_table.csv), accumulated across every call
    // site so main()'s [END_TO_END_TIMING] block can report ai_memory_load_s/
    // ai_memory_save_s as their own bucket instead of lumping them into
    // simulation_s. Phase 36's ai_combo_table.csv SAVE lives in
    // ConsoleApplication1.cpp (after run() returns), timed separately there
    // and added to the same total by main().
    double   ai_memory_load_s_       = 0.0;
    double   ai_memory_save_s_       = 0.0;

    // Phase 33B: Persistent AI Learning Memory
    bool     p33b_initialized_       = false;
    std::string p33b_context_key_;
    std::vector<P33BWindowRecord> p33b_window_history_;
    int      p33b_entries_loaded_    = 0;
    int      p33b_entries_saved_     = 0;
    bool     p33b_loaded_existing_   = false;
    bool     p33b_save_success_      = false;
    bool     p33b_history_success_   = false;
    bool     p33b_load_success_      = true;

    // Phase 34: AI Parameter Tuning Manager
    bool                  p34_initialized_    = false;
    std::vector<P34Param> p34_params_;
    uint64_t              p34_rng_state_      = 0xCAFEBABEDEAD4321ULL;
    bool                  p34_mem_loaded_     = false;
    int                   p34_params_changed_ = 0;
    bool                  p34_reverted_       = false;
    bool                  p34_safe_           = true;
    double                p34_reward_         = 0.0;
    int                   p34_unsafe_reverts_ = 0;
    int                   p34_np_bucket_      = 0;
    bool                  p34_save_success_   = false;
    std::string           p34_context_key_;

    // Task 10: performance no-regression guarantee state.
    // best_known_configuration_: the validated manual/default value of each
    // Phase 34 parameter, captured BEFORE Phase 34 changes anything this
    // run (Part 3's "performance floor"). Restoring to these values is what
    // the extended Phase 37 rollback (Part 5) does when a Phase-34-driven
    // change is later measured to regress.
    bool                  performance_baseline_initialized_ = false;
    bool                  best_known_configuration_valid_   = false;
    bool                  performance_candidate_evaluated_  = false;
    std::string           candidate_outcome_ = "noop";  // accepted|rejected|rollback|noop
    bool                  performance_regression_detected_  = false;
    bool                  performance_rollback_applied_     = false;
    bool                  harmful_configuration_quarantined_ = false;
    int                   p34_rollbacks_created_ = 0;
    int                   p34_noop_count_        = 0;
    std::vector<PerformanceBlacklistEntry> p34_blacklist_;
    std::string           p34_run_id_;

    // Phase 35: Non-Blocking Ghost Communication Overlap
    std::vector<int>  p35_interior_indices_;   // particles not on any boundary
    std::vector<int>  p35_boundary_indices_;   // particles on at least one boundary
    int               p35_interior_count_      = 0;
    int               p35_boundary_count_      = 0;
    double            p35_overlap_time_s_      = 0.0;  // accumulated time doing work during MPI flight
    double            p35_mpi_wait_time_s_     = 0.0;  // accumulated MPI_Waitall time
    double            p35_ghost_total_s_       = 0.0;  // total ghost exchange time (for denominator)
    long long         p35_steps_overlapped_    = 0;    // steps where non-blocking was used
    bool              p35_fallback_used_       = false; // true when single-process (no MPI to overlap)

    // Phase 37: Autonomous AI Runtime Controller
    bool     p37_initialized_          = false;
    bool     p37_mem_loaded_           = false;
    std::vector<std::pair<uint32_t, P37ComboRec>> p37_combo_entries_;
    std::vector<P37Decision> p37_decisions_;
    int      p37_last_eval_step_       = -1;
    int      p37_window_count_         = 0;
    uint32_t p37_current_combo_        = 0;
    uint32_t p37_last_good_combo_      = 0;
    double   p37_last_good_reward_     = -1.0e30;
    int      p37_consecutive_worse_    = 0;
    double   p37_prev_window_reward_   = -1.0e30;
    int      p37_phase_changes_        = 0;
    int      p37_param_changes_        = 0;
    int      p37_rollbacks_            = 0;
    double   p37_confidence_           = 0.0;
    bool     p37_safe_                 = true;
    std::string p37_context_key_;
    double   p37_snap_ghost_s_         = 0.0;
    double   p37_snap_mig_s_           = 0.0;
    double   p37_snap_force_s_         = 0.0;
    double   p37_snap_sync_s_          = 0.0;
    double   p37_snap_total_s_         = 0.0;

    // Task 8, Part 7: measured-noise-aware no-regression safeguard.
    // p37_last_good_window_time_s_ tracks the per-window WALL-CLOCK duration
    // (timing_total_step_s delta) of the last combo state that produced a
    // new-best reward -- i.e. the "currently best validated configuration"'s
    // measured, directly-observed cost, independent of the synthetic reward
    // score. p37_noise_threshold_fraction_ is NOT an invented constant: it is
    // set from Task 8's own repeated-control-run measurements (Mode A
    // "everything off" and Mode B "manual solutions, no AI", each run 3x
    // under identical seed/config/hardware -- see demo/heavy_3mode_diagnosis
    // and the Task 8 final report, Section 4/12) which showed coefficient of
    // variation (stddev/mean) of ~1.00% (Mode A) and ~0.72% (Mode B) in
    // simulation_s across repeats. A 3x-CV margin (~3%) is used as a
    // conventional, documented "well above the measured noise floor" safety
    // multiplier (analogous to a 3-sigma rule) so the safeguard does not
    // false-positive on ordinary OS/MPI scheduling jitter, while still being
    // far more sensitive than the pre-existing 10% reward-decline threshold
    // (see p37_consecutive_worse_ below) alone would allow.
    double   p37_last_good_window_time_s_ = -1.0;
    double   p37_noise_threshold_fraction_ = 0.03;
    // Prevents oscillation (Part 7: "prevent repeated switching between two
    // configurations"): once a wall-clock-triggered rollback has fired for a
    // given combo mask, that mask is not eligible to trigger another
    // wall-clock rollback again until a new distinct combo has been tried
    // (tracked by remembering which mask the last such rollback moved away
    // from).
    uint32_t p37_last_wallclock_rollback_from_ = 0xFFFFFFFFu;

    // Shared AI decision gate (see ai_decision_gate.h). One instance shared by
    // both Phase 33 and Phase 37 -- see AIDecisionGateState's own comment for
    // why it must not be duplicated per source phase.
    AIDecisionGateState            ai_gate_state_;
    std::vector<AIGateDecisionLog> ai_gate_decisions_;
    // Cached latest RUNTIME_BOTTLENECK_CLASSIFIER result (computed inside the
    // Phase 37 block, where the classifier lives) so Phase 33 -- which runs
    // earlier in integrate_step() and on its own eval-window cadence -- can
    // read the most recently known classification without recomputing it.
    AIBottleneckCategory ai_gate_cached_bottleneck_            = AIBottleneckCategory::Unknown;
    double               ai_gate_cached_classifier_confidence_ = 0.0;
    bool                 ai_gate_cached_classifier_validation_ = true;
    // MPI-synchronizes a locally-computed gate output: rank 0 broadcasts its
    // enum/int/double fields, every rank compares against its own local
    // result, and ai_gate_state_.rank_consistency_failures is incremented
    // (via a global MPI_Allreduce MIN across ranks) if any rank disagreed.
    // Returns the rank-0-authoritative output (identical on every rank).
    AIDecisionGateOutput sync_ai_decision_gate_output(const AIDecisionGateOutput& local_out);

    // ==================== RuntimeAIManager (see runtime_ai_manager.h) ====================
    // The single authoritative applier of runtime-controlled phase flags and
    // tunable parameters. Phase 33, Phase 34 (at init), Phase 37, and the
    // legacy Phase 10 automation submit Recommendation objects here instead of
    // writing params.enable_phaseNN / the controlled parameters / the combo
    // mask directly -- see each phase's block in simulation.cpp for its
    // "submit, don't write" conversion.
    RuntimeAIManager runtime_ai_manager_;
    long long        rai_plan_sequence_ = 0;
    std::vector<RAIManagerWindowLog> rai_window_logs_;
    void runtime_ai_manager_bind();  // one-time: bind phase-flag/param/combo pointers (constructor)
    // Builds the plan from whatever is pending, MPI_Bcasts it from rank 0,
    // MPI_Allreduce-validates every rank received/will-apply the identical
    // plan, applies it exactly once via runtime_ai_manager_.apply_decision_plan,
    // logs a RAIManagerWindowLog entry (rank 0 only), and clears the pending
    // queue. No-op (returns false) if nothing was pending.
    bool process_and_apply_recommendations(int window);

    // Task 7 forensic audit: captures intermediate hashes/state at every stage
    // of the decision-plan pipeline, per rank, for [RUNTIME_AI_CONSISTENCY_TRACE].
    // Purely additive -- populated from values sync_decision_plan() already
    // computes; does not change what is broadcast, applied, or decided.
    struct RaiConsistencyTrace {
        uint64_t local_recommendation_hash    = 0; // hash of this rank's pending Recommendations (pre-build_plan)
        uint64_t received_plan_hash           = 0; // hash value TRANSPORTED in the Bcast payload (rank 0's local_plan.decision_hash, byte-for-byte)
        uint64_t recomputed_received_hash     = 0; // hash INDEPENDENTLY recomputed from the deserialized fields on this rank
        bool     local_matches_rank0_before_broadcast = true; // this rank's OWN local_plan.decision_hash == received_plan_hash
        bool     received_matches_recomputed  = true;         // received_plan_hash == recomputed_received_hash (serialization/Bcast integrity)
    };
    DecisionPlan sync_decision_plan(const DecisionPlan& local_plan, bool& rank_consistency_out,
                                     RaiConsistencyTrace* trace_out = nullptr);

    // Phase 32: Adaptive Hexagonal Refinement and Coarsening
    int    p32_splits_              = 0;
    int    p32_merges_              = 0;
    int    p32_domains_before_      = 0;
    int    p32_domains_after_       = 0;
    int    p32_ghost_edges_before_  = 0;
    int    p32_ghost_edges_after_   = 0;
    double p32_avg_np_before_       = 0.0;
    double p32_avg_np_after_        = 0.0;
    double p32_load_cv_before_      = 0.0;
    double p32_load_cv_after_       = 0.0;
    bool   p32_safe_                = true;
    int    p32_rollback_count_      = 0;
    int    p32_cooldown_            = 0;
    int    p32_total_adapt_         = 0;
    int    p32_last_eval_step_      = -1;
    std::vector<int>    p32_overloaded_windows_;
    std::vector<int>    p32_underloaded_windows_;
    std::vector<double> p32_domain_load_;

    // Phase 9: real-time optimization strategy controller (instrumentation + decision reporting)
    bool      p9_validation_ok_     = true;
    bool      p9_ghost_bottleneck_  = false;
    bool      p9_sync_bottleneck_   = false;
    bool      p9_mig_bottleneck_    = false;
    bool      p9_force_bottleneck_  = false;
    // 0=none 1=phase8_ghost 2=phase6b_sync 3=phase7_mig 4=force_dominant 5=balanced 6=phase11_hex 7=phase12_redist
    int       p9_selected_strategy_ = 0;
    // 0=not_eval 1=maintain 2=increase_aggressiveness 3=not_priority
    int       p9_phase6b_decision_  = 0;
    // 0=not_eval 1=beneficial_maintain 2=overhead_concern 3=not_bottleneck 4=not_reducing 5=consider_enabling
    int       p9_phase8_decision_   = 0;
    // 0=not_eval 1=recommend_enabling 2=low_priority 3=already_enabled
    int       p9_phase7_decision_   = 0;
    // 0=not_eval 1=refine_active 2=coarsen_active 3=hold_stable 4=refine_recommended
    int       p9_phase11_decision_  = 0;
    // 0=n_a 1=low 2=medium 3=high
    int       p9_phase11_priority_  = 0;
    // 0=not_eval 1=redistributing 2=cooldown 3=stable 4=triggered
    int       p9_phase12_decision_  = 0;
    // 0=n_a 1=low 2=medium 3=high
    int       p9_phase12_priority_  = 0;
    long long p9_eval_windows_      = 0;
    long long p9_strategy_changes_  = 0;
    int       p9_last_eval_step_    = -1;
    // Timing snapshots at last evaluation window — used to compute per-window deltas.
    double    p9_snap_ghost_s_         = 0.0;
    double    p9_snap_mig_s_           = 0.0;
    double    p9_snap_sync_s_          = 0.0;
    double    p9_snap_force_s_         = 0.0;
    double    p9_snap_total_s_         = 0.0;
    long long p9_snap_ghost_sent_      = 0;
    long long p9_snap_mig_sent_        = 0;
    long long p9_snap_ghost_skipped_   = 0;
    long long p9_snap_syncs_skipped_   = 0;
    long long p9_snap_syncs_performed_ = 0;

    // Phase 10: automatic strategy execution
    bool      p10_validation_ok_         = true;
    // 0=n_a(phase7 already on) 1=low 2=medium 3=high
    int       p10_phase7_priority_       = 0;
    long long p10_automatic_adjustments_ = 0;
    long long p10_p6b_adjustments_       = 0;
    long long p10_p8_adjustments_        = 0;
    long long p10_restorations_          = 0;
    int       p10_p6b_persist_windows_   = 0;  // consecutive sync-bottleneck eval windows
    int       p10_p8_persist_windows_    = 0;  // consecutive ghost-bottleneck eval windows
    int       p10_p6b_cool_windows_      = 0;  // consecutive non-bottleneck windows (for decrease)
    int       p10_p8_cool_windows_       = 0;  // consecutive non-bottleneck windows (for rollback)
    double    p10_current_p8_min_        = -1.0; // active ghost_region_min (< 0 = unset)
    int       p10_p6b_default_max_       = -1;   // original phase6b_max_interval at run start

    // Phase 11: adaptive hex refinement/coarsening (virtual refinement layer)
    struct P11DomainState {
        int  refinement_level   = 0;    // 0=base, >0=refined, <0=coarsened
        int  overload_windows   = 0;    // consecutive eval windows above overload threshold
        int  underload_windows  = 0;    // consecutive eval windows below underload threshold
        bool is_refine_candidate  = false;
        bool is_coarsen_candidate = false;
    };
    std::vector<P11DomainState> p11_domain_states_;
    bool      p11_validation_ok_     = true;
    bool      p11_hex_bottleneck_    = false;  // significant load imbalance detected
    int       p11_phase11_decision_  = 0;      // 0=not_eval 1=refine_active 2=coarsen_active 3=hold 4=refine_rec
    long long p11_eval_windows_      = 0;
    long long p11_refine_events_     = 0;      // total virtual refinement events applied
    long long p11_coarsen_events_    = 0;      // total virtual coarsening events applied
    long long p11_refine_candidates_ = 0;      // cumulative overloaded-domain detections
    long long p11_coarsen_candidates_= 0;      // cumulative underloaded-domain detections
    int       p11_active_refined_    = 0;      // currently virtually refined domains
    int       p11_active_coarsened_  = 0;      // currently virtually coarsened domains
    long long p11_p10_adjustments_   = 0;      // Phase 10 auto-triggers of Phase 11 actions
    double    p11_initial_cv_        = -1.0;   // coefficient of variation at first eval window
    double    p11_current_cv_        = 0.0;    // coefficient of variation at last eval window

    // Phase 12: real adaptive hex redistribution via domain ownership rebalancing
    bool      p12_validation_ok_          = true;
    bool      p12_redistribution_bottleneck_ = false;
    long long p12_redistribution_events_  = 0;     // total rebalance calls triggered
    long long p12_domains_moved_          = 0;     // cumulative domains that changed rank
    long long p12_particles_remapped_     = 0;     // cumulative particles queued for migration
    double    p12_cv_before_              = -1.0;  // per-rank CV just before first redistribution
    double    p12_cv_after_              = 0.0;    // per-rank CV at most recent eval window
    double    p12_initial_rank_cv_        = -1.0;  // per-rank CV at first eval window (pre-any-redist)
    double    p12_redistribution_time_s_  = 0.0;   // cumulative wall time in rebalance calls
    int       p12_cooldown_remaining_     = 0;     // eval windows until next redistribution allowed
    long long p12_p10_adjustments_        = 0;     // Phase 10 cooldown-shortening events
    long long p12_rebalance_migrated_     = 0;     // particles moved by immediate post-rebalance migration
    // Effectiveness tracking: compares avg step time before vs after redistribution.
    double    p12_avg_step_time_pre_      = 0.0;  // avg step time in window that triggered redistribution
    int       p12_post_redist_windows_    = 0;    // eval windows elapsed since last redistribution
    double    p12_benefit_s_              = 0.0;  // cumulative time saved across post-redistribution windows
    bool      p12_recommend_disable_      = false; // true when net_benefit_s < 0

    // ====== Phase 13: event-based global synchronization ======
    bool      p13_force_sync_now_         = false; // set by event detector; cleared after sync fires
    int       p13_last_sync_step_         = -1;    // step of most recent Phase 13 sync
    long long p13_syncs_requested_        = 0;     // total steps evaluated (one per step when enabled)
    long long p13_syncs_performed_        = 0;     // full syncs that actually fired
    long long p13_syncs_skipped_          = 0;     // steps where sync was deferred
    long long p13_event_triggers_         = 0;     // eval windows that raised at least one event
    long long p13_temp_events_            = 0;
    long long p13_vel_events_             = 0;
    long long p13_migration_events_       = 0;
    long long p13_ghost_events_           = 0;
    long long p13_imbalance_events_       = 0;
    long long p13_redist_sync_events_     = 0;     // redistribution events that triggered sync
    long long p13_controller_events_      = 0;
    long long p13_safety_timeout_events_  = 0;
    // Rolling references for event detection (updated after each sync)
    double    p13_ref_cv_                 = -1.0;
    long long p13_ref_redistrib_events_   = 0;
    double    p13_ref_mig_per_step_       = -1.0;  // -1 = not yet initialized
    double    p13_ref_ghost_per_step_     = -1.0;
    // Effectiveness tracking
    double    p13_overhead_s_             = 0.0;   // cumulative wall time in Phase 13 event-check MPI calls
    double    p13_sync_cost_total_s_      = 0.0;   // cumulative wall time in Phase 13 full syncs
    // Phase 9 controller integration
    int       p9_phase13_decision_        = 0;     // 0=not_eval 1=event_triggered 2=stable_deferred
    int       p9_phase13_priority_        = 0;     // 0=n_a 1=low 2=medium 3=high
    bool      p13_event_sync_bottleneck_  = false; // true when migration/ghost triggered this window
    bool      p13_recommend_disable_      = false;
    long long p13_p10_adjustments_        = 0;

    // ====== Phase 14: dynamic helper processing units ======
    bool      p14_validation_ok_          = true;   // aggregate validation flag
    bool      p14_helper_bottleneck_      = false;  // true when load imbalance exceeds threshold
    long long p14_helper_requests_        = 0;      // eval windows where helper was needed
    long long p14_helper_assignments_     = 0;      // new helper pairs established
    long long p14_helper_releases_        = 0;      // helper pairs released (balance restored)
    int       p14_overloaded_rank_        = -1;     // current primary (most loaded) rank
    int       p14_helper_rank_            = -1;     // current helper (least loaded) rank
    bool      p14_currently_active_       = false;  // helper relationship active this window
    int       p14_active_windows_         = 0;      // consecutive windows with active helper
    int       p14_escalate_count_         = 0;      // times Phase 12 escalation was triggered
    double    p14_overhead_s_             = 0.0;    // MPI_Allgather + handshake overhead
    double    p14_primary_time_before_    = -1.0;   // primary avg step time when helper assigned
    double    p14_benefit_s_              = 0.0;    // cumulative step time improvement × steps
    double    p14_work_shared_            = 0.0;    // handshake completions (helper protocol)
    double    p14_load_ratio_last_        = 1.0;    // load ratio at last eval window
    // Theoretical analysis fields (computed from MPI_Allgather data)
    double    p14_imbalance_component_pct_ = 0.0;  // (max-avg)/max × 100 = barrier wait %
    double    p14_max_theoretical_speedup_ = 1.0;  // Amdahl: 1/(1-f)
    double    p14_expected_realistic_speedup_ = 1.0; // 35% of max
    // Phase 10 automation
    bool      p14_recommend_disable_      = false;
    long long p14_p10_adjustments_        = 0;
    // Whether/how RuntimeAIManager resolved Phase 14's own
    // phase14_load_ratio_threshold legacy recommendation this run (see the
    // shared processing point in integrate_step() and the accepted/rejected
    // output added to Phase 10's output block).
    bool      p14_p10_threshold_rec_seen_     = false;
    bool      p14_p10_threshold_rec_accepted_ = false;
    // Phase 9 controller integration
    int       p9_phase14_decision_        = 0;     // 0=not_eval 1=helper_active 2=balanced
    int       p9_phase14_priority_        = 0;     // 0=n_a 1=low 2=medium 3=high

    // ====== Phase 15: hotspot / storm workload tracking ======
    double p15_initial_load_cv_      = 0.0;
    double p15_final_load_cv_        = 0.0;
    double p15_hotspot_domain_pct_   = 0.0;
    Vec3   p15_storm_center_         = {1.0, 0.0, 0.0};
    bool   p15_hotspot_validation_   = true;

    // ====== Phase 19A: Stable Benchmark Infrastructure ======
    double p19a_total_runtime_s_ = 0.0;   // wall-clock seconds for this run (set at end of run())

    // ====== Phase 19B: Knowledge Base RunSummary ======
    RunSummary run_summary_;              // filled at end of run() after MPI_Allreduce for timing

public:
    double get_total_runtime_s()    const { return p19a_total_runtime_s_; }
    RunSummary get_run_summary()    const { return run_summary_; }
    // Real, post-construction domain count (Controlled Benchmarking, Section 2/4):
    // lets the caller verify the actual built decomposition matches a
    // --fixed-domains request exactly, rather than trusting the pre-construction
    // resolver's prediction alone.
    int get_num_domains() const { return domain_decomposition ? domain_decomposition->get_num_domains() : 0; }
private:

    // ====== Phase 18: Ghost Communication Reduction Package ======
    // S1: Predictive Ghost Prefetch
    long long  p18_predicted_ghosts_           = 0;   // cumulative predictive ghost candidates sent
    long long  p18_confirmed_ghosts_           = 0;   // predictive ghosts actually delivered
    long long  p18_false_prefetches_           = 0;   // sent but duplicate/unnecessary
    long long  p18_prefetch_bytes_             = 0;
    long long  p18_useful_prefetch_bytes_      = 0;
    long long  p18_wasted_prefetch_bytes_      = 0;
    double     p18_prefetch_overhead_s_        = 0.0;
    long long  p18_prefetch_steps_skipped_     = 0;   // steps where predictive send was gated off
    // S2: Ghost Send Budget
    long long  p18_budget_hits_                = 0;   // steps where budget was the binding constraint
    long long  p18_bytes_saved_budget_         = 0;   // optional bytes not sent due to budget
    long long  p18_safety_forced_sends_        = 0;   // steps where even required exceeded budget
    long long  p18_total_required_bytes_       = 0;
    long long  p18_total_optional_bytes_       = 0;
    long long  p18_last_required_bytes_        = 0;
    long long  p18_last_optional_bytes_        = 0;
    // S3: Ghost Compact Packing (measurement only)
    long long  p18_compact_baseline_bytes_     = 0;
    long long  p18_compact_compact_bytes_      = 0;
    // S4: Ghost Reuse Cache (measurement only)
    long long  p18_cache_hits_                 = 0;
    long long  p18_cache_misses_               = 0;
    long long  p18_cache_invalidations_        = 0;
    long long  p18_bytes_reused_               = 0;
    long long  p18_bytes_resent_               = 0;
    std::unordered_map<int, Vec3> p18_ghost_cache_;   // original_id → last ghost position
    // S5: Ghost Aggressiveness Controller
    double     p18_current_aggressiveness_     = 0.0;
    double     p18_previous_aggressiveness_    = 0.0;
    long long  p18_aggr_adjustments_           = 0;
    int        p18_aggr_reason_                = 0;   // 0=none 1=safety_fn 2=no_adjustment
    long long  p18_false_negative_neighbors_   = 0;   // from Phase 4 diagnostics
    long long  p18_fn_snap_                    = 0;   // snapshot for delta detection
    // S6: Ghost Decision Gate
    int        p18_gate_selected_mode_         = 0;   // 0=full 1=directional 2=adaptive 3=prefetch
    double     p18_gate_benefit_est_           = 0.0;
    double     p18_gate_overhead_est_          = 0.0;
    double     p18_gate_net_est_               = 0.0;
    double     p18_gate_confidence_            = 0.0;
    // Shared / overall Phase 18 tracking
    double     p18_total_overhead_s_           = 0.0;
    double     p18_net_benefit_s_              = 0.0;
    bool       p18_recommend_disable_          = false;
    bool       p18_validation_ok_              = true;
    long long  p18_p10_adjustments_            = 0;
    // DomainDiagnostics snapshots for delta tracking
    long long  p18_diag_pred_ghost_snap_       = 0;
    long long  p18_diag_conf_ghost_snap_       = 0;
    long long  p18_force_mismatch_count_       = 0;   // always 0 (no physics change)
    long long  p18_missing_ghost_count_        = 0;   // always 0 (required ghosts always sent)
    long long  p18_ownership_errors_           = 0;   // always 0

    // ====== Phase 17: Predictive Migration tracking ======
    long long  p17_scan_count_             = 0;
    long long  p17_predicted_migrations_   = 0;
    long long  p17_confirmed_migrations_   = 0;
    long long  p17_false_predictions_      = 0;
    double     p17_accuracy_percent_       = 0.0;
    long long  p17_prepare_count_          = 0;
    long long  p17_bytes_prepared_         = 0;
    long long  p17_bytes_saved_            = 0;
    double     p17_overhead_s_             = 0.0;
    double     p17_latency_before_s_       = 0.0;  // avg migration-loop time on non-predict steps
    double     p17_latency_after_s_        = 0.0;  // avg migration-loop time on predict steps
    long long  p17_latency_before_count_   = 0;
    long long  p17_latency_after_count_    = 0;
    double     p17_net_benefit_s_          = 0.0;
    bool       p17_recommend_disable_      = false;
    bool       p17_validation_ok_          = true;
    long long  p17_p10_adjustments_        = 0;
    int        p17_diag_pred_snap_         = 0;   // DomainDiagnostics snapshot for delta
    int        p17_diag_conf_snap_         = 0;
    int        p17_diag_disc_snap_         = 0;
    bool       p17_current_step_is_pred_   = false;

    // ====== Phase 16: Multi-Strategy Decision Engine ======
    int        p16_eval_count_             = 0;
    double     p16_p8_net_s_               = 0.0;
    double     p16_p12_net_s_              = 0.0;
    double     p16_p13_net_s_              = 0.0;
    double     p16_p14_net_s_              = 0.0;
    int        p16_p8_pos_evals_           = 0;
    int        p16_p12_pos_evals_          = 0;
    int        p16_p13_pos_evals_          = 0;
    int        p16_p14_pos_evals_          = 0;
    int        p16_p8_last_rec_            = -1;  // 0=disable 1=continue -1=no_data
    int        p16_p12_last_rec_           = -1;
    int        p16_p13_last_rec_           = -1;
    int        p16_p14_last_rec_           = -1;
    int        p16_p8_flips_               = 0;
    int        p16_p12_flips_              = 0;
    int        p16_p13_flips_              = 0;
    int        p16_p14_flips_              = 0;
    double     p16_prev_ghost_s_           = 0.0;  // ghost timing snapshot for delta
    int        p16_selected_count_         = 0;
    uint32_t   p16_selected_mask_          = 0;    // bit0=p8 bit1=p12 bit2=p13 bit3=p14
    double     p16_total_benefit_est_      = 0.0;
    double     p16_total_overhead_est_     = 0.0;
    double     p16_net_benefit_est_        = 0.0;
    double     p16_decision_confidence_    = 0.0;
    long long  p16_conflicts_detected_     = 0;
    long long  p16_conflicts_resolved_     = 0;
    int        p16_last_conflict_pair_     = 0;    // 0=none 1214=p12vp14 812=p8vp12
    int        p16_conflict_winner_        = 0;    // 0=none 8/12/13/14
    bool       p16_validation_ok_          = true;
    long long  p16_p10_adjustments_        = 0;
    // Whether/how RuntimeAIManager resolved Phase 16's P12-vs-P14
    // conflict-driven phase14_load_ratio_threshold legacy recommendation this
    // run (see the shared processing point in integrate_step()).
    bool       p16_p14_threshold_rec_seen_     = false;
    bool       p16_p14_threshold_rec_accepted_ = false;
    int        p16_decision_code_          = 0;    // 0=not_eval 1=strategies_selected 2=no_viable

    bool temp_iteration_initialized = false;
    double cached_T_avg = 1.0;
    bool hierarchical_aggregation_enabled = true;
    int global_sync_interval = 10;
    int last_global_sync_step = -1;
    int full_global_sync_count = 0;
    std::vector<DomainAggregate> cached_domain_aggregates;
    std::vector<RegionalAggregate> cached_regional_aggregates;
    GlobalAggregate cached_global_aggregate;
    bool cached_global_aggregate_valid = false;

    void update_hierarchical_sync_cache();
    void compute_hierarchical_aggregates();

    void update_particle_migration_predictions();
    int update_particle_migration();
    void rebuild_domain_ownership();
    void retain_only_local_particles();
    void do_rebalance_migration();
    bool is_local_particle_domain(int domain_id) const;
    void log_domain_diagnostics();
    int last_migrated_particle_count = 0;

    void initialize_T_particle_from_state();
    void apply_radiation_to_particles();
    void calibrate_radiation();

    // Логирует энергетический бюджет по coarse - ячейкам в energy_balance.dat.
        // Вызывается каждые radiation_interval шагов (после apply_radiation_to_particles).
        // Epot_before — снимок E_pot_LJ всех частиц ДО применения радиации.
        // Позволяет определить коэффициент пересчёта Q_net → ΔE_pot.
        void write_energy_balance_log(int step, double time,
            const std::vector<double>&Epot_before,
            const std::vector<double>& Ekin_before);

    std::vector<double> T_before_radiation;  // снимок T_particle до радиации
    std::vector<double> Epot_before;         // снимок E_pot до радиации
    std::vector<double>Ekin_before;
};

#endif