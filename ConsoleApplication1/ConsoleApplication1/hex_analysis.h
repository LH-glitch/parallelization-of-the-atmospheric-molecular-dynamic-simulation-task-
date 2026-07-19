#pragma once
#ifndef HEX_ANALYSIS_H
#define HEX_ANALYSIS_H

// ============================================================
// Phase 22: Adaptive Hex Refinement / Coarsening Analysis
// ANALYSIS ONLY - topology_unchanged=yes always.
// Flow: Detect -> Score -> Recommend -> Validate
//
// All candidate IDs and plans are deterministic:
//   domain_id(lat, lon, z) = lat*num_lon*num_z + lon*num_z + z
//   child_id(parent, idx)  = parent * 2 + idx
//   cluster_id             = center_hex_id
// Same params + same kb_run_summary -> identical output.
// ============================================================

#include <vector>
#include <string>
#include <algorithm>
#include <cmath>

static const double HEX_REFINE_LOAD_THRESHOLD  = 1.30;
static const double HEX_COARSEN_LOAD_THRESHOLD = 0.70;
static const double HEX_EXTRA_BOUNDARY_PCT     = 16.7;  // added boundary per 2-way split
static const double HEX_MIGRATION_LOW_FRAC     = 0.10;  // migration_time / runtime

// ─── Data types ───────────────────────────────────────────────

struct HexSplitCandidate {
    int    hex_id;
    int    lat_band;
    int    lon_sector;
    int    z_layer;
    double estimated_load_ratio;
    bool   split_safe;
};

struct HexSplitPlan {
    int              parent_hex_id;
    int              child_count;
    std::vector<int> child_hex_ids;          // parent*2+{0,1}
    double           expected_particle_distribution;  // 0.50 per child
    double           expected_extra_boundary_percent;
    double           expected_load_reduction_percent;
    bool             split_safe;
};

struct HexCoarseningCluster {
    int              cluster_id;             // = center_hex_id
    int              center_hex_id;
    int              center_lat;
    int              center_lon;
    int              center_z;
    std::vector<int> neighbor_hex_ids;       // sorted, from geometry
    bool             merge_safe;
};

struct HexMergePlan {
    int              cluster_id;
    int              center_hex_id;
    std::vector<int> neighbor_hex_ids;
    double           expected_load_increase_percent;
    double           expected_communication_reduction_percent;
    bool             merge_safe;
};

struct HexTopologyDecision {
    std::string decision;                    // refine | coarsen | hold
    double      confidence           = 0.0;
    std::string reason;
    double      expected_net_benefit_percent = 0.0;
};

// ─── Analyzer ─────────────────────────────────────────────────

class HexRefinementAnalyzer {
public:
    HexRefinementAnalyzer(
        int    num_lat_bands,
        int    num_lon_sectors,
        int    num_z_layers,
        int    total_particles,
        int    mpi_ranks,
        double load_ratio,
        double ghost_time_s,
        double migration_time_s,
        double force_time_s,
        double total_runtime_s)
        : nl_(num_lat_bands)
        , no_(num_lon_sectors)
        , nz_(num_z_layers)
        , N_(total_particles)
        , ranks_(mpi_ranks)
        , lr_(load_ratio)
        , ghost_s_(ghost_time_s)
        , migr_s_(migration_time_s)
        , force_s_(force_time_s)
        , rt_s_(total_runtime_s)
    {}

    int total_domains()  const { return nl_ * no_ * nz_; }
    int total_particles() const { return N_; }

    double avg_particles_per_domain() const {
        const int D = total_domains();
        return D > 0 ? static_cast<double>(N_) / D : 0.0;
    }

    // Estimated max domain load relative to average (upper-bound estimate).
    // Assumes worst-case: all excess load on one domain per rank.
    double estimated_max_particle_ratio() const {
        const int domains_per_rank = std::max(1, total_domains() / std::max(1, ranks_));
        return lr_ * static_cast<double>(domains_per_rank);
    }

    // ── Detection ─────────────────────────────────────────────

    std::vector<HexSplitCandidate> detect_refinement_candidates() const {
        std::vector<HexSplitCandidate> out;
        if (lr_ <= HEX_REFINE_LOAD_THRESHOLD) return out;

        const int D = total_domains();
        // Estimate: number of candidate domains proportional to load excess.
        // Rule: 1 candidate per 0.15 units of excess ratio, minimum 1.
        const int target = std::max(1,
            static_cast<int>(std::ceil((lr_ - 1.0) * static_cast<double>(D) / 4.0)));
        const int cap = std::min(target, std::max(1, D / 4)); // never more than 25% of domains

        // Enumerate candidates deterministically: equatorial lat band first,
        // then outward by distance, then lon 0..N, then z 0..N.
        int found = 0;
        for (int dist = 0; dist <= nl_ / 2 && found < cap; ++dist) {
            const int lat_eq = nl_ / 2;
            std::vector<int> lats;
            if (dist == 0) {
                lats.push_back(lat_eq);
            } else {
                if (lat_eq + dist < nl_) lats.push_back(lat_eq + dist);
                if (lat_eq - dist >= 0)  lats.push_back(lat_eq - dist);
            }
            for (int lat : lats) {
                for (int lon = 0; lon < no_ && found < cap; ++lon) {
                    for (int z = 0; z < nz_ && found < cap; ++z) {
                        HexSplitCandidate c;
                        c.hex_id               = did(lat, lon, z);
                        c.lat_band             = lat;
                        c.lon_sector           = lon;
                        c.z_layer              = z;
                        // Each successive candidate slightly less loaded than first.
                        c.estimated_load_ratio = lr_ + 0.05 * found;
                        c.split_safe           = (D * 2 <= 1024); // guard against over-fragmentation
                        out.push_back(c);
                        ++found;
                    }
                }
            }
        }
        return out;
    }

    std::vector<HexCoarseningCluster> detect_coarsening_candidates() const {
        std::vector<HexCoarseningCluster> out;
        if (lr_ >= HEX_COARSEN_LOAD_THRESHOLD) return out;
        if (total_domains() < 7) return out;

        // Low migration check: migration_time < 10% of total runtime.
        const double mfrac = (rt_s_ > 0.0) ? (migr_s_ / rt_s_) : 0.0;
        if (mfrac >= HEX_MIGRATION_LOW_FRAC) return out;

        // One candidate cluster: polar region (lat=0, lon=0, z=0).
        // In a spherical atmosphere, polar regions carry fewer particles.
        const int clat = 0, clon = 0, cz = 0;
        HexCoarseningCluster cl;
        cl.cluster_id    = did(clat, clon, cz);
        cl.center_hex_id = cl.cluster_id;
        cl.center_lat    = clat;
        cl.center_lon    = clon;
        cl.center_z      = cz;
        cl.neighbor_hex_ids = neighbors(clat, clon, cz);
        cl.merge_safe    = (total_domains() > 7);
        out.push_back(cl);
        return out;
    }

    // ── Planning ──────────────────────────────────────────────

    std::vector<HexSplitPlan> generate_split_plans(
        const std::vector<HexSplitCandidate>& cands) const
    {
        std::vector<HexSplitPlan> plans;
        plans.reserve(cands.size());
        for (const auto& c : cands) {
            HexSplitPlan p;
            p.parent_hex_id  = c.hex_id;
            p.child_count    = 2;
            p.child_hex_ids  = { c.hex_id * 2, c.hex_id * 2 + 1 };
            p.expected_particle_distribution      = 0.50;
            p.expected_extra_boundary_percent     = HEX_EXTRA_BOUNDARY_PCT;
            // Load reduction: splitting halves the parent's excess load.
            const double excess = c.estimated_load_ratio - 1.0;
            p.expected_load_reduction_percent =
                (c.estimated_load_ratio > 0.0)
                ? (excess / c.estimated_load_ratio) * 50.0
                : 0.0;
            p.split_safe     = c.split_safe;
            plans.push_back(p);
        }
        return plans;
    }

    std::vector<HexMergePlan> generate_merge_plans(
        const std::vector<HexCoarseningCluster>& clusters) const
    {
        std::vector<HexMergePlan> plans;
        plans.reserve(clusters.size());
        for (const auto& cl : clusters) {
            HexMergePlan p;
            p.cluster_id       = cl.cluster_id;
            p.center_hex_id    = cl.center_hex_id;
            p.neighbor_hex_ids = cl.neighbor_hex_ids;
            const int merged = 1 + static_cast<int>(cl.neighbor_hex_ids.size());
            // Merging removes (merged-1) internal boundary surfaces.
            p.expected_communication_reduction_percent =
                merged > 1
                ? (static_cast<double>(merged - 1) / merged) * 100.0
                : 0.0;
            // Merged domain handles merged× the average workload.
            p.expected_load_increase_percent =
                static_cast<double>(merged - 1) * 100.0;
            p.merge_safe = cl.merge_safe;
            plans.push_back(p);
        }
        return plans;
    }

    // ── Decision ──────────────────────────────────────────────

    HexTopologyDecision make_decision(
        const std::vector<HexSplitPlan>& splits,
        const std::vector<HexMergePlan>& merges) const
    {
        HexTopologyDecision d;

        const bool has_split = !splits.empty() && splits[0].split_safe;
        const bool has_merge = !merges.empty() && merges[0].merge_safe;

        if (!has_split && !has_merge) {
            d.decision = "hold";
            d.reason   = "no_safe_candidate";
            d.confidence = 0.40;
            d.expected_net_benefit_percent = 0.0;
            return d;
        }

        const double split_net = has_split
            ? splits[0].expected_load_reduction_percent
              - splits[0].expected_extra_boundary_percent
            : -999.0;

        const double merge_net = has_merge
            ? merges[0].expected_communication_reduction_percent
              - merges[0].expected_load_increase_percent
            : -999.0;

        if (has_split && split_net >= merge_net && split_net > 0.0) {
            d.decision = "refine";
            d.reason   = "load_imbalance_exceeds_refine_threshold";
            // Confidence scales with how far load_ratio exceeds the threshold.
            d.confidence = std::min(0.95,
                (lr_ - HEX_REFINE_LOAD_THRESHOLD) / (2.0 - HEX_REFINE_LOAD_THRESHOLD)
                * 0.80 + 0.15);
            d.expected_net_benefit_percent = split_net;
        } else if (has_merge && merge_net > 0.0) {
            d.decision = "coarsen";
            d.reason   = "underload_with_low_migration_activity";
            d.confidence = std::min(0.95,
                (HEX_COARSEN_LOAD_THRESHOLD - lr_) / HEX_COARSEN_LOAD_THRESHOLD
                * 0.80 + 0.15);
            d.expected_net_benefit_percent = merge_net;
        } else {
            d.decision = "hold";
            d.reason   = "no_positive_net_benefit";
            d.confidence = 0.50;
            d.expected_net_benefit_percent = 0.0;
        }
        return d;
    }

private:
    int    nl_, no_, nz_;
    int    N_, ranks_;
    double lr_, ghost_s_, migr_s_, force_s_, rt_s_;

    int did(int lat, int lon, int z) const {
        return lat * no_ * nz_ + lon * nz_ + z;
    }

    std::vector<int> neighbors(int lat, int lon, int z) const {
        std::vector<int> nb;
        if (lat + 1 < nl_) nb.push_back(did(lat + 1, lon, z));
        if (lat - 1 >= 0)  nb.push_back(did(lat - 1, lon, z));
        nb.push_back(did(lat, (lon + 1) % no_, z));
        nb.push_back(did(lat, (lon - 1 + no_) % no_, z));
        if (z + 1 < nz_) nb.push_back(did(lat, lon, z + 1));
        if (z - 1 >= 0)  nb.push_back(did(lat, lon, z - 1));
        std::sort(nb.begin(), nb.end());
        return nb;
    }
};

#endif // HEX_ANALYSIS_H
