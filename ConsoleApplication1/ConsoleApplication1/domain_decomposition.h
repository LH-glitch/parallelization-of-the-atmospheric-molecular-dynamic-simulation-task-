#ifndef DOMAIN_DECOMPOSITION_H
#define DOMAIN_DECOMPOSITION_H

#include "params.h"
#include "particle.h"
#include <iosfwd>
#include <vector>
#include <unordered_map>
#include <mpi.h>

// A read-only copy of a real particle from a neighbouring domain.
// Ghost particles are NEVER integrated, NEVER assigned ownership, and NEVER written to output.
// They exist solely to allow correct force computation near domain boundaries.
//
// Preparation for distributed communication: in the MPI version these copies
// will be received from remote ranks via halo-exchange (MPI_Sendrecv) instead
// of being copied locally within the same memory space.
struct GhostParticle {
    Particle data;              // full positional/thermal copy of the real particle
    int      source_particle_idx;  // index in the global particles[] array
    int      source_domain_id;     // domain that owns the real particle
    bool     is_predictive = false;
    int      lookahead_steps = 0;
};

struct GhostPacket {
    int source_domain_id = -1;
    int target_domain_id = -1;
    bool is_predictive_packet = false;
    std::vector<GhostParticle> particles;
};

struct PredictedMigration {
    int particle_index = -1;
    int source_domain_id = -1;
    int target_domain_id = -1;
    int lookahead_steps = 0;
    int predicted_for_step = -1;
    Vec3 predicted_position;
    bool confirmed = false;
};

struct PredictedMigrationPacket {
    int source_domain_id = -1;
    int target_domain_id = -1;
    std::vector<PredictedMigration> migrations;
};

struct Subdomain {
    int domain_id = -1;
    std::vector<int> particle_indices;
    std::vector<int> boundary_candidate_indices;
    std::vector<int> neighbor_domain_ids;

    // Read-only copies delivered by finalize_ghost_exchange().
    // Future hook: in the distributed version these will be filled by MPI_Irecv/
    // MPI_Test or another async receive completion path instead of local packet delivery.
    std::vector<GhostParticle> ghost_particles;
};

struct DomainDiagnostics {
    int total_particles = 0;
    int assigned_particles = 0;
    int boundary_candidates = 0;
    int duplicate_assignments = 0;
    int invalid_assignments = 0;
    bool all_particles_assigned_exactly_once = true;
    int total_ghost_particles = 0;  // sum of ghost_particles.size() over all domains
    int total_ghost_packets = 0;
    int delivered_ghost_packets = 0;
    int total_ghost_particles_sent = 0;
    int total_ghost_particles_received = 0;
    int ghost_duplicates_avoided = 0;
    int predictive_ghost_candidates = 0;
    int predictive_ghost_packets = 0;
    int predictive_ghosts_delivered = 0;
    int predictive_duplicates_avoided = 0;
    int predicted_migration_candidates = 0;
    int predicted_migration_packets = 0;
    int predicted_migrations_confirmed = 0;
    int predicted_migrations_discarded = 0;
    int prefetched_migration_hits = 0;
    std::vector<int> ghost_packets_sent_per_domain;
    std::vector<int> ghost_packets_received_per_domain;
    std::vector<int> ghost_particles_sent_per_domain;
    std::vector<int> ghost_particles_received_per_domain;
    std::vector<int> predictive_ghosts_sent_per_domain;
    std::vector<int> predictive_ghosts_received_per_domain;
    std::vector<int> predicted_migrations_sent_per_domain;
    std::vector<int> predicted_migrations_confirmed_per_domain;
    int mpi_ghost_packets_sent = 0;
    int mpi_ghost_packets_received = 0;
    int mpi_ghost_particles_sent = 0;
    int mpi_ghost_particles_received = 0;
    int mpi_migration_particles_sent = 0;
    int mpi_migration_particles_received = 0;
    int active_horizontal_neighbors = 0;
    int ghost_messages_sent = 0;
    double ghost_messages_saved_percent = 0.0;
    bool directional_mode_active = false;
    int cross_rank_edges_before = 0;
    int cross_rank_edges_after = 0;
    double communication_boundary_reduction_percent = 0.0;
    std::vector<int> domains_owned_per_rank;
    std::vector<int> particles_owned_per_rank;
};

class DomainDecomposition {
public:
    DomainDecomposition(const Params& params,
        int num_theta_bands = 4,
        int num_phi_sectors = 8,
        int num_z_layers = 2,
        double boundary_fraction = 0.15,
        int mpi_rank = 0,
        int mpi_world_size = 1);

    void rebuild(std::vector<Particle>& particles);
    // Migration communication improvement (this task, Section 7): the set of ranks that
    // own at least one domain geometrically adjacent to a domain THIS rank owns. Since a
    // particle can only cross into a geometrically adjacent domain in one integration step
    // (dt is small relative to domain size -- the same physical assumption the existing
    // hysteresis/ghost-zone machinery already relies on), this is a safe superset of "ranks
    // I could ever need to exchange a migrating particle with" -- recomputed every rebuild()
    // call (i.e. every step) so it always reflects the current domain_to_rank assignment,
    // including after any mid-run rebalancing (e.g. Phase 12).
    const std::vector<int>& get_potential_migration_peer_ranks() const { return potential_migration_peer_ranks_; }
    bool is_potential_migration_peer(int rank) const;
    // Public so callers that change domain_to_rank OUTSIDE of rebuild() (e.g. Phase 12's
    // mid-step rebalance_domain_ownership_by_particle_count()) can refresh the cache
    // immediately, rather than leaving it stale until the next rebuild() call.
    void refresh_potential_migration_peer_ranks() { recompute_potential_migration_peer_ranks(); }
    // Migration pipeline profiling (this task): wall-clock cost of the LAST rebuild()
    // call, split into the reset_ghost_exchange_state() portion (ghost invalidation) vs
    // the rest (domain/particle_to_domain reassignment). Rank-local; caller accumulates.
    double get_last_rebuild_ghost_invalidation_s() const { return last_rebuild_ghost_invalidation_s_; }
    double get_last_rebuild_total_s() const { return last_rebuild_total_s_; }

    void prepare_ghost_exchange();
    void pack_outbound_ghosts(const std::vector<Particle>& particles);
    void pack_predictive_outbound_ghosts(const std::vector<Particle>& particles);
    void finalize_ghost_exchange();

    // Phase 35: Non-blocking ghost exchange (MPI_Isend/MPI_Irecv).
    // Call begin after all packing is done. Caller may do work (e.g. classify
    // interior particles) while MPI data is in flight. Then call complete to
    // wait (MPI_Waitall) and unpack received ghost data into ghost_particles.
    void begin_nonblocking_ghost_exchange();
    void complete_nonblocking_ghost_exchange();
    double get_p35_last_wait_s() const { return p35_last_wait_s_; }
    void prepare_migration_prediction();
    void pack_predicted_migrations(const std::vector<Particle>& particles, int current_step);
    bool consume_predicted_migration(int particle_index,
        int source_domain_id,
        int target_domain_id,
        bool prefetched_hit);
    void finalize_migration_prediction();

    int assign_domain_id(const Vec3& pos) const;
    bool is_boundary_candidate(const Vec3& pos, int domain_id) const;

    // Returns the ghost-zone boundary fraction configured at construction.
    double get_boundary_fraction() const { return boundary_fraction; }

    // Returns true when pos lies within depth_fraction of any boundary of domain_id.
    // Used by migration hysteresis: if the particle just crossed into domain_id but
    // is still near the shared boundary, the caller should defer ownership transfer.
    bool is_in_hysteresis_zone(const Vec3& pos, int domain_id, double depth_fraction) const;

    const Subdomain* get_domain(int domain_id) const;
    const std::vector<Subdomain>& get_domains() const { return domains; }
    const std::vector<GhostPacket>& get_outbound_ghost_packets() const { return outbound_ghost_packets; }
    const std::vector<GhostPacket>& get_predictive_outbound_ghost_packets() const { return predictive_outbound_ghost_packets; }
    const std::vector<PredictedMigration>& get_predicted_migrations() const { return predicted_migrations; }
    bool has_prefetched_ghost(int target_domain_id, int source_domain_id, int particle_index) const;
    const std::vector<int>& get_particle_to_domain() const { return particle_to_domain; }
    const DomainDiagnostics& get_diagnostics() const { return diagnostics; }

    int get_num_domains() const { return static_cast<int>(domains.size()); }
    int get_num_regions() const { return num_regions; }
    int get_region_for_domain(int domain_id) const;
    const std::vector<int>& get_domain_to_region_map() const { return domain_to_region; }
    int get_num_theta_bands() const { return num_theta_bands; }
    int get_num_phi_sectors() const { return num_phi_sectors; }
    int get_local_rank() const { return mpi_rank; }
    int get_world_size() const { return mpi_world_size; }

    int get_rank_for_domain(int domain_id) const;
    bool is_local_domain(int domain_id) const;
    bool is_local_domain(int domain_id, int rank) const;
    std::vector<int> get_domains_for_rank(int rank) const;
    void rebalance_domain_ownership_by_particle_count(const std::vector<Particle>& particles);

    void set_mpi_migration_diagnostics(int sent, int received);

    // Speculative ghost force prediction support
    void save_ghost_snapshot();
    bool has_ghost_snapshot() const { return ghost_snapshot_valid_; }
    double compute_domain_prediction_error(int domain_index, double dt) const;
    const std::vector<std::vector<GhostParticle>>& get_ghost_snapshot() const { return ghost_snapshot_; }

    bool validate_assignment() const;
    bool validate_ghost_exchange() const;
    void validate_hex_coverage() const;
    void print_diagnostics(std::ostream& os) const;

    // Returns true if the most recent rebalance_domain_ownership_by_particle_count
    // fell back to the stable-dynamic balancer. Reset to false at each call.
    bool was_last_rebalance_fallback() const { return last_rebalance_used_fallback_; }

    // Phase 8: per-domain adaptive ghost-zone fractions.
    // Call init_p8_domain_fractions() once before the step loop; then simulation.cpp
    // calls set_p8_domain_fraction() per eval window. pack_outbound_ghosts() reads them.
    void   init_p8_domain_fractions(double min_f, double default_f, double max_f);
    double get_p8_domain_fraction(int domain_id) const;
    void   set_p8_domain_fraction(int domain_id, double fraction);
    long long get_p8_ghosts_skipped() const { return p8_ghosts_skipped_; }

    // Phase 27: Real Adaptive Hex Topology Controller
    // Snapshot of the current assignment state (for rollback on validation failure).
    struct TopoSnapshot {
        std::vector<int> particle_to_domain_snap;
        std::vector<std::vector<int>> domain_particle_indices_snap;
        std::vector<std::vector<int>> domain_bc_snap;
        int particles_total = 0;
    };

    // Save current particle→domain assignment and per-domain particle lists.
    TopoSnapshot save_topo_snapshot() const;

    // Restore a saved snapshot. Returns true if sizes are consistent.
    bool restore_topo_snapshot(const TopoSnapshot& snap);

    // Move particles from src_domain that are geometrically closest to tgt_domain
    // across the midplane between the two domain centroids.
    // Returns the number of particles moved. Modifies particle_to_domain and
    // domain.particle_indices directly; does NOT rebuild boundary_candidate_indices.
    int split_domain_toward(int src_domain_id, int tgt_domain_id,
                             const std::vector<Particle>& particles);

    // Move all particles from each domain in src_ids into dst_domain_id.
    // Returns total particles moved. Modifies particle_to_domain and
    // domain.particle_indices; does NOT rebuild boundary_candidate_indices.
    int merge_domains_to(int dst_domain_id, const std::vector<int>& src_ids);

    // Rebuild boundary_candidate_indices for the specified domain IDs.
    // Call after split_domain_toward / merge_domains_to to update boundary sets.
    void rebuild_after_topo_change(const std::vector<int>& affected_ids,
                                    const std::vector<Particle>& particles);

    // Validate that every particle appears in exactly one domain and
    // particle_to_domain is consistent with domain.particle_indices.
    // Returns true if valid (no particle lost or duplicated).
    bool validate_topo(const std::vector<Particle>& particles) const;

    // Phase 1 + 2 instrumentation: cumulative directional ghost exchange counters.
    // Counters accumulate across all steps and are never reset.
    struct DirGhostStats {
        // --- Phase 1: neighbor-slot and particle volume ---
        long long total_neighbor_checks   = 0; // all horizontal-neighbor slots evaluated
        long long total_neighbors_sent    = 0; // slots actually included in exchange
        long long total_neighbors_skipped = 0; // slots filtered out by directional logic
        long long total_particles_sent    = 0; // ghost particles successfully packed
        long long total_particles_skipped = 0; // ghost sends avoided (upper-bound estimate)
        // Per target-domain totals (indexed by domain_id, local rank only).
        std::vector<long long> packets_per_target;
        std::vector<long long> particles_per_target;

        // --- Phase 2: velocity-direction prediction validation ---
        long long p2_predicted_neighbors    = 0; // (particle,N) pairs where prediction=needed
        long long p2_actual_neighbors       = 0; // (particle,N) pairs where actual=needed
        long long p2_correct_predictions    = 0; // true positives  (pred=1 & actual=1)
        long long p2_false_positive_neighbors = 0; // pred=1 but actual=0
        long long p2_false_negative_neighbors = 0; // pred=0 but actual=1 — dangerous
        long long p2_total_pairs            = 0; // total (particle,N) pairs evaluated

        // --- Phase 3: conservative filtering ---
        bool      filter_enabled              = false; // filtering is active this run
        bool      filter_disabled_by_failure  = false; // runtime safety-disable triggered
        long long baseline_particle_neighbor_sends = 0; // (particle,target) pairs before filter
        long long filtered_particle_neighbor_sends = 0; // pairs actually sent
        long long skipped_by_filter           = 0; // pairs suppressed by predictor
        long long full_sync_steps             = 0; // steps where filter was bypassed
        long long safety_forced_sends         = 0; // sends forced by full-sync bypass
        long long missing_ghost_count         = 0; // predictor false negatives (missed ghosts)
        long long ownership_errors            = 0; // cumulative invalid/duplicate assignments

        // --- Phase 4: alignment-filtered predictor ---
        long long p4_predicted_neighbors      = 0; // (particle,N) pairs where Phase4 predicts needed
        long long p4_actual_neighbors         = 0; // (particle,N) pairs where actual=needed
        long long p4_correct_predictions      = 0; // true positives
        long long p4_false_positive_neighbors = 0; // pred=1 but actual=0
        long long p4_false_negative_neighbors = 0; // pred=0 but actual=1 — must stay 0
        long long p4_total_pairs              = 0; // total (particle,N) pairs evaluated
        // --- Phase 4 tuning breakdown ---
        long long p4_boundary_kept        = 0; // kept by boundary safety check
        long long p4_future_pos_kept      = 0; // kept by future-position check
        long long p4_alignment_skipped    = 0; // skipped by alignment filter
        long long p4_alignment_passthrough= 0; // fell through (alignment passed, Phase 2 said yes)
        // --- Phase 4 false-negative classification ---
        long long p4_fn_class_boundary    = 0; // is_within_boundary_margin(pos,nbr,bf) true
        long long p4_fn_class_future      = 0; // future trajectory enters target
        long long p4_fn_class_directional = 0; // domain-level exchange catch-all
        long long p4_fn_class_other       = 0;

        // --- Safety-forced-send per-reason breakdown (this task, Section 2) ---
        long long safety_near_boundary_margin      = 0;
        long long safety_future_position_uncertain = 0;
        long long safety_prediction_confidence_low = 0;
        long long safety_velocity_accel_uncertain  = 0;
        long long safety_recent_direction_change   = 0;
        long long safety_ownership_transition_risk = 0;
        long long safety_migration_pending         = 0;
        long long safety_stale_prediction_state    = 0;
        long long safety_cache_invalid             = 0;
        long long safety_periodic_safety_refresh   = 0;
        long long safety_dependency_phase_fallback = 0;
        long long safety_other                     = 0;

        // --- Ghost-safety improvement (confidence/hysteresis) + shadow validation ---
        long long safety_forced_avoided      = 0; // improved mode: forced sends actually skipped
        long long shadow_candidates          = 0;
        long long shadow_would_skip          = 0;
        long long shadow_correct_skips       = 0;
        long long shadow_false_negatives     = 0;
        bool      ghost_safety_fallback_triggered = false;

        // --- Independent oracle (Section 4) -- authoritative ---
        long long oracle_total_skips_evaluated  = 0;
        long long oracle_reference_required     = 0;
        long long oracle_reference_not_required = 0;
        long long oracle_false_negatives        = 0;
        long long oracle_true_skips             = 0;
        long long oracle_audit_rows_printed     = 0;
        long long oracle_audit_nonzero_needed   = 0;
        long long oracle_audit_nonzero_force    = 0;
        long long oracle_audit_stale_copy       = 0;
        long long oracle_audit_missing_copy     = 0;

        // --- Real MPI ghost-payload volume (cross-rank only) ---
        long long mpi_payload_bytes_sent = 0;
        long long mpi_messages_sent      = 0;

        // --- Receiver-side delivery/dedup (full run, cumulative) ---
        long long particles_received    = 0;
        long long duplicate_records      = 0;
    };
    DirGhostStats get_dir_ghost_stats() const;
    // Exact wire-format size of one serialized ghost particle record (GhostWireParticle in
    // domain_decomposition.cpp) — used by [GHOST_COMMUNICATION_VOLUME] for bytes_per_particle_record.
    static long long ghost_wire_particle_bytes();

private:
    bool last_rebalance_used_fallback_ = false;
    const Params& params;
    int num_theta_bands;
    int num_phi_sectors;
    int num_z_layers;
    double boundary_fraction;
    double prediction_margin_factor;
    int predictive_lookahead_steps;
    double predictive_boundary_fraction;
    int predictive_migration_lookahead_steps;
    double migration_prediction_margin_factor;
    double migration_prediction_boundary_fraction;
    int num_regions;
    double theta_band_width;
    double phi_sector_width;
    double hex_cell_size;
    int hex_q_origin;
    int hex_r_origin;

    std::vector<Subdomain> domains;
    std::vector<int> domain_to_region;
    std::vector<int> domain_to_rank;
    std::vector<GhostPacket> outbound_ghost_packets;
    std::vector<GhostPacket> predictive_outbound_ghost_packets;
    std::vector<PredictedMigrationPacket> predicted_migration_packets;
    std::vector<PredictedMigration> predicted_migrations;
    std::vector<int> particle_to_domain;
    DomainDiagnostics diagnostics;
    int mpi_rank;
    int mpi_world_size;
    int ghost_exchange_step_counter = 0;
    int directional_full_sync_interval_steps = 5;
    double directional_velocity_epsilon = 1.0e-6;
    bool directional_mode_active_this_step = false;
    int baseline_horizontal_messages_full = 0;
    int active_horizontal_messages = 0;
    std::vector<std::vector<int>> directional_exchange_targets;

    // Ghost snapshot for speculative force prediction
    std::vector<std::vector<GhostParticle>> ghost_snapshot_;
    bool ghost_snapshot_valid_ = false;

    // Phase 1 directional ghost instrumentation: cumulative across all steps.
    long long dir_cum_neighbor_checks_    = 0;
    long long dir_cum_neighbors_sent_     = 0;
    long long dir_cum_neighbors_skipped_  = 0;
    long long dir_cum_particles_sent_     = 0;
    long long dir_cum_particles_skipped_  = 0;
    std::vector<long long> dir_packets_per_target_;
    std::vector<long long> dir_particles_per_target_;

    // Phase 2 prediction validation: cumulative across all steps.
    long long dir_p2_predicted_neighbors_    = 0;
    long long dir_p2_actual_neighbors_       = 0;
    long long dir_p2_correct_predictions_    = 0;
    long long dir_p2_false_positives_        = 0;
    long long dir_p2_false_negatives_        = 0;
    long long dir_p2_total_pairs_            = 0;

    // Phase 3 conservative filtering: cumulative across all steps.
    bool      dir_p3_filter_disabled_        = false; // set on first detected miss
    long long dir_p3_baseline_sends_         = 0; // (particle,target) pairs before filter
    long long dir_p3_filtered_sends_         = 0; // pairs actually sent after filter
    long long dir_p3_skipped_               = 0; // pairs suppressed by predictor
    long long dir_p3_full_sync_steps_       = 0; // steps where Phase 3 filter bypassed
    long long dir_p3_safety_forced_sends_   = 0; // sends during full-sync predictor would skip
    long long dir_p3_missing_ghost_count_   = 0; // false negatives during filtered steps
    long long dir_p3_ownership_errors_      = 0; // cumulative rebuild invalid+duplicate count

    // Ghost-safety-forced-send improvement: per-reason breakdown (see report Section 2).
    // Root-cause audit (this task) proved that in the current codebase there is exactly
    // ONE mechanism that produces a safety-forced send: the periodic full-sync bypass
    // (see pack_outbound_ghosts, "else if (filtering_active && is_full_sync)"). The other
    // 11 buckets are retained for forward compatibility (e.g. if a future phase adds a
    // genuinely distinct forced-send mechanism, or RuntimeAIManager later exposes a
    // parameter that creates one) but are never incremented today — this is a proven
    // absence, not an unclassified "other".
    long long safety_reason_near_boundary_margin_        = 0;
    long long safety_reason_future_position_uncertain_   = 0;
    long long safety_reason_prediction_confidence_low_   = 0;
    long long safety_reason_velocity_accel_uncertain_    = 0;
    long long safety_reason_recent_direction_change_     = 0;
    long long safety_reason_ownership_transition_risk_   = 0;
    long long safety_reason_migration_pending_           = 0;
    long long safety_reason_stale_prediction_state_      = 0;
    long long safety_reason_cache_invalid_               = 0;
    long long safety_reason_periodic_safety_refresh_     = 0;
    long long safety_reason_dependency_phase_fallback_   = 0;
    long long safety_reason_other_                       = 0;

    // Ghost-safety improvement: per-direction (source_domain,target_domain) confidence
    // state used by the confidence-based / temporal-hysteresis full-sync-skip rule.
    // Keyed by (source_domain_id << 32) | target_domain_id.
    std::unordered_map<long long, long long> dir_safety_consecutive_safe_;
    bool ghost_safety_fallback_triggered_ = false; // same-run automatic revert to legacy

    long long dir_p3_safety_forced_avoided_     = 0; // improved mode: forced sends actually skipped
    long long dir_p3_shadow_candidates_         = 0; // full-sync skip-candidates evaluated
    long long dir_p3_shadow_would_skip_         = 0; // candidates the improved rule would skip
    long long dir_p3_shadow_correct_skips_      = 0; // would-skip candidates confirmed safe (OLD tautological oracle)
    long long dir_p3_shadow_false_negatives_    = 0; // would-skip candidates NOT safe (OLD tautological oracle)

    // Independent oracle (Section 4) -- authoritative false-negative count.
    long long dir_oracle_total_skips_evaluated_ = 0;
    long long dir_oracle_reference_required_    = 0; // oracle says ghost genuinely needed
    long long dir_oracle_reference_not_required_= 0; // oracle agrees skip is safe
    long long dir_oracle_false_negatives_       = 0; // oracle disagreed with the skip (authoritative)
    long long dir_oracle_true_skips_            = 0; // oracle confirmed the skip (authoritative)
    long long dir_oracle_audit_rows_printed_    = 0; // [SKIPPED_PAIR_ROW] lines emitted (capped)
    long long dir_oracle_audit_nonzero_needed_  = 0;
    long long dir_oracle_audit_nonzero_force_   = 0;
    long long dir_oracle_audit_stale_copy_      = 0;
    long long dir_oracle_audit_missing_copy_    = 0;

    // Cumulative real MPI ghost-payload volume (cross-rank only; local-rank deliveries
    // never touch the network and are intentionally excluded — see [GHOST_COMMUNICATION_VOLUME]).
    long long dir_cum_mpi_payload_bytes_sent_ = 0;
    long long dir_cum_mpi_messages_sent_      = 0;

    // Cumulative receiver-side particle-record delivery/dedup counts (full run, never
    // reset — unlike DomainDiagnostics::total_ghost_particles_received/ghost_duplicates_avoided,
    // which are reset every step by reset_ghost_exchange_state()).
    long long dir_cum_particles_received_ = 0;
    long long dir_cum_duplicate_records_  = 0;

    // Migration pipeline profiling (this task).
    double last_rebuild_ghost_invalidation_s_ = 0.0;
    double last_rebuild_total_s_              = 0.0;
    std::vector<int> potential_migration_peer_ranks_;
    void recompute_potential_migration_peer_ranks();
public:
    // Ghost-exchange communication improvement (this task): reuses
    // potential_migration_peer_ranks_ (see get_potential_migration_peer_ranks()) for
    // ghost-packet peer discovery, since ghost targets are always exactly
    // neighbor_domain_ids by construction -- an exact match, not merely a safe
    // superset. Same-run automatic fallback to legacy on any unexpected violation.
    bool ghost_comm_fallback_triggered_ = false;

    // Task 5: pure MPI_Sendrecv blocking time inside finalize_ghost_exchange()'s
    // exchange_and_deliver() lambda (the size-exchange + payload-exchange calls),
    // isolated from local packing/serialization/delivery compute. This is the
    // ACTIVE ghost-exchange path under the full AI phase stack (Phase 35's
    // non-blocking overlap path is dynamically disabled by the AI manager's
    // runtime feature-flag control in that configuration -- see Task 5 report).
    // Read-only additive measurement; does not affect ghost-exchange behavior.
    double ghost_blocking_mpi_wait_time_s_ = 0.0;
private:

    // Phase 4 alignment-filtered predictor: cumulative across all steps.
    long long dir_p4_predicted_neighbors_   = 0;
    long long dir_p4_actual_neighbors_      = 0;
    long long dir_p4_correct_predictions_   = 0;
    long long dir_p4_false_positives_       = 0;
    long long dir_p4_false_negatives_       = 0;
    long long dir_p4_total_pairs_           = 0;

    // Phase 4 tuning breakdown: why each validation-loop call kept or skipped.
    long long dir_p4_tune_boundary_kept_        = 0; // boundary safety check kept
    long long dir_p4_tune_future_kept_          = 0; // future-position check kept
    long long dir_p4_tune_alignment_skipped_    = 0; // alignment < threshold → skipped
    long long dir_p4_tune_alignment_passthrough_= 0; // alignment passed → Phase 2 decided (true)

    // Phase 4 false-negative diagnostics — classification of why actual_needed=true
    // when Phase 4 predicted not-needed.
    long long dir_p4_fn_diag_printed_     = 0; // how many detail records rank-0 has printed
    long long dir_p4_fn_class_boundary_   = 0; // is_within_boundary_margin(pos,nbr,bf) true
    long long dir_p4_fn_class_future_     = 0; // future trajectory enters target
    long long dir_p4_fn_class_directional_= 0; // exchange includes nbr for domain-level reasons
    long long dir_p4_fn_class_other_      = 0; // none of the above

    // Phase 8: per-domain effective ghost-zone fractions (indexed by domain_id).
    // Populated by init_p8_domain_fractions(); used inside pack_outbound_ghosts().
    std::vector<double> p8_domain_fractions_;
    long long           p8_ghosts_skipped_ = 0;  // cumulative ghost sends suppressed by Phase 8

    // Phase 35: non-blocking ghost exchange state
    struct P35PeerInfo {
        int  peer_rank  = -1;
        bool sends      = false;
        bool recvs      = false;
        int  send_size  = 0;
        int  recv_size  = 0;
        int  base_tag   = 2100;
        std::vector<char> send_buf;
        std::vector<char> recv_buf;
        int  send_req_idx = -1;  // index in p35_requests_ (-1 = no send request)
        int  recv_req_idx = -1;  // index in p35_requests_ (-1 = no recv request)
    };
    std::vector<P35PeerInfo>  p35_peers_;
    std::vector<MPI_Request>  p35_requests_;
    bool                       p35_exchange_pending_ = false;
    double                     p35_last_wait_s_      = 0.0;

    static double normalize_phi(double phi);
    static double clamp(double value, double min_value, double max_value);

    void initialize_domains();
    void initialize_neighbors();
    void initialize_regions();
    void reset_domains();
    void reset_ghost_exchange_state();
    void reset_migration_prediction_state();
    bool is_within_boundary_margin(const Vec3& pos, int domain_id, double margin_fraction) const;
    // p4_reason (when non-null): 1=boundary kept, 2=future pos kept, 3=alignment skip, 4=alignment passthrough
    bool predict_ghost_needed(const Particle& particle, int source_domain_id,
                              int target_domain_id, int* p4_reason = nullptr) const;
    // Ground-truth oracle reused for ghost-safety shadow validation (Section 8): identical
    // proximity + unperturbed swept-path formula already used as Phase 2's independent
    // reference elsewhere in this file (no alignment gating).
    bool ghost_safety_ground_truth_needed(const Particle& particle, int target_domain_id) const;
    // Independent, non-tautological correctness oracle (see ghost_oracle_final_report.txt
    // Section 4/9). Deliberately does NOT call predict_ghost_needed(),
    // is_within_boundary_margin(), ghost_safety_ground_truth_needed(), or any
    // margin-fraction/alignment/confidence/hysteresis state. Uses only the particle's
    // exact current position, the actual physical force-interaction cutoff
    // (interaction_radius, i.e. params.rc), and the target domain's exact geometric
    // angular rectangle (theta_band_width/phi_sector_width * (q,r) -- the same raw
    // geometry constants the domain grid itself is built from, not a decision heuristic).
    bool ghost_independent_oracle_needed(const Particle& particle, int target_domain_id,
                                          double interaction_radius) const;
    bool is_predictive_zone_candidate(const Vec3& pos, int domain_id) const;
    bool is_migration_prediction_zone_candidate(const Vec3& pos, int domain_id) const;

    int theta_band_from_angle(double theta) const;
    int phi_sector_from_angle(double phi) const;
    void axial_from_position(const Vec3& pos, double& q, double& r) const;
    void round_axial(double q, double r, int& rounded_q, int& rounded_r) const;
    Vec3 axial_cell_center(int q, int r, int z_layer) const;
    int make_domain_id(int theta_band, int phi_sector) const;
    int make_domain_id(int theta_band, int phi_sector, int z_layer) const;
    void domain_id_to_indices(int domain_id, int& theta_band, int& phi_sector) const;
    void domain_id_to_indices(int domain_id, int& theta_band, int& phi_sector, int& z_layer) const;
    GhostPacket* find_outbound_packet(std::vector<GhostPacket>& packets,
        int source_domain_id,
        int target_domain_id,
        bool is_predictive_packet);
    void update_directional_exchange_targets(const std::vector<Particle>& particles);
    const std::vector<int>& get_exchange_targets(int source_domain_id, const Vec3& pos) const;
    std::vector<int> get_predicted_exchange_targets(int source_domain_id, const Particle& particle) const;
    PredictedMigrationPacket* find_predicted_migration_packet(int source_domain_id, int target_domain_id);
    std::vector<int> get_predicted_migration_targets(int source_domain_id, const Particle& particle) const;
};

#endif