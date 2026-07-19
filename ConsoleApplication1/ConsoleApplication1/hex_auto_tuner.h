#pragma once

#include "params.h"
#include <cstdint>
#include <iosfwd>
#include <string>
#include <utility>
#include <vector>

// Per-trial metrics collected during a single benchmark run.
struct BenchmarkMetrics {
    int    candidate_domains       = 0;
    int    actual_domains          = 0;
    int    hex_q                   = 0;
    int    hex_r                   = 0;
    int    trial                   = 0;
    double total_runtime           = 0.0;
    double ghost_exchange_time     = 0.0;
    double migration_time          = 0.0;
    double sync_time               = 0.0;
    double force_time              = 0.0;
    int    particles_min           = 0;
    int    particles_max           = 0;
    double particles_avg           = 0.0;
    int    domains_min             = 0;
    int    domains_max             = 0;
    double domains_avg             = 0.0;
    double imbalance_ratio         = 1.0;
    int    cross_rank_edges_before = 0;
    int    cross_rank_edges_after  = 0;
    double coverage_percent        = 100.0;
    bool   valid                   = false;
    double score                   = 1.0e18;
    // "OK", "FAILED", "SKIPPED" — set by run_single()
    std::string status             = "FAILED";
    // Ghost-zone ownership hysteresis (global sum across all ranks)
    long long   hysteresis_avoided      = 0;
    long long   hysteresis_confirmed    = 0;
    double      hysteresis_reduction_pct = 0.0;
};

// Final selection result.
struct TuneResult {
    int       selected_hex_q              = 4;
    int       selected_hex_r              = 4;
    int       selected_domains            = 16;
    double    best_runtime                = 0.0;
    double    best_ghost                  = 0.0;
    double    best_migration              = 0.0;
    double    best_sync                   = 0.0;
    double    best_force                  = 0.0;
    double    imbalance_ratio             = 1.0;
    int       cross_rank_edges            = 0;
    double    best_score                  = 1.0e18;
    bool      found_valid                 = false;
    // Ghost-zone ownership hysteresis for the winning trial
    long long best_hysteresis_avoided     = 0;
    long long best_hysteresis_confirmed   = 0;
    double    best_hysteresis_reduction   = 0.0;
};

class HexAutoTuner {
public:
    static constexpr int BENCHMARK_STEPS        = 20;
    static constexpr int TRIALS_PER_CANDIDATE   = 2;

    // base_params is copied so the tuner can mutate it freely per trial.
    HexAutoTuner(Params base_params,
                 const std::vector<MoleculeType>& mol_types,
                 int rank,
                 int world_size);

    // Run full benchmark loop and return the best result.
    // Collective: must be called on all MPI ranks simultaneously.
    TuneResult run();

    // Print [AUTO_HEX_TUNE_RESULT] block to os (call from rank 0 only).
    void print_result(std::ostream& os, const TuneResult& result) const;

    // Write CSV of all trial results (rank 0 only; others return immediately).
    void save_csv(const std::string& filename) const;

    // Print compact final summary to stdout (rank 0 only).
    // Called automatically at the end of run() after MPI_Barrier.
    void print_final_summary(const TuneResult& r) const;

private:
    Params                         base_params_;
    const std::vector<MoleculeType>& mol_types_;
    int                            rank_;
    int                            world_size_;
    std::vector<BenchmarkMetrics>  all_results_;
    std::vector<int>               tested_candidates_;

    // Generate the sorted, deduplicated candidate domain counts.
    std::vector<int>   generate_candidates() const;

    // Find the closest (hex_q, hex_r) with hex_q * hex_r ≈ D.
    // Prefers near-square layouts (hex_q close to hex_r).
    std::pair<int,int> find_hex_layout(int D) const;

    // Scoring function from spec.
    double compute_score(const BenchmarkMetrics& m) const;

    // Run one benchmark trial and return collected metrics.
    // Collective: calls MPI_Allreduce internally.
    BenchmarkMetrics run_single(int candidate_D, int hex_q, int hex_r, int trial);

    // Task 7 (Part 4/5): FNV-1a hash of the concatenated contents of the
    // three persistent AI memory files (Q-table, parameter-memory, combo
    // table) as they currently exist on disk. Rank-0-only meaningful value
    // (0 on other ranks); used before/after each trial to verify trials do
    // not write to persistent memory (see [AUTO_TUNE_TRIAL_IDENTITY]).
    uint64_t ai_memory_files_checksum() const;

    // Shared implementation: write the full summary block to any stream.
    void write_final_summary_to(std::ostream& os, const TuneResult& r) const;

    // Convert BenchmarkMode enum to a human-readable string.
    static std::string benchmark_mode_str(BenchmarkMode m);
};
