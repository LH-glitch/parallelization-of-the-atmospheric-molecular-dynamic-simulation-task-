#pragma once
#ifndef KNOWLEDGE_BASE_H
#define KNOWLEDGE_BASE_H

#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <ctime>

// ============================================================
// Phase 19B: Optimization Knowledge Base
// One record per simulation run. Written by rank 0 only.
// Appended to optimization_knowledge_base.csv — never overwritten.
// ============================================================

struct OptimizationKnowledgeRecord {
    // Run identity
    int         run_id           = 0;
    std::string timestamp;
    std::string workload_type;
    int         mpi_ranks        = 1;
    int         omp_threads      = 1;

    // Active phase flags (0=off, 1=on)
    int         active_phase8    = 0;
    int         active_phase9    = 0;
    int         active_phase10   = 0;
    int         active_phase11   = 0;
    int         active_phase12   = 0;
    int         active_phase13   = 0;
    int         active_phase14   = 0;
    int         active_phase15   = 0;
    int         active_phase16   = 0;
    int         active_phase17   = 0;
    int         active_phase18   = 0;

    // Timing (seconds, MPI-max across ranks)
    double      runtime_seconds        = 0.0;
    double      ghost_exchange_time    = 0.0;
    double      migration_time         = 0.0;
    double      sync_time              = 0.0;
    double      force_time             = 0.0;

    // Load balance
    double      load_ratio             = 1.0;

    // Per-phase net benefits (seconds saved; negative = overhead)
    double      net_phase12            = 0.0;
    double      net_phase13            = 0.0;
    double      net_phase14            = 0.0;
    double      net_phase17            = 0.0;
    double      net_phase18            = 0.0;

    // Per-phase recommendations: continue | disable | not_evaluated
    std::string phase12_recommendation;
    std::string phase13_recommendation;
    std::string phase14_recommendation;
    std::string phase17_recommendation;
    std::string phase18_recommendation;

    // Validation
    int         determinism_valid      = 1;
    int         integration_ok         = 1;

    // Phase 22: Adaptive Hex Analysis (optional columns — backward-compatible)
    int         active_phase22              = 0;
    std::string phase22_decision;               // refine | coarsen | hold | ""
    int         phase22_candidate_count    = 0;
    double      phase22_expected_benefit   = 0.0;
    std::string phase22_recommendation;         // enable_refinement | enable_coarsening | continue | not_evaluated

    // Phase 23: Adaptive Dynamic Ghost Regions (optional columns — backward-compatible)
    int         active_phase23              = 0;
    std::string phase23_recommendation;         // continue | tune | disable | not_evaluated
    double      phase23_expected_benefit    = 0.0;  // ghost time saved (seconds)
    double      phase23_ghost_reduction_pct = 0.0;  // ghost reduction percent
    int         phase23_safe                = 1;    // 1=safe, 0=safety violation

    // Phase 24: Event-Based Synchronization (optional columns — backward-compatible)
    int         active_phase24              = 0;
    std::string phase24_recommendation;         // continue | tune | disable | not_evaluated
    double      phase24_expected_benefit    = 0.0;  // sync time saved (seconds)
    double      phase24_sync_reduction_pct  = 0.0;  // sync reduction percent
    int         phase24_safe                = 1;    // 1=safe, 0=safety violation

    // Phase 25: Receiver-Side Predictive Migration (optional columns — backward-compatible)
    int         active_phase25              = 0;
    std::string phase25_recommendation;         // continue | tune | disable | not_evaluated
    double      phase25_expected_benefit    = 0.0;  // migration time saved (seconds)
    long long   phase25_bytes_saved         = 0;    // bytes saved by ownership transfers
    int         phase25_safe                = 1;    // 1=safe, 0=safety violation

    // Phase 26: Double Boundary Evaluation (optional columns — backward-compatible)
    int         active_phase26              = 0;
    std::string phase26_recommendation;         // continue | tune | disable | not_evaluated
    double      phase26_expected_benefit    = 0.0;  // ghost time saved (seconds)
    double      phase26_comm_reduction      = 0.0;  // communication reduction percent
    int         phase26_safe                = 1;    // 1=safe, 0=safety violation

    // Phase 27: Real Adaptive Hex Topology (optional columns — backward-compatible)
    int         active_phase27              = 0;
    int         phase27_splits             = 0;     // actual domain splits executed
    int         phase27_merges             = 0;     // actual domain merges executed
    double      phase27_load_improvement   = 0.0;   // load CV reduction percent
    double      phase27_runtime_benefit    = 0.0;   // estimated runtime benefit (seconds)
    int         phase27_rollback_count     = 0;     // rollback events (topology restored)
    int         phase27_safe               = 1;     // 1=safe, 0=safety violation

    // Phase 27B: Communication-Efficient Transfer (optional columns -- backward-compatible)
    double      phase27_comm_overhead_s    = 0.0;   // chrono time of topology transfer op
    long long   phase27_bytes_sent         = 0;     // bytes moved (in-memory particle reassignment)
    int         phase27_hops_avoided       = 0;     // intermediate hops avoided (always 0)
    int         phase27_comm_safe          = 1;     // 1=safe, 0=comm error detected

    // Phase 28: Global AI Optimization Manager (optional columns -- backward-compatible)
    std::string p28_selected_combo;                  // recommended combination (e.g. "23+24+27")
    double      p28_predicted_gain      = 0.0;       // predicted total benefit of current combo (s)
    double      p28_actual_gain         = 0.0;       // measured total benefit from active phases (s)
    double      p28_prediction_error    = 0.0;       // |predicted - actual|
    int         p28_combination_success = 0;         // 1=actual >= 0.5*predicted, 0=underperformed

    // Phase 29: Adaptive Ghost Communication Scheduling (optional columns -- backward-compatible)
    int    active_phase29              = 0;     // 1 if --phase29 was active
    double phase29_avg_interval        = 1.0;  // mean steps between ghost exchanges
    double phase29_comm_saved_pct      = 0.0;  // % of ghost exchanges skipped
    double phase29_ghost_time_saved_s  = 0.0;  // estimated ghost time saved (s)
    int    phase29_emergency_syncs     = 0;    // safety-gate-triggered forced syncs
    int    phase29_safe                = 1;    // 1=no correctness violations

    // Phase 30: Adaptive Ghost Region Size (optional columns -- backward-compatible)
    int    active_phase30              = 0;
    double phase30_avg_ghost_width     = 0.0;  // avg ghost fraction (multiple of boundary_fraction)
    double phase30_ghost_reduction_pct = 0.0;  // estimated % reduction vs baseline
    double phase30_runtime_gain        = 0.0;  // estimated ghost time saved (s)
    int    phase30_safe                = 1;    // 1=no false negatives/ownership errors
    int    phase30_validation          = 0;    // 1=integration_ok && safe

    // Phase 31: Receiver-Side Predictive Migration (optional columns -- backward-compatible)
    int    active_phase31                  = 0;
    double phase31_prediction_accuracy_pct = 0.0; // confirmed/(confirmed+false) × 100
    int    phase31_receiver_prepared_hits  = 0;   // incoming predictions confirmed on receiver
    int    phase31_false_predictions       = 0;   // expired outgoing predictions
    double phase31_migration_time_saved    = 0.0; // estimated latency saved (s)
    double phase31_runtime_gain            = 0.0; // net_phase31_s
    int    phase31_safe                    = 1;   // 1=no early ownership / no duplicates
    int    phase31_validation              = 0;   // 1=integration_ok && safe

    // Phase 31B: Adaptive Gaussian Receiver-Side Predictive Migration (optional, backward-compatible)
    int    active_phase31b                     = 0;
    double p31b_used_prediction_percent        = 0.0; // used/sent × 100
    double p31b_avg_prediction_horizon         = 3.0; // avg adaptive horizon (steps)
    int    p31b_hashmap_hits                   = 0;   // receiver cache hits
    int    p31b_hashmap_misses                 = 0;   // receiver cache misses
    int    p31b_horizon_increases              = 0;   // horizon adjustments up
    int    p31b_horizon_decreases              = 0;   // horizon adjustments down
    double p31b_runtime_gain                   = 0.0; // net_phase31b_s
    int    p31b_safe                           = 1;   // 1=no early ownership / no duplicates
    int    p31b_validation                     = 0;   // 1=integration_ok && safe

    // Phase 32: Adaptive Hexagonal Refinement and Coarsening (optional, backward-compatible)
    int    active_phase32                      = 0;
    int    p32_splits                          = 0;   // total refinement events
    int    p32_merges                          = 0;   // total coarsening events
    int    p32_domains_before                  = 0;   // non-empty domains before Phase 32
    int    p32_domains_after                   = 0;   // non-empty domains after Phase 32
    double p32_load_cv_before                  = 0.0;
    double p32_load_cv_after                   = 0.0;
    double p32_runtime_gain                    = 0.0; // net_phase32_s
    int    p32_safe                            = 1;   // 1=no particle loss / no ownership error
    int    p32_validation                      = 0;   // 1=integration_ok && safe

    // Phase 33: AI Optimization Manager (Q-learning) — optional, backward-compatible
    int    active_phase33                      = 0;
    int    ai_state                            = 0;   // Q-table state index at run end
    int    ai_action                           = 0;   // last action taken
    double ai_reward                           = 0.0; // reward from last update
    double ai_q_before                         = 0.0; // Q(s,a) before last update
    double ai_q_after                          = 0.0; // Q(s,a) after last update
    double ai_confidence                       = 0.0; // max Q / Q range for last state
    int    ai_learning_iteration               = 0;   // total Q-table updates
    // Phase 33B: Persistent AI Learning Memory (5 fields, cols 122-127)
    int    active_phase33b                     = 0;
    int    p33b_entries_loaded                 = 0;   // Q-entries loaded from disk at startup
    int    p33b_entries_saved                  = 0;   // Q-entries written to disk at end
    int    p33b_save_success                   = 0;   // 1 if Q-table was saved successfully
    int    p33b_history_success                = 0;   // 1 if run history was appended

    // Phase 34: AI Parameter Tuning Manager (5 fields, cols 127-132)
    int    active_phase34                      = 0;
    int    p34_params_considered               = 0;   // total tunable parameters (always 16)
    int    p34_params_changed                  = 0;   // parameters actually set to non-default value
    int    p34_memory_loaded                   = 0;   // 1 if ai_param_table.csv was loaded
    int    p34_unsafe_reverts                  = 0;   // safety gate: reverts due to integration failure

    // Phase 35: Non-Blocking Ghost Communication Overlap (5 fields, cols 132-137)
    int    active_phase35                      = 0;
    int    p35_interior_particles              = 0;   // particles not on any domain boundary
    int    p35_boundary_particles              = 0;   // particles on at least one boundary
    double p35_hidden_comm_pct                 = 0.0; // % of ghost exchange hidden by overlap work
    int    p35_fallback_used                   = 0;   // 1 = single-process (nothing to overlap)

    // Phase 36: AI Strategy Combination Manager (7 fields, cols 137-144)
    int         active_phase36        = 0;            // 1 when Phase 36 ran this invocation
    int         p36_combo_mask        = 0;            // bitmask of currently active phases (10 bits)
    std::string p36_selected_phases;                  // pipe-separated phase names (e.g. Phase8|Phase12)
    double      p36_combo_reward      = 0.0;          // reward computed for current combo+run
    double      p36_combo_confidence  = 0.0;          // confidence in recommendation [0,1]
    int         p36_safe_default_used = 0;            // 1 = fell back to conservative default combo
    int         p36_validation        = 0;            // 1 = integration_ok for this run

    // Phase 37: Autonomous AI Runtime Controller (7 fields, cols 144-151)
    int         active_phase37               = 0;     // 1 when Phase 37 ran this invocation
    int         p37_phase_changes            = 0;     // number of combo switches applied mid-run
    int         p37_parameter_changes        = 0;     // parameter tuning changes (future use, 0 now)
    int         p37_rollbacks                = 0;     // number of rollbacks triggered
    std::string p37_current_configuration;            // pipe-separated phases active at end of run
    double      p37_confidence               = 0.0;   // confidence in last chosen combo [0,1]
    int         p37_validation               = 0;     // 1 = integration_ok and no unsafe decisions
};

// CSV header matching field order in to_csv_row()
static const char* const KB_CSV_HEADER =
    "run_id,timestamp,workload_type,mpi_ranks,omp_threads,"
    "active_phase8,active_phase9,active_phase10,active_phase11,"
    "active_phase12,active_phase13,active_phase14,active_phase15,"
    "active_phase16,active_phase17,active_phase18,"
    "runtime_seconds,ghost_exchange_time,migration_time,sync_time,force_time,"
    "load_ratio,"
    "net_phase12,net_phase13,net_phase14,net_phase17,net_phase18,"
    "phase12_recommendation,phase13_recommendation,"
    "phase14_recommendation,phase17_recommendation,phase18_recommendation,"
    "determinism_valid,integration_ok,"
    "active_phase22,phase22_decision,phase22_candidate_count,"
    "phase22_expected_benefit,phase22_recommendation,"
    "active_phase23,phase23_recommendation,"
    "phase23_expected_benefit,phase23_ghost_reduction_pct,phase23_safe,"
    "active_phase24,phase24_recommendation,"
    "phase24_expected_benefit,phase24_sync_reduction_pct,phase24_safe,"
    "active_phase25,phase25_recommendation,"
    "phase25_expected_benefit,phase25_bytes_saved,phase25_safe,"
    "active_phase26,phase26_recommendation,"
    "phase26_expected_benefit,phase26_comm_reduction,phase26_safe,"
    "active_phase27,phase27_splits,phase27_merges,"
    "phase27_load_improvement,phase27_runtime_benefit,"
    "phase27_rollback_count,phase27_safe,"
    "phase27_comm_overhead_s,phase27_bytes_sent,"
    "phase27_hops_avoided,phase27_comm_safe,"
    "p28_selected_combo,p28_predicted_gain,p28_actual_gain,"
    "p28_prediction_error,p28_combination_success,"
    "active_phase29,phase29_avg_interval,phase29_comm_saved_pct,"
    "phase29_ghost_time_saved_s,phase29_emergency_syncs,phase29_safe,"
    "active_phase30,phase30_avg_ghost_width,phase30_ghost_reduction_pct,"
    "phase30_runtime_gain,phase30_safe,phase30_validation,"
    "active_phase31,phase31_prediction_accuracy_pct,phase31_receiver_prepared_hits,"
    "phase31_false_predictions,phase31_migration_time_saved,phase31_runtime_gain,"
    "phase31_safe,phase31_validation,"
    "active_phase31b,p31b_used_prediction_percent,p31b_avg_prediction_horizon,"
    "p31b_hashmap_hits,p31b_hashmap_misses,p31b_horizon_increases,p31b_horizon_decreases,"
    "p31b_runtime_gain,p31b_safe,p31b_validation,"
    "active_phase32,p32_splits,p32_merges,p32_domains_before,p32_domains_after,"
    "p32_load_cv_before,p32_load_cv_after,p32_runtime_gain,p32_safe,p32_validation,"
    "active_phase33,ai_state,ai_action,ai_reward,ai_q_before,ai_q_after,"
    "ai_confidence,ai_learning_iteration,"
    "active_phase33b,p33b_entries_loaded,p33b_entries_saved,"
    "p33b_save_success,p33b_history_success,"
    "active_phase34,p34_params_considered,p34_params_changed,"
    "p34_memory_loaded,p34_unsafe_reverts,"
    "active_phase35,p35_interior_particles,p35_boundary_particles,"
    "p35_hidden_comm_pct,p35_fallback_used,"
    "active_phase36,p36_combo_mask,p36_selected_phases,"
    "p36_combo_reward,p36_combo_confidence,p36_safe_default_used,p36_validation,"
    "active_phase37,p37_phase_changes,p37_parameter_changes,"
    "p37_rollbacks,p37_current_configuration,p37_confidence,p37_validation\n";

// Serialize one record to CSV row
inline std::string to_csv_row(const OptimizationKnowledgeRecord& r) {
    std::ostringstream ss;
    ss << std::fixed;
    ss.precision(6);
    ss << r.run_id << ","
       << r.timestamp << ","
       << r.workload_type << ","
       << r.mpi_ranks << ","
       << r.omp_threads << ","
       << r.active_phase8  << "," << r.active_phase9  << ","
       << r.active_phase10 << "," << r.active_phase11 << ","
       << r.active_phase12 << "," << r.active_phase13 << ","
       << r.active_phase14 << "," << r.active_phase15 << ","
       << r.active_phase16 << "," << r.active_phase17 << ","
       << r.active_phase18 << ","
       << r.runtime_seconds     << ","
       << r.ghost_exchange_time << ","
       << r.migration_time      << ","
       << r.sync_time           << ","
       << r.force_time          << ","
       << r.load_ratio          << ","
       << r.net_phase12         << ","
       << r.net_phase13         << ","
       << r.net_phase14         << ","
       << r.net_phase17         << ","
       << r.net_phase18         << ","
       << r.phase12_recommendation << ","
       << r.phase13_recommendation << ","
       << r.phase14_recommendation << ","
       << r.phase17_recommendation << ","
       << r.phase18_recommendation << ","
       << r.determinism_valid << ","
       << r.integration_ok    << ","
       << r.active_phase22    << ","
       << r.phase22_decision  << ",";
    ss.precision(2);
    ss << r.phase22_candidate_count   << ","
       << r.phase22_expected_benefit  << ","
       << r.phase22_recommendation    << ","
       << r.active_phase23            << ","
       << r.phase23_recommendation    << ",";
    ss.precision(6);
    ss << r.phase23_expected_benefit    << ",";
    ss.precision(2);
    ss << r.phase23_ghost_reduction_pct << ","
       << r.phase23_safe                << ","
       << r.active_phase24              << ","
       << r.phase24_recommendation      << ",";
    ss.precision(6);
    ss << r.phase24_expected_benefit    << ",";
    ss.precision(2);
    ss << r.phase24_sync_reduction_pct  << ","
       << r.phase24_safe                << ","
       << r.active_phase25              << ","
       << r.phase25_recommendation      << ",";
    ss.precision(6);
    ss << r.phase25_expected_benefit    << ",";
    ss.precision(2);
    ss << r.phase25_bytes_saved         << ","
       << r.phase25_safe                << ","
       << r.active_phase26              << ","
       << r.phase26_recommendation      << ",";
    ss.precision(6);
    ss << r.phase26_expected_benefit    << ",";
    ss.precision(2);
    ss << r.phase26_comm_reduction      << ","
       << r.phase26_safe                << ","
       << r.active_phase27              << ","
       << r.phase27_splits              << ","
       << r.phase27_merges              << ",";
    ss.precision(6);
    ss << r.phase27_load_improvement    << ","
       << r.phase27_runtime_benefit     << ",";
    ss.precision(2);
    ss << r.phase27_rollback_count      << ","
       << r.phase27_safe                << ",";
    ss.precision(6);
    ss << r.phase27_comm_overhead_s     << ",";
    ss.precision(2);
    ss << r.phase27_bytes_sent          << ","
       << r.phase27_hops_avoided        << ","
       << r.phase27_comm_safe           << ","
       << r.p28_selected_combo          << ",";
    ss.precision(6);
    ss << r.p28_predicted_gain          << ","
       << r.p28_actual_gain             << ","
       << r.p28_prediction_error        << ",";
    ss.precision(2);
    ss << r.p28_combination_success     << ",";
    ss.precision(2);
    ss << r.active_phase29              << ",";
    ss.precision(6);
    ss << r.phase29_avg_interval        << ",";
    ss.precision(2);
    ss << r.phase29_comm_saved_pct      << ",";
    ss.precision(6);
    ss << r.phase29_ghost_time_saved_s  << ",";
    ss.precision(2);
    ss << r.phase29_emergency_syncs     << ","
       << r.phase29_safe                << ",";
    ss.precision(2);
    ss << r.active_phase30              << ",";
    ss.precision(6);
    ss << r.phase30_avg_ghost_width     << ",";
    ss.precision(2);
    ss << r.phase30_ghost_reduction_pct << ",";
    ss.precision(6);
    ss << r.phase30_runtime_gain        << ",";
    ss.precision(2);
    ss << r.phase30_safe                << ","
       << r.phase30_validation          << ",";
    ss.precision(2);
    ss << r.active_phase31             << ",";
    ss.precision(4);
    ss << r.phase31_prediction_accuracy_pct << ",";
    ss.precision(2);
    ss << r.phase31_receiver_prepared_hits  << ","
       << r.phase31_false_predictions       << ",";
    ss.precision(6);
    ss << r.phase31_migration_time_saved    << ","
       << r.phase31_runtime_gain            << ",";
    ss.precision(2);
    ss << r.phase31_safe               << ","
       << r.phase31_validation         << ",";
    ss.precision(2);
    ss << r.active_phase31b            << ",";
    ss.precision(4);
    ss << r.p31b_used_prediction_percent  << ","
       << r.p31b_avg_prediction_horizon   << ",";
    ss.precision(2);
    ss << r.p31b_hashmap_hits          << ","
       << r.p31b_hashmap_misses        << ","
       << r.p31b_horizon_increases     << ","
       << r.p31b_horizon_decreases     << ",";
    ss.precision(6);
    ss << r.p31b_runtime_gain          << ",";
    ss.precision(2);
    ss << r.p31b_safe                  << ","
       << r.p31b_validation            << ",";
    ss.precision(2);
    ss << r.active_phase32             << ","
       << r.p32_splits                 << ","
       << r.p32_merges                 << ","
       << r.p32_domains_before         << ","
       << r.p32_domains_after          << ",";
    ss.precision(6);
    ss << r.p32_load_cv_before         << ","
       << r.p32_load_cv_after          << ","
       << r.p32_runtime_gain           << ",";
    ss.precision(2);
    ss << r.p32_safe                   << ","
       << r.p32_validation             << ",";
    ss.precision(2);
    ss << r.active_phase33             << ","
       << r.ai_state                   << ","
       << r.ai_action                  << ",";
    ss.precision(6);
    ss << r.ai_reward                  << ","
       << r.ai_q_before                << ","
       << r.ai_q_after                 << ","
       << r.ai_confidence              << ",";
    ss.precision(2);
    ss << r.ai_learning_iteration      << ","
       << r.active_phase33b            << ","
       << r.p33b_entries_loaded        << ","
       << r.p33b_entries_saved         << ","
       << r.p33b_save_success          << ","
       << r.p33b_history_success       << ","
       << r.active_phase34             << ","
       << r.p34_params_considered      << ","
       << r.p34_params_changed         << ","
       << r.p34_memory_loaded          << ","
       << r.p34_unsafe_reverts         << ","
       << r.active_phase35             << ","
       << r.p35_interior_particles     << ","
       << r.p35_boundary_particles     << ",";
    ss.precision(4);
    ss << r.p35_hidden_comm_pct        << ",";
    ss.precision(0);
    ss << r.p35_fallback_used          << ","
       << r.active_phase36             << ","
       << r.p36_combo_mask             << ","
       << r.p36_selected_phases        << ",";
    ss.precision(4);
    ss << r.p36_combo_reward           << ","
       << r.p36_combo_confidence       << ",";
    ss.precision(0);
    ss << r.p36_safe_default_used      << ","
       << r.p36_validation             << ","
       << r.active_phase37             << ","
       << r.p37_phase_changes          << ","
       << r.p37_parameter_changes      << ","
       << r.p37_rollbacks              << ","
       << r.p37_current_configuration  << ",";
    ss.precision(4);
    ss << r.p37_confidence             << ",";
    ss.precision(0);
    ss << r.p37_validation             << "\n";
    return ss.str();
}

// Parse a CSV row back into a record (for load_from_file).
// Returns false if the row has wrong field count (corrupt / header line).
inline bool from_csv_row(const std::string& line, OptimizationKnowledgeRecord& out) {
    std::istringstream ss(line);
    std::vector<std::string> fields;
    std::string tok;
    while (std::getline(ss, tok, ',')) fields.push_back(tok);
    if (fields.size() < 34) return false;
    int i = 0;
    try {
        out.run_id            = std::stoi(fields[i++]);
        out.timestamp         = fields[i++];
        out.workload_type     = fields[i++];
        out.mpi_ranks         = std::stoi(fields[i++]);
        out.omp_threads       = std::stoi(fields[i++]);
        out.active_phase8     = std::stoi(fields[i++]);
        out.active_phase9     = std::stoi(fields[i++]);
        out.active_phase10    = std::stoi(fields[i++]);
        out.active_phase11    = std::stoi(fields[i++]);
        out.active_phase12    = std::stoi(fields[i++]);
        out.active_phase13    = std::stoi(fields[i++]);
        out.active_phase14    = std::stoi(fields[i++]);
        out.active_phase15    = std::stoi(fields[i++]);
        out.active_phase16    = std::stoi(fields[i++]);
        out.active_phase17    = std::stoi(fields[i++]);
        out.active_phase18    = std::stoi(fields[i++]);
        out.runtime_seconds     = std::stod(fields[i++]);
        out.ghost_exchange_time = std::stod(fields[i++]);
        out.migration_time      = std::stod(fields[i++]);
        out.sync_time           = std::stod(fields[i++]);
        out.force_time          = std::stod(fields[i++]);
        out.load_ratio          = std::stod(fields[i++]);
        out.net_phase12         = std::stod(fields[i++]);
        out.net_phase13         = std::stod(fields[i++]);
        out.net_phase14         = std::stod(fields[i++]);
        out.net_phase17         = std::stod(fields[i++]);
        out.net_phase18         = std::stod(fields[i++]);
        out.phase12_recommendation = fields[i++];
        out.phase13_recommendation = fields[i++];
        out.phase14_recommendation = fields[i++];
        out.phase17_recommendation = fields[i++];
        out.phase18_recommendation = fields[i++];
        out.determinism_valid   = std::stoi(fields[i++]);
        out.integration_ok      = std::stoi(fields[i++]);
        // Phase 22 fields are optional (backward-compatible with 34-column rows).
        if (fields.size() >= 39) {
            out.active_phase22           = std::stoi(fields[i++]);
            out.phase22_decision         = fields[i++];
            out.phase22_candidate_count  = std::stoi(fields[i++]);
            out.phase22_expected_benefit = std::stod(fields[i++]);
            out.phase22_recommendation   = fields[i++];
        }
        // Phase 23 fields are optional (backward-compatible with 39-column rows).
        if (fields.size() >= 44) {
            out.active_phase23              = std::stoi(fields[i++]);
            out.phase23_recommendation      = fields[i++];
            out.phase23_expected_benefit    = std::stod(fields[i++]);
            out.phase23_ghost_reduction_pct = std::stod(fields[i++]);
            out.phase23_safe                = std::stoi(fields[i++]);
        }
        // Phase 24 fields are optional (backward-compatible with 44-column rows).
        if (fields.size() >= 49) {
            out.active_phase24              = std::stoi(fields[i++]);
            out.phase24_recommendation      = fields[i++];
            out.phase24_expected_benefit    = std::stod(fields[i++]);
            out.phase24_sync_reduction_pct  = std::stod(fields[i++]);
            out.phase24_safe                = std::stoi(fields[i++]);
        }
        // Phase 25 fields are optional (backward-compatible with 49-column rows).
        if (fields.size() >= 54) {
            out.active_phase25              = std::stoi(fields[i++]);
            out.phase25_recommendation      = fields[i++];
            out.phase25_expected_benefit    = std::stod(fields[i++]);
            out.phase25_bytes_saved         = std::stoll(fields[i++]);
            out.phase25_safe                = std::stoi(fields[i++]);
        }
        // Phase 26 fields are optional (backward-compatible with 54-column rows).
        if (fields.size() >= 59) {
            out.active_phase26              = std::stoi(fields[i++]);
            out.phase26_recommendation      = fields[i++];
            out.phase26_expected_benefit    = std::stod(fields[i++]);
            out.phase26_comm_reduction      = std::stod(fields[i++]);
            out.phase26_safe                = std::stoi(fields[i++]);
        }
        // Phase 27 fields are optional (backward-compatible with 59-column rows).
        if (fields.size() >= 66) {
            out.active_phase27              = std::stoi(fields[i++]);
            out.phase27_splits              = std::stoi(fields[i++]);
            out.phase27_merges              = std::stoi(fields[i++]);
            out.phase27_load_improvement    = std::stod(fields[i++]);
            out.phase27_runtime_benefit     = std::stod(fields[i++]);
            out.phase27_rollback_count      = std::stoi(fields[i++]);
            out.phase27_safe                = std::stoi(fields[i++]);
        }
        // Phase 27B fields are optional (backward-compatible with 66-column rows).
        if (fields.size() >= 70) {
            out.phase27_comm_overhead_s     = std::stod(fields[i++]);
            out.phase27_bytes_sent          = static_cast<long long>(std::stoll(fields[i++]));
            out.phase27_hops_avoided        = std::stoi(fields[i++]);
            out.phase27_comm_safe           = std::stoi(fields[i++]);
        }
        // Phase 28 fields are optional (backward-compatible with 70-column rows).
        if (fields.size() >= 75) {
            out.p28_selected_combo       = fields[i++];
            out.p28_predicted_gain       = std::stod(fields[i++]);
            out.p28_actual_gain          = std::stod(fields[i++]);
            out.p28_prediction_error     = std::stod(fields[i++]);
            out.p28_combination_success  = std::stoi(fields[i++]);
        }
        // Phase 29 fields are optional (backward-compatible with 75-column rows).
        if (fields.size() >= 81) {
            out.active_phase29             = std::stoi(fields[i++]);
            out.phase29_avg_interval       = std::stod(fields[i++]);
            out.phase29_comm_saved_pct     = std::stod(fields[i++]);
            out.phase29_ghost_time_saved_s = std::stod(fields[i++]);
            out.phase29_emergency_syncs    = std::stoi(fields[i++]);
            out.phase29_safe               = std::stoi(fields[i++]);
        }
        // Phase 30 fields are optional (backward-compatible with 81-column rows).
        if (fields.size() >= 87) {
            out.active_phase30             = std::stoi(fields[i++]);
            out.phase30_avg_ghost_width    = std::stod(fields[i++]);
            out.phase30_ghost_reduction_pct= std::stod(fields[i++]);
            out.phase30_runtime_gain       = std::stod(fields[i++]);
            out.phase30_safe               = std::stoi(fields[i++]);
            out.phase30_validation         = std::stoi(fields[i++]);
        }
        // Phase 31 fields are optional (backward-compatible with 87-column rows).
        if (fields.size() >= 95) {
            out.active_phase31                  = std::stoi(fields[i++]);
            out.phase31_prediction_accuracy_pct = std::stod(fields[i++]);
            out.phase31_receiver_prepared_hits  = std::stoi(fields[i++]);
            out.phase31_false_predictions       = std::stoi(fields[i++]);
            out.phase31_migration_time_saved    = std::stod(fields[i++]);
            out.phase31_runtime_gain            = std::stod(fields[i++]);
            out.phase31_safe                    = std::stoi(fields[i++]);
            out.phase31_validation              = std::stoi(fields[i++]);
        }
        // Phase 31B fields are optional (backward-compatible with 95-column rows).
        if (fields.size() >= 105) {
            out.active_phase31b                  = std::stoi(fields[i++]);
            out.p31b_used_prediction_percent     = std::stod(fields[i++]);
            out.p31b_avg_prediction_horizon      = std::stod(fields[i++]);
            out.p31b_hashmap_hits                = std::stoi(fields[i++]);
            out.p31b_hashmap_misses              = std::stoi(fields[i++]);
            out.p31b_horizon_increases           = std::stoi(fields[i++]);
            out.p31b_horizon_decreases           = std::stoi(fields[i++]);
            out.p31b_runtime_gain                = std::stod(fields[i++]);
            out.p31b_safe                        = std::stoi(fields[i++]);
            out.p31b_validation                  = std::stoi(fields[i++]);
        }
        // Phase 32 fields are optional (backward-compatible with 105-column rows).
        if (fields.size() >= 115) {
            out.active_phase32   = std::stoi(fields[i++]);
            out.p32_splits       = std::stoi(fields[i++]);
            out.p32_merges       = std::stoi(fields[i++]);
            out.p32_domains_before = std::stoi(fields[i++]);
            out.p32_domains_after  = std::stoi(fields[i++]);
            out.p32_load_cv_before = std::stod(fields[i++]);
            out.p32_load_cv_after  = std::stod(fields[i++]);
            out.p32_runtime_gain   = std::stod(fields[i++]);
            out.p32_safe           = std::stoi(fields[i++]);
            out.p32_validation     = std::stoi(fields[i++]);
        }
        // Phase 33 fields are optional (backward-compatible with 115-column rows).
        if (fields.size() >= 122) {
            out.active_phase33          = std::stoi(fields[i++]);
            out.ai_state                = std::stoi(fields[i++]);
            out.ai_action               = std::stoi(fields[i++]);
            out.ai_reward               = std::stod(fields[i++]);
            out.ai_q_before             = std::stod(fields[i++]);
            out.ai_q_after              = std::stod(fields[i++]);
            out.ai_confidence           = std::stod(fields[i++]);
            out.ai_learning_iteration   = std::stoi(fields[i++]);
        }
        // Phase 33B fields are optional (backward-compatible with 122-column rows).
        if (fields.size() >= 127) {
            out.active_phase33b         = std::stoi(fields[i++]);
            out.p33b_entries_loaded     = std::stoi(fields[i++]);
            out.p33b_entries_saved      = std::stoi(fields[i++]);
            out.p33b_save_success       = std::stoi(fields[i++]);
            out.p33b_history_success    = std::stoi(fields[i++]);
        }
        // Phase 34 fields are optional (backward-compatible with 127-column rows).
        if (fields.size() >= 132) {
            out.active_phase34          = std::stoi(fields[i++]);
            out.p34_params_considered   = std::stoi(fields[i++]);
            out.p34_params_changed      = std::stoi(fields[i++]);
            out.p34_memory_loaded       = std::stoi(fields[i++]);
            out.p34_unsafe_reverts      = std::stoi(fields[i++]);
        }
        // Phase 35 fields are optional (backward-compatible with 132-column rows).
        if (fields.size() >= 137) {
            out.active_phase35              = std::stoi(fields[i++]);
            out.p35_interior_particles      = std::stoi(fields[i++]);
            out.p35_boundary_particles      = std::stoi(fields[i++]);
            out.p35_hidden_comm_pct         = std::stod(fields[i++]);
            out.p35_fallback_used           = std::stoi(fields[i++]);
        }
        // Phase 36 fields are optional (backward-compatible with 137-column rows).
        if (fields.size() >= 144) {
            out.active_phase36              = std::stoi(fields[i++]);
            out.p36_combo_mask              = std::stoi(fields[i++]);
            out.p36_selected_phases         = fields[i++];
            out.p36_combo_reward            = std::stod(fields[i++]);
            out.p36_combo_confidence        = std::stod(fields[i++]);
            out.p36_safe_default_used       = std::stoi(fields[i++]);
            out.p36_validation              = std::stoi(fields[i++]);
        }
        // Phase 37 fields are optional (backward-compatible with 144-column rows).
        if (fields.size() >= 152) {
            out.active_phase37              = std::stoi(fields[i++]);
            out.p37_phase_changes           = std::stoi(fields[i++]);
            out.p37_parameter_changes       = std::stoi(fields[i++]);
            out.p37_rollbacks               = std::stoi(fields[i++]);
            out.p37_current_configuration   = fields[i++];
            out.p37_confidence              = std::stod(fields[i++]);
            out.p37_validation              = std::stoi(fields[i++]);
        }
    } catch (...) {
        return false;
    }
    return true;
}

// ============================================================
// OptimizationKnowledgeBase: in-memory store + CSV persistence
// ============================================================
class OptimizationKnowledgeBase {
public:
    // Add a record to the in-memory store (does NOT write to disk).
    void add_record(const OptimizationKnowledgeRecord& r) {
        records_.push_back(r);
    }

    // Append all records added via add_record() since the last save to CSV.
    // Creates the file with header if it does not yet exist.
    // Never truncates existing content.
    // Returns true on success.
    bool save_to_file(const std::string& path) {
        if (records_.empty()) return true;

        // Check whether the file exists and has content → write header only if new.
        bool need_header = false;
        {
            std::ifstream probe(path);
            if (!probe.good()) need_header = true;
            else {
                // Check it's not empty
                probe.seekg(0, std::ios::end);
                if (probe.tellg() == 0) need_header = true;
            }
        }

        std::ofstream out(path, std::ios::app);
        if (!out.is_open()) return false;

        if (need_header) out << KB_CSV_HEADER;

        for (const auto& rec : records_) {
            out << to_csv_row(rec);
        }
        return out.good();
    }

    // Load existing records from CSV (for record_count / history queries).
    // Skips the header line and any malformed rows.
    // Returns true if file opened successfully (even if empty).
    bool load_from_file(const std::string& path) {
        loaded_records_.clear();
        std::ifstream in(path);
        if (!in.is_open()) return false;
        std::string line;
        bool first = true;
        while (std::getline(in, line)) {
            if (first) { first = false; continue; }  // skip header
            if (line.empty()) continue;
            OptimizationKnowledgeRecord rec;
            if (from_csv_row(line, rec)) loaded_records_.push_back(rec);
        }
        return true;
    }

    // Number of records currently in in-memory store (added via add_record).
    int record_count() const { return static_cast<int>(records_.size()); }

    // Number of records loaded from file via load_from_file().
    int loaded_record_count() const { return static_cast<int>(loaded_records_.size()); }

    const std::vector<OptimizationKnowledgeRecord>& get_loaded_records() const {
        return loaded_records_;
    }

private:
    std::vector<OptimizationKnowledgeRecord> records_;         // pending writes
    std::vector<OptimizationKnowledgeRecord> loaded_records_;  // history from file
};

// Convenience: create a timestamp string "YYYY-MM-DD HH:MM:SS"
inline std::string kb_timestamp_now() {
    const std::time_t t = std::time(nullptr);
    struct tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &t);
#else
    localtime_r(&t, &tm_buf);
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
        tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
        tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
    return std::string(buf);
}

#endif // KNOWLEDGE_BASE_H
