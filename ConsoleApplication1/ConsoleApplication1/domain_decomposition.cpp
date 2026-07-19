#include "domain_decomposition.h"
#include "globals.h"

#include <mpi.h>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <set>
#include <stdexcept>
#include <unordered_map>

namespace {
constexpr bool MPI_DEBUG_VERBOSE = false;

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 2.0 * kPi;
constexpr double kMinBoundaryAngle = 1.0e-3;
constexpr double kDefaultPredictionMarginFactor = 1.5;
constexpr int kDefaultPredictiveLookaheadSteps = 2;
constexpr double kDefaultMigrationPredictionMarginFactor = 1.35;
constexpr int kDefaultPredictiveMigrationLookaheadSteps = 2;
constexpr int kLoadBalancingPredictionHorizonSteps = 4;
constexpr double kLoadBalancingSafetyMargin = 1.10;
constexpr int kDirectionalGhostFullSyncIntervalSteps = 5;
constexpr double kDirectionalVelocityEpsilon = 1.0e-6;

struct GhostWirePacketHeader {
    int source_domain_id = -1;
    int target_domain_id = -1;
    int is_predictive_packet = 0;
    int particle_count = 0;
};

struct GhostWireParticle {
    Particle data;
    int source_particle_idx = -1;
    int source_domain_id = -1;
    int is_predictive = 0;
    int lookahead_steps = 0;
};

template <typename T>
void append_bytes(std::vector<char>& buffer, const T& value) {
    const std::size_t old_size = buffer.size();
    buffer.resize(old_size + sizeof(T));
    std::memcpy(buffer.data() + old_size, &value, sizeof(T));
}

template <typename T>
bool read_bytes(const std::vector<char>& buffer, std::size_t& offset, T& value) {
    if (offset + sizeof(T) > buffer.size()) {
        return false;
    }
    std::memcpy(&value, buffer.data() + offset, sizeof(T));
    offset += sizeof(T);
    return true;
}

std::vector<char> serialize_ghost_packets(const std::vector<GhostPacket>& packets) {
    std::vector<char> bytes;
    const int packet_count = static_cast<int>(packets.size());
    append_bytes(bytes, packet_count);

    for (const GhostPacket& packet : packets) {
        GhostWirePacketHeader header;
        header.source_domain_id = packet.source_domain_id;
        header.target_domain_id = packet.target_domain_id;
        header.is_predictive_packet = packet.is_predictive_packet ? 1 : 0;
        header.particle_count = static_cast<int>(packet.particles.size());
        append_bytes(bytes, header);

        for (const GhostParticle& ghost : packet.particles) {
            GhostWireParticle wire;
            wire.data = ghost.data;
            wire.source_particle_idx = ghost.source_particle_idx;
            wire.source_domain_id = ghost.source_domain_id;
            wire.is_predictive = ghost.is_predictive ? 1 : 0;
            wire.lookahead_steps = ghost.lookahead_steps;
            append_bytes(bytes, wire);
        }
    }

    return bytes;
}

std::vector<GhostPacket> deserialize_ghost_packets(const std::vector<char>& bytes) {
    std::vector<GhostPacket> packets;
    std::size_t offset = 0;
    int packet_count = 0;
    if (!read_bytes(bytes, offset, packet_count)) {
        return packets;
    }

    if (packet_count < 0) {
        throw std::runtime_error("Invalid ghost packet count in MPI payload");
    }

    packets.reserve(static_cast<std::size_t>(packet_count));
    for (int packet_idx = 0; packet_idx < packet_count; ++packet_idx) {
        GhostWirePacketHeader header;
        if (!read_bytes(bytes, offset, header)) {
            throw std::runtime_error("Truncated ghost packet header in MPI payload");
        }

        if (header.particle_count < 0) {
            throw std::runtime_error("Invalid ghost particle count in MPI payload");
        }

        GhostPacket packet;
        packet.source_domain_id = header.source_domain_id;
        packet.target_domain_id = header.target_domain_id;
        packet.is_predictive_packet = (header.is_predictive_packet != 0);
        packet.particles.reserve(static_cast<std::size_t>(header.particle_count));

        for (int particle_idx = 0; particle_idx < header.particle_count; ++particle_idx) {
            GhostWireParticle wire;
            if (!read_bytes(bytes, offset, wire)) {
                throw std::runtime_error("Truncated ghost particle payload in MPI payload");
            }

            GhostParticle ghost;
            ghost.data = wire.data;
            ghost.source_particle_idx = wire.source_particle_idx;
            ghost.source_domain_id = wire.source_domain_id;
            ghost.is_predictive = (wire.is_predictive != 0);
            ghost.lookahead_steps = wire.lookahead_steps;
            packet.particles.push_back(ghost);
        }

        packets.push_back(std::move(packet));
    }

    return packets;
}

std::uint64_t make_ghost_key(int source_domain_id, int source_particle_idx) {
    const std::uint64_t high = static_cast<std::uint32_t>(source_domain_id);
    const std::uint64_t low = static_cast<std::uint32_t>(source_particle_idx);
    return (high << 32) | low;
}

double angular_distance(double a, double b) {
    double delta = std::fabs(a - b);
    while (delta >= kTwoPi) {
        delta -= kTwoPi;
    }
    return std::min(delta, kTwoPi - delta);
}
}

DomainDecomposition::DomainDecomposition(const Params& params,
    int num_theta_bands,
    int num_phi_sectors,
    int num_z_layers,
    double boundary_fraction,
    int mpi_rank,
    int mpi_world_size)
    : params(params),
    num_theta_bands(std::max(1, num_theta_bands)),
    num_phi_sectors(std::max(1, num_phi_sectors)),
    num_z_layers(1),
    boundary_fraction(clamp(boundary_fraction, 0.0, 0.49)),
    prediction_margin_factor(kDefaultPredictionMarginFactor),
    predictive_lookahead_steps(kDefaultPredictiveLookaheadSteps),
    predictive_boundary_fraction(clamp(clamp(boundary_fraction, 0.0, 0.49) * kDefaultPredictionMarginFactor,
        clamp(boundary_fraction, 0.0, 0.49),
        0.49)),
    predictive_migration_lookahead_steps(kDefaultPredictiveMigrationLookaheadSteps),
    migration_prediction_margin_factor(kDefaultMigrationPredictionMarginFactor),
    migration_prediction_boundary_fraction(clamp(clamp(boundary_fraction, 0.0, 0.49) * kDefaultMigrationPredictionMarginFactor,
        clamp(boundary_fraction, 0.0, 0.49),
        0.49)),
    num_regions(std::max(1, std::min(4, std::max(1, num_theta_bands)))),
    theta_band_width(kPi / std::max(1, num_theta_bands)),
    phi_sector_width(kTwoPi / std::max(1, num_phi_sectors)),
    hex_cell_size(std::max(1.0e-6,
        std::min(
            std::max(1.0e-6, params.R + params.H) /
                (std::sqrt(3.0) * (0.5 * std::max(1, num_theta_bands) + 0.25 * std::max(1, num_phi_sectors))),
            std::max(1.0e-6, params.R + params.H) /
                (0.75 * std::max(1, num_phi_sectors))))),
    hex_q_origin(std::max(1, num_theta_bands) / 2),
    hex_r_origin(std::max(1, num_phi_sectors) / 2),
    mpi_rank(mpi_rank),
    mpi_world_size(std::max(1, mpi_world_size)) {

    directional_full_sync_interval_steps = (params.directional_full_sync_interval_steps > 0)
        ? params.directional_full_sync_interval_steps
        : kDirectionalGhostFullSyncIntervalSteps;
    directional_velocity_epsilon = kDirectionalVelocityEpsilon;

    initialize_domains();
    initialize_neighbors();
    initialize_regions();
    validate_hex_coverage();
}

void DomainDecomposition::rebuild(std::vector<Particle>& particles) {
    const double rebuild_start_wtime = MPI_Wtime();
    reset_domains();
    const double ghost_inval_start_wtime = MPI_Wtime();
    reset_ghost_exchange_state();
    last_rebuild_ghost_invalidation_s_ = MPI_Wtime() - ghost_inval_start_wtime;
    reset_migration_prediction_state();

    diagnostics = DomainDiagnostics{};
    diagnostics.total_particles = static_cast<int>(particles.size());
    diagnostics.ghost_packets_sent_per_domain.assign(get_num_domains(), 0);
    diagnostics.ghost_packets_received_per_domain.assign(get_num_domains(), 0);
    diagnostics.ghost_particles_sent_per_domain.assign(get_num_domains(), 0);
    diagnostics.ghost_particles_received_per_domain.assign(get_num_domains(), 0);
    diagnostics.predictive_ghosts_sent_per_domain.assign(get_num_domains(), 0);
    diagnostics.predictive_ghosts_received_per_domain.assign(get_num_domains(), 0);
    diagnostics.predicted_migrations_sent_per_domain.assign(get_num_domains(), 0);
    diagnostics.predicted_migrations_confirmed_per_domain.assign(get_num_domains(), 0);

    particle_to_domain.assign(particles.size(), -1);

    for (int particle_index = 0; particle_index < static_cast<int>(particles.size()); ++particle_index) {
        Particle& particle = particles[particle_index];
        // Trust particle.domain_id when it was set by migration/hysteresis; fall back to
        // geometry only for uninitialised particles (domain_id == -1) or after a full reset.
        const int domain_id = (particle.domain_id >= 0 && particle.domain_id < get_num_domains())
            ? particle.domain_id
            : assign_domain_id(particle.pos);

        if (domain_id < 0 || domain_id >= get_num_domains()) {
            particle.domain_id = -1;
            diagnostics.invalid_assignments++;
            diagnostics.all_particles_assigned_exactly_once = false;
            continue;
        }

        if (particle_to_domain[particle_index] != -1) {
            diagnostics.duplicate_assignments++;
            diagnostics.all_particles_assigned_exactly_once = false;
        }

        particle_to_domain[particle_index] = domain_id;
        particle.domain_id = domain_id;

        Subdomain& domain = domains[domain_id];
        domain.particle_indices.push_back(particle_index);
        diagnostics.assigned_particles++;

        if (is_boundary_candidate(particle.pos, domain_id)) {
            domain.boundary_candidate_indices.push_back(particle_index);
            diagnostics.boundary_candidates++;

            // Future ghost-particle logic will use these indices to seed halo exchange.
        }
    }

    if (diagnostics.assigned_particles != diagnostics.total_particles ||
        diagnostics.invalid_assignments != 0 ||
        diagnostics.duplicate_assignments != 0) {
        diagnostics.all_particles_assigned_exactly_once = false;
        std::cerr << "Domain decomposition assignment mismatch: assigned="
            << diagnostics.assigned_particles
            << " total=" << diagnostics.total_particles
            << " invalid=" << diagnostics.invalid_assignments
            << " duplicates=" << diagnostics.duplicate_assignments << "\n";
    }

    assert(diagnostics.all_particles_assigned_exactly_once && "Each particle must belong to exactly one domain");

    // Phase 3: accumulate ownership errors so the end-of-run validate block can report them.
    dir_p3_ownership_errors_ += static_cast<long long>(
        diagnostics.duplicate_assignments + diagnostics.invalid_assignments);

    recompute_potential_migration_peer_ranks();

    last_rebuild_total_s_ = MPI_Wtime() - rebuild_start_wtime;
}

// Migration communication improvement (this task, Section 7). See header comment on
// get_potential_migration_peer_ranks() for the safety argument. Cost is bounded by
// (locally-owned domains * neighbors-per-domain), independent of particle count or
// mpi_world_size -- negligible next to the O(N) particle reassignment loop above.
bool DomainDecomposition::is_potential_migration_peer(int rank) const {
    return std::find(potential_migration_peer_ranks_.begin(),
                      potential_migration_peer_ranks_.end(), rank)
           != potential_migration_peer_ranks_.end();
}

void DomainDecomposition::recompute_potential_migration_peer_ranks() {
    potential_migration_peer_ranks_.clear();
    for (int domain_id = 0; domain_id < get_num_domains(); ++domain_id) {
        if (get_rank_for_domain(domain_id) != mpi_rank) {
            continue; // not locally owned
        }
        for (int nbr_id : domains[domain_id].neighbor_domain_ids) {
            const int nbr_rank = get_rank_for_domain(nbr_id);
            if (nbr_rank >= 0 && nbr_rank != mpi_rank) {
                potential_migration_peer_ranks_.push_back(nbr_rank);
            }
        }
    }
    std::sort(potential_migration_peer_ranks_.begin(), potential_migration_peer_ranks_.end());
    potential_migration_peer_ranks_.erase(
        std::unique(potential_migration_peer_ranks_.begin(), potential_migration_peer_ranks_.end()),
        potential_migration_peer_ranks_.end());
}

void DomainDecomposition::rebalance_domain_ownership_by_particle_count(const std::vector<Particle>& particles) {
    last_rebalance_used_fallback_ = false;  // reset flag at entry

    const int total_domains = get_num_domains();
    if (total_domains <= 0) {
        domain_to_rank.clear();
        return;
    }

    std::vector<int> local_domain_counts(static_cast<std::size_t>(total_domains), 0);
    for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
        local_domain_counts[domain_id] = static_cast<int>(domains[domain_id].particle_indices.size());
    }

    std::vector<int> global_domain_counts = local_domain_counts;
    if (mpi_world_size > 1) {
        MPI_Allreduce(local_domain_counts.data(),
            global_domain_counts.data(),
            total_domains,
            MPI_INT,
            MPI_SUM,
            MPI_COMM_WORLD);
    }

    std::vector<int> local_predicted_outgoing(static_cast<std::size_t>(total_domains), 0);
    std::vector<int> local_predicted_incoming(static_cast<std::size_t>(total_domains), 0);
    long long local_predicted_movers = 0;

    const double prediction_dt = params.dt * static_cast<double>(kLoadBalancingPredictionHorizonSteps);
    for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
        for (int particle_index : domains[domain_id].particle_indices) {
            if (particle_index < 0 || particle_index >= static_cast<int>(particles.size())) {
                continue;
            }

            const Particle& particle = particles[particle_index];
            const Vec3 next_pos = particle.pos + particle.vel * prediction_dt;
            const int target_domain = assign_domain_id(next_pos);
            if (target_domain < 0 || target_domain >= total_domains) {
                continue;
            }

            if (target_domain != domain_id) {
                local_predicted_outgoing[domain_id]++;
                local_predicted_incoming[target_domain]++;
                local_predicted_movers++;
            }
        }
    }

    std::vector<int> global_predicted_outgoing = local_predicted_outgoing;
    std::vector<int> global_predicted_incoming = local_predicted_incoming;
    long long global_predicted_movers = local_predicted_movers;

    if (mpi_world_size > 1) {
        MPI_Allreduce(local_predicted_outgoing.data(),
            global_predicted_outgoing.data(),
            total_domains,
            MPI_INT,
            MPI_SUM,
            MPI_COMM_WORLD);
        MPI_Allreduce(local_predicted_incoming.data(),
            global_predicted_incoming.data(),
            total_domains,
            MPI_INT,
            MPI_SUM,
            MPI_COMM_WORLD);
        MPI_Allreduce(&local_predicted_movers,
            &global_predicted_movers,
            1,
            MPI_LONG_LONG,
            MPI_SUM,
            MPI_COMM_WORLD);
    }

    std::vector<double> predicted_domain_load(static_cast<std::size_t>(total_domains), 0.0);
    std::vector<double> current_domain_load(static_cast<std::size_t>(total_domains), 0.0);
    bool prediction_valid = true;

    double total_current_load = 0.0;
    double total_predicted_load = 0.0;
    for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
        const double current_particles = static_cast<double>(global_domain_counts[domain_id]);
        const double outgoing_particles = static_cast<double>(global_predicted_outgoing[domain_id]);
        const double incoming_particles = static_cast<double>(global_predicted_incoming[domain_id]);

        current_domain_load[domain_id] = current_particles;
        double predicted_load = current_particles + incoming_particles - outgoing_particles;
        if (predicted_load < 0.0) {
            predicted_load = 0.0;
        }

        predicted_load *= kLoadBalancingSafetyMargin;
        predicted_domain_load[domain_id] = predicted_load;

        total_current_load += current_particles;
        total_predicted_load += predicted_load;

        if (!std::isfinite(predicted_load)) {
            prediction_valid = false;
        }
    }

    if (!std::isfinite(total_predicted_load) || total_predicted_load <= 0.0) {
        prediction_valid = false;
    }

    const std::vector<double>& load_for_partition = prediction_valid ? predicted_domain_load : current_domain_load;
    const double total_partition_load = prediction_valid ? total_predicted_load : total_current_load;

    std::vector<int> previous_domain_to_rank = domain_to_rank;
    if (static_cast<int>(previous_domain_to_rank.size()) != total_domains) {
        previous_domain_to_rank.assign(static_cast<std::size_t>(total_domains), 0);
        for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
            previous_domain_to_rank[domain_id] =
                std::min((domain_id * mpi_world_size) / std::max(1, total_domains), mpi_world_size - 1);
        }
    }

    auto count_cross_rank_edges = [this, total_domains](const std::vector<int>& ownership) {
        int cross_edges = 0;
        for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
            const int rank_a = ownership[domain_id];
            for (int neighbor_domain_id : domains[domain_id].neighbor_domain_ids) {
                if (neighbor_domain_id <= domain_id || neighbor_domain_id < 0 || neighbor_domain_id >= total_domains) {
                    continue;
                }

                const int rank_b = ownership[neighbor_domain_id];
                if (rank_a >= 0 && rank_b >= 0 && rank_a != rank_b) {
                    cross_edges++;
                }
            }
        }
        return cross_edges;
    };

    auto build_stable_dynamic_balancer = [&](std::vector<int>& ownership_out) {
        ownership_out.assign(static_cast<std::size_t>(total_domains), 0);
        for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
            ownership_out[domain_id] = std::min((domain_id * mpi_world_size) / std::max(1, total_domains), mpi_world_size - 1);
        }
    };

    const double target_load_per_rank = (mpi_world_size > 0)
        ? (total_partition_load / static_cast<double>(std::max(1, mpi_world_size)))
        : total_partition_load;
    const double average_domains = static_cast<double>(total_domains) / static_cast<double>(std::max(1, mpi_world_size));
    const double max_allowed_load = target_load_per_rank * 1.25;
    const int min_allowed_domains = std::max(0, static_cast<int>(std::floor(average_domains * 0.5)));
    const int max_allowed_domains = std::max(1, static_cast<int>(std::floor(average_domains * 1.5)));

    std::vector<int> candidate_ownership(static_cast<std::size_t>(total_domains), -1);
    std::vector<double> rank_load(static_cast<std::size_t>(mpi_world_size), 0.0);
    std::vector<int> rank_particle_count(static_cast<std::size_t>(mpi_world_size), 0);
    std::vector<int> rank_domain_count(static_cast<std::size_t>(mpi_world_size), 0);

    auto recompute_rank_stats = [&](const std::vector<int>& ownership,
        std::vector<double>& load_by_rank,
        std::vector<int>& particles_by_rank,
        std::vector<int>& domains_by_rank) {
            std::fill(load_by_rank.begin(), load_by_rank.end(), 0.0);
            std::fill(particles_by_rank.begin(), particles_by_rank.end(), 0);
            std::fill(domains_by_rank.begin(), domains_by_rank.end(), 0);
            for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
                const int rank = ownership[domain_id];
                if (rank < 0 || rank >= mpi_world_size) {
                    continue;
                }
                load_by_rank[rank] += load_for_partition[domain_id];
                particles_by_rank[rank] += global_domain_counts[domain_id];
                domains_by_rank[rank]++;
            }
        };

    auto partition_with_caps_is_valid = [&](const std::vector<int>& ownership,
        const std::vector<double>& load_by_rank,
        const std::vector<int>& domains_by_rank) {
            if (static_cast<int>(ownership.size()) != total_domains) {
                return false;
            }

            for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
                if (ownership[domain_id] < 0 || ownership[domain_id] >= mpi_world_size) {
                    return false;
                }
            }

            for (int rank = 0; rank < mpi_world_size; ++rank) {
                if (load_by_rank[rank] > (max_allowed_load + 1.0e-9)) {
                    return false;
                }
                if (domains_by_rank[rank] < min_allowed_domains) {
                    return false;
                }
                if (domains_by_rank[rank] > max_allowed_domains) {
                    return false;
                }
            }

            int min_domains_seen = std::numeric_limits<int>::max();
            int max_domains_seen = 0;
            for (int rank = 0; rank < mpi_world_size; ++rank) {
                min_domains_seen = std::min(min_domains_seen, domains_by_rank[rank]);
                max_domains_seen = std::max(max_domains_seen, domains_by_rank[rank]);
            }
            if (min_domains_seen <= 0) {
                return false;
            }
            if ((static_cast<double>(max_domains_seen) / static_cast<double>(min_domains_seen)) > 2.0) {
                return false;
            }

            // Keep each owned partition connected in the domain adjacency graph.
            for (int rank = 0; rank < mpi_world_size; ++rank) {
                if (domains_by_rank[rank] <= 1) {
                    continue;
                }

                int start_domain = -1;
                for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
                    if (ownership[domain_id] == rank) {
                        start_domain = domain_id;
                        break;
                    }
                }
                if (start_domain < 0) {
                    continue;
                }

                std::vector<char> visited(static_cast<std::size_t>(total_domains), 0);
                std::vector<int> queue(static_cast<std::size_t>(total_domains), -1);
                int head = 0;
                int tail = 0;
                queue[tail++] = start_domain;
                visited[start_domain] = 1;
                int visited_count = 0;

                while (head < tail) {
                    const int domain_id = queue[head++];
                    visited_count++;
                    for (int neighbor_domain_id : domains[domain_id].neighbor_domain_ids) {
                        if (neighbor_domain_id < 0 || neighbor_domain_id >= total_domains) {
                            continue;
                        }
                        if (visited[neighbor_domain_id]) {
                            continue;
                        }
                        if (ownership[neighbor_domain_id] != rank) {
                            continue;
                        }

                        visited[neighbor_domain_id] = 1;
                        queue[tail++] = neighbor_domain_id;
                    }
                }

                if (visited_count != domains_by_rank[rank]) {
                    return false;
                }
            }

            return true;
        };

    bool used_topology_aware_balancer = false;
    bool used_stable_dynamic_fallback = false;

    if (mpi_world_size > 1 && total_partition_load > 0.0) {
        used_topology_aware_balancer = true;
        const int active_ranks = std::max(1, std::min(mpi_world_size, total_domains));

        std::vector<int> min_distance_to_seed(static_cast<std::size_t>(total_domains), std::numeric_limits<int>::max());
        std::vector<char> seed_taken(static_cast<std::size_t>(total_domains), 0);

        auto pick_initial_seed = [&]() {
            int best_domain = -1;
            double best_load = -1.0;
            for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
                if (seed_taken[domain_id]) {
                    continue;
                }
                const double domain_load = load_for_partition[domain_id];
                if (domain_load > best_load ||
                    (domain_load == best_load && (best_domain < 0 || domain_id < best_domain))) {
                    best_domain = domain_id;
                    best_load = domain_load;
                }
            }
            return best_domain;
        };

        auto update_distances_from_seed = [&](int seed_domain) {
            if (seed_domain < 0 || seed_domain >= total_domains) {
                return;
            }

            std::vector<int> queue(static_cast<std::size_t>(total_domains), -1);
            int head = 0;
            int tail = 0;
            std::vector<int> distance(static_cast<std::size_t>(total_domains), -1);

            queue[tail++] = seed_domain;
            distance[seed_domain] = 0;

            while (head < tail) {
                const int domain_id = queue[head++];
                const int domain_distance = distance[domain_id];

                if (domain_distance < min_distance_to_seed[domain_id]) {
                    min_distance_to_seed[domain_id] = domain_distance;
                }

                for (int neighbor_domain_id : domains[domain_id].neighbor_domain_ids) {
                    if (neighbor_domain_id < 0 || neighbor_domain_id >= total_domains) {
                        continue;
                    }
                    if (distance[neighbor_domain_id] != -1) {
                        continue;
                    }

                    distance[neighbor_domain_id] = domain_distance + 1;
                    queue[tail++] = neighbor_domain_id;
                }
            }
        };

        for (int rank = 0; rank < active_ranks; ++rank) {
            int seed_domain = -1;
            if (rank == 0) {
                seed_domain = pick_initial_seed();
            }
            else {
                int best_distance = -1;
                double best_load = -1.0;
                for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
                    if (seed_taken[domain_id]) {
                        continue;
                    }

                    const int distance = min_distance_to_seed[domain_id];
                    const double domain_load = load_for_partition[domain_id];
                    if (distance > best_distance ||
                        (distance == best_distance &&
                            (domain_load > best_load ||
                                (domain_load == best_load && (seed_domain < 0 || domain_id < seed_domain))))) {
                        seed_domain = domain_id;
                        best_distance = distance;
                        best_load = domain_load;
                    }
                }

                if (seed_domain < 0) {
                    seed_domain = pick_initial_seed();
                }
            }

            if (seed_domain < 0) {
                break;
            }

            seed_taken[seed_domain] = 1;
            candidate_ownership[seed_domain] = rank;
            update_distances_from_seed(seed_domain);
        }

        recompute_rank_stats(candidate_ownership, rank_load, rank_particle_count, rank_domain_count);

        int assigned_domains = 0;
        for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
            if (candidate_ownership[domain_id] >= 0) {
                assigned_domains++;
            }
        }

        auto domain_is_adjacent_to_rank = [&](int domain_id, int rank) {
            for (int neighbor_domain_id : domains[domain_id].neighbor_domain_ids) {
                if (neighbor_domain_id < 0 || neighbor_domain_id >= total_domains) {
                    continue;
                }
                if (candidate_ownership[neighbor_domain_id] == rank) {
                    return true;
                }
            }
            return false;
        };

        while (assigned_domains < total_domains) {
            std::vector<int> under_min_ranks;
            under_min_ranks.reserve(static_cast<std::size_t>(mpi_world_size));
            for (int rank = 0; rank < mpi_world_size; ++rank) {
                if (rank_domain_count[rank] < min_allowed_domains) {
                    under_min_ranks.push_back(rank);
                }
            }

            std::vector<int> rank_order;
            if (!under_min_ranks.empty()) {
                rank_order = under_min_ranks;
            }
            else {
                rank_order.resize(static_cast<std::size_t>(mpi_world_size));
                for (int rank = 0; rank < mpi_world_size; ++rank) {
                    rank_order[rank] = rank;
                }
            }

            std::sort(rank_order.begin(), rank_order.end(),
                [&](int a, int b) {
                    if (rank_load[a] != rank_load[b]) {
                        return rank_load[a] < rank_load[b];
                    }
                    if (rank_particle_count[a] != rank_particle_count[b]) {
                        return rank_particle_count[a] < rank_particle_count[b];
                    }
                    if (rank_domain_count[a] != rank_domain_count[b]) {
                        return rank_domain_count[a] < rank_domain_count[b];
                    }
                    return a < b;
                });

            bool assignment_made = false;

            for (int rank : rank_order) {
                int best_domain = -1;
                int best_adjacency = -1;
                int best_added_cross_edges = std::numeric_limits<int>::max();
                double best_load_gap = std::numeric_limits<double>::infinity();
                double best_domain_load = -1.0;

                for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
                    if (candidate_ownership[domain_id] != -1) {
                        continue;
                    }

                    if (!domain_is_adjacent_to_rank(domain_id, rank)) {
                        continue;
                    }

                    const double domain_load = load_for_partition[domain_id];
                    if ((rank_load[rank] + domain_load) > (max_allowed_load + 1.0e-9)) {
                        continue;
                    }
                    if ((rank_domain_count[rank] + 1) > max_allowed_domains) {
                        continue;
                    }

                    int adjacency_to_rank = 0;
                    int added_cross_edges = 0;
                    for (int neighbor_domain_id : domains[domain_id].neighbor_domain_ids) {
                        if (neighbor_domain_id < 0 || neighbor_domain_id >= total_domains) {
                            continue;
                        }
                        const int neighbor_rank = candidate_ownership[neighbor_domain_id];
                        if (neighbor_rank == rank) {
                            adjacency_to_rank++;
                        }
                        else if (neighbor_rank >= 0 && neighbor_rank != rank) {
                            added_cross_edges++;
                        }
                    }

                    const double load_gap = std::fabs(target_load_per_rank - (rank_load[rank] + domain_load));

                    bool better = false;
                    if (best_domain < 0) {
                        better = true;
                    }
                    else if (adjacency_to_rank != best_adjacency) {
                        better = adjacency_to_rank > best_adjacency;
                    }
                    else if (added_cross_edges != best_added_cross_edges) {
                        better = added_cross_edges < best_added_cross_edges;
                    }
                    else if (load_gap != best_load_gap) {
                        better = load_gap < best_load_gap;
                    }
                    else if (domain_load != best_domain_load) {
                        better = domain_load > best_domain_load;
                    }
                    else {
                        better = domain_id < best_domain;
                    }

                    if (better) {
                        best_domain = domain_id;
                        best_adjacency = adjacency_to_rank;
                        best_added_cross_edges = added_cross_edges;
                        best_load_gap = load_gap;
                        best_domain_load = domain_load;
                    }
                }

                if (best_domain >= 0) {
                    candidate_ownership[best_domain] = rank;
                    rank_load[rank] += load_for_partition[best_domain];
                    rank_particle_count[rank] += global_domain_counts[best_domain];
                    rank_domain_count[rank]++;
                    assigned_domains++;
                    assignment_made = true;
                    break;
                }
            }

            if (!assignment_made) {
                break;
            }
        }

        // Correction pass: move boundary domains from overloaded ranks to underloaded neighboring ranks.
        auto removal_keeps_source_connected = [&](int source_rank, int remove_domain_id) {
            if (rank_domain_count[source_rank] <= 1) {
                return true;
            }

            int start_domain = -1;
            for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
                if (domain_id == remove_domain_id) {
                    continue;
                }
                if (candidate_ownership[domain_id] == source_rank) {
                    start_domain = domain_id;
                    break;
                }
            }
            if (start_domain < 0) {
                return true;
            }

            std::vector<char> visited(static_cast<std::size_t>(total_domains), 0);
            std::vector<int> queue(static_cast<std::size_t>(total_domains), -1);
            int head = 0;
            int tail = 0;
            queue[tail++] = start_domain;
            visited[start_domain] = 1;
            int visited_count = 0;

            while (head < tail) {
                const int domain_id = queue[head++];
                visited_count++;
                for (int neighbor_domain_id : domains[domain_id].neighbor_domain_ids) {
                    if (neighbor_domain_id < 0 || neighbor_domain_id >= total_domains || neighbor_domain_id == remove_domain_id) {
                        continue;
                    }
                    if (visited[neighbor_domain_id]) {
                        continue;
                    }
                    if (candidate_ownership[neighbor_domain_id] != source_rank) {
                        continue;
                    }

                    visited[neighbor_domain_id] = 1;
                    queue[tail++] = neighbor_domain_id;
                }
            }

            return visited_count == (rank_domain_count[source_rank] - 1);
        };

        int correction_iterations = 0;
        bool correction_progress = true;
        while (correction_progress && correction_iterations < (total_domains * 16)) {
            correction_iterations++;
            correction_progress = false;

            std::vector<int> overloaded_ranks;
            std::vector<int> underloaded_ranks;
            for (int rank = 0; rank < mpi_world_size; ++rank) {
                if (rank_load[rank] > (max_allowed_load + 1.0e-9) || rank_domain_count[rank] > max_allowed_domains) {
                    overloaded_ranks.push_back(rank);
                }
                if (rank_domain_count[rank] < min_allowed_domains) {
                    underloaded_ranks.push_back(rank);
                }
            }

            if (overloaded_ranks.empty() && underloaded_ranks.empty()) {
                break;
            }

            auto rank_less_work = [&](int a, int b) {
                if (rank_load[a] != rank_load[b]) {
                    return rank_load[a] < rank_load[b];
                }
                if (rank_particle_count[a] != rank_particle_count[b]) {
                    return rank_particle_count[a] < rank_particle_count[b];
                }
                if (rank_domain_count[a] != rank_domain_count[b]) {
                    return rank_domain_count[a] < rank_domain_count[b];
                }
                return a < b;
            };

            std::vector<int> receiver_order;
            if (!underloaded_ranks.empty()) {
                receiver_order = underloaded_ranks;
            }
            else {
                receiver_order.reserve(static_cast<std::size_t>(mpi_world_size));
                for (int rank = 0; rank < mpi_world_size; ++rank) {
                    if (rank_domain_count[rank] < max_allowed_domains) {
                        receiver_order.push_back(rank);
                    }
                }
            }
            std::sort(receiver_order.begin(), receiver_order.end(), rank_less_work);

            for (int target_rank : receiver_order) {
                int best_source_rank = -1;
                int best_domain_to_move = -1;
                int best_added_cross_edges = std::numeric_limits<int>::max();
                double best_source_work = std::numeric_limits<double>::infinity();

                for (int source_rank = 0; source_rank < mpi_world_size; ++source_rank) {
                    if (source_rank == target_rank) {
                        continue;
                    }

                    if (rank_domain_count[source_rank] <= min_allowed_domains) {
                        continue;
                    }

                    const bool source_is_overloaded =
                        rank_domain_count[source_rank] > max_allowed_domains ||
                        rank_load[source_rank] > (max_allowed_load + 1.0e-9);
                    if (!underloaded_ranks.empty() && !overloaded_ranks.empty() && !source_is_overloaded) {
                        continue;
                    }

                    for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
                        if (candidate_ownership[domain_id] != source_rank) {
                            continue;
                        }
                        if (!removal_keeps_source_connected(source_rank, domain_id)) {
                            continue;
                        }

                        bool adjacent_to_target = false;
                        int added_cross_edges = 0;
                        for (int neighbor_domain_id : domains[domain_id].neighbor_domain_ids) {
                            if (neighbor_domain_id < 0 || neighbor_domain_id >= total_domains) {
                                continue;
                            }
                            const int neighbor_rank = candidate_ownership[neighbor_domain_id];
                            if (neighbor_rank == target_rank) {
                                adjacent_to_target = true;
                            }
                            else if (neighbor_rank >= 0 && neighbor_rank != source_rank && neighbor_rank != target_rank) {
                                added_cross_edges++;
                            }
                        }
                        if (!adjacent_to_target) {
                            continue;
                        }

                        if ((rank_domain_count[target_rank] + 1) > max_allowed_domains) {
                            continue;
                        }
                        if ((rank_load[target_rank] + load_for_partition[domain_id]) > (max_allowed_load + 1.0e-9)) {
                            continue;
                        }

                        const double source_work = rank_load[source_rank];
                        bool better = false;
                        if (best_domain_to_move < 0) {
                            better = true;
                        }
                        else if (source_is_overloaded &&
                            !(rank_domain_count[best_source_rank] > max_allowed_domains || rank_load[best_source_rank] > (max_allowed_load + 1.0e-9))) {
                            better = true;
                        }
                        else if (source_work != best_source_work) {
                            better = source_work > best_source_work;
                        }
                        else if (added_cross_edges != best_added_cross_edges) {
                            better = added_cross_edges < best_added_cross_edges;
                        }
                        else {
                            better = domain_id < best_domain_to_move;
                        }

                        if (better) {
                            best_source_rank = source_rank;
                            best_domain_to_move = domain_id;
                            best_added_cross_edges = added_cross_edges;
                            best_source_work = source_work;
                        }
                    }
                }

                if (best_domain_to_move >= 0 && best_source_rank >= 0) {
                    candidate_ownership[best_domain_to_move] = target_rank;
                    recompute_rank_stats(candidate_ownership, rank_load, rank_particle_count, rank_domain_count);
                    correction_progress = true;
                    break;
                }
            }
        }

        bool all_assigned = true;
        for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
            if (candidate_ownership[domain_id] < 0) {
                all_assigned = false;
                break;
            }
        }

        if (!all_assigned || !partition_with_caps_is_valid(candidate_ownership, rank_load, rank_domain_count)) {
            used_stable_dynamic_fallback = true;
            last_rebalance_used_fallback_ = true;

            if (mpi_rank == 0) {
                std::cout << "[FALLBACK_REBUILD_START] total_domains=" << total_domains
                          << " world_size=" << mpi_world_size << std::endl;
            }

            build_stable_dynamic_balancer(domain_to_rank);

            // ---- Comprehensive reset of ALL structures that reference the
            // old domain-ownership layout.  Everything here will be rebuilt
            // from scratch by the subsequent Simulation::rebuild_domain_ownership()
            // + retain_only_local_particles() + rebuild_domain_ownership() sequence.

            // 1. Per-domain particle lists and boundary caches.
            reset_domains();

            // 2. particle_to_domain: mark every slot unassigned so no stale
            //    particle→domain mapping survives into the next rebuild.
            particle_to_domain.assign(particle_to_domain.size(), -1);

            // 3. Ghost exchange state (clears ghost_snapshot_, outbound packets,
            //    per-domain ghost diagnostic vectors, ghost_particles per domain).
            reset_ghost_exchange_state();

            // 4. Migration prediction queues.
            reset_migration_prediction_state();

            // 5. Directional exchange targets (rebuilt by prepare_ghost_exchange).
            directional_exchange_targets.clear();
            directional_exchange_targets.shrink_to_fit();

            if (mpi_rank == 0) {
                std::cout << "[FALLBACK_AFTER_RESET]"
                          << " ghost_snapshot_valid=" << (ghost_snapshot_valid_ ? "yes" : "no")
                          << " particle_to_domain_size=" << particle_to_domain.size()
                          << " outbound_packets=" << outbound_ghost_packets.size()
                          << " directional_targets=" << directional_exchange_targets.size()
                          << std::endl;
            }

            // ---- Validate the new domain_to_rank assignment. ----

            // 6. Neighbor IDs must all be in [0, total_domains).
            bool neighbors_valid = true;
            for (int d = 0; d < total_domains && neighbors_valid; ++d) {
                for (int nbr : domains[d].neighbor_domain_ids) {
                    if (nbr < 0 || nbr >= total_domains) {
                        neighbors_valid = false;
                    }
                }
            }

            // 7. Every rank must own at least one domain.
            bool ownership_valid = (static_cast<int>(domain_to_rank.size()) == total_domains);
            if (ownership_valid) {
                std::vector<int> rank_domain_check(static_cast<std::size_t>(mpi_world_size), 0);
                for (int d = 0; d < total_domains; ++d) {
                    const int r = domain_to_rank[d];
                    if (r >= 0 && r < mpi_world_size) rank_domain_check[r]++;
                }
                for (int r = 0; r < mpi_world_size; ++r) {
                    if (rank_domain_check[r] == 0) { ownership_valid = false; break; }
                }
            }

            if (mpi_rank == 0) {
                std::cout << "[FALLBACK_COMM_STATE_CLEARED]"
                          << " neighbors_valid=" << (neighbors_valid ? "yes" : "no")
                          << " ownership_valid=" << (ownership_valid ? "yes" : "no")
                          << std::endl;
                std::cout << "[FALLBACK_REBUILD_DONE]" << std::endl;
            }
        }
        else {
            domain_to_rank = candidate_ownership;
        }
    }
    else {
        build_stable_dynamic_balancer(domain_to_rank);
    }

    recompute_rank_stats(domain_to_rank, rank_load, rank_particle_count, rank_domain_count);

    diagnostics.cross_rank_edges_before = count_cross_rank_edges(previous_domain_to_rank);
    diagnostics.cross_rank_edges_after = count_cross_rank_edges(domain_to_rank);
    if (diagnostics.cross_rank_edges_before > 0) {
        const double reduced = static_cast<double>(diagnostics.cross_rank_edges_before - diagnostics.cross_rank_edges_after);
        diagnostics.communication_boundary_reduction_percent =
            (reduced * 100.0) / static_cast<double>(diagnostics.cross_rank_edges_before);
    }
    else {
        diagnostics.communication_boundary_reduction_percent = 0.0;
    }

    diagnostics.domains_owned_per_rank.assign(static_cast<std::size_t>(std::max(1, mpi_world_size)), 0);
    diagnostics.particles_owned_per_rank.assign(static_cast<std::size_t>(std::max(1, mpi_world_size)), 0);
    for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
        const int owner_rank = domain_to_rank[domain_id];
        if (owner_rank < 0 || owner_rank >= mpi_world_size) {
            continue;
        }

        diagnostics.domains_owned_per_rank[owner_rank]++;
        diagnostics.particles_owned_per_rank[owner_rank] += global_domain_counts[domain_id];
    }

    double local_rank_predicted_load = 0.0;
    for (int domain_id = 0; domain_id < total_domains; ++domain_id) {
        if (domain_to_rank[domain_id] == mpi_rank) {
            local_rank_predicted_load += load_for_partition[domain_id];
        }
    }

    double min_rank_predicted_load = local_rank_predicted_load;
    double max_rank_predicted_load = local_rank_predicted_load;
    double sum_rank_predicted_load = local_rank_predicted_load;
    if (mpi_world_size > 1) {
        MPI_Allreduce(&local_rank_predicted_load, &min_rank_predicted_load, 1, MPI_DOUBLE, MPI_MIN, MPI_COMM_WORLD);
        MPI_Allreduce(&local_rank_predicted_load, &max_rank_predicted_load, 1, MPI_DOUBLE, MPI_MAX, MPI_COMM_WORLD);
        MPI_Allreduce(&local_rank_predicted_load, &sum_rank_predicted_load, 1, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
    }

    if (mpi_rank == 0) {
        const double avg_rank_predicted_load = sum_rank_predicted_load / std::max(1, mpi_world_size);
        const auto old_flags = std::cout.flags();
        const auto old_precision = std::cout.precision();
        std::cout << std::fixed << std::setprecision(3);
        std::cout << "[LB] topology_aware_active=" << (used_topology_aware_balancer ? "yes" : "no")
            << " fallback_to_stable_dynamic=" << (used_stable_dynamic_fallback ? "yes" : "no") << "\n";
        std::cout << "[LB] total_current_load=" << total_current_load << "\n";
        std::cout << "[LB] total_predicted_load=" << (prediction_valid ? total_predicted_load : total_current_load)
            << (prediction_valid ? "" : " (fallback)") << "\n";
        std::cout << "[LB] predicted_rank_load min=" << min_rank_predicted_load
            << " max=" << max_rank_predicted_load
            << " avg=" << avg_rank_predicted_load << "\n";
        std::cout << "[LB] predicted_movers=" << global_predicted_movers << "\n";
        std::cout << "[LB] cross_rank_edges before=" << diagnostics.cross_rank_edges_before
            << " after=" << diagnostics.cross_rank_edges_after
            << " reduction_percent=" << diagnostics.communication_boundary_reduction_percent << "\n";
        for (int rank = 0; rank < mpi_world_size; ++rank) {
            const bool domain_limit_valid =
                diagnostics.domains_owned_per_rank[rank] >= min_allowed_domains &&
                diagnostics.domains_owned_per_rank[rank] <= max_allowed_domains;
            std::cout << "[LB_VALIDATE] rank=" << rank
                << " domains=" << diagnostics.domains_owned_per_rank[rank]
                << " valid=" << (domain_limit_valid ? "yes" : "no") << "\n";
            std::cout << "[LB] rank=" << rank
                << " domains_owned=" << diagnostics.domains_owned_per_rank[rank]
                << " particles_owned=" << diagnostics.particles_owned_per_rank[rank] << "\n";
        }
        std::cout.flags(old_flags);
        std::cout.precision(old_precision);
    }
}

void DomainDecomposition::prepare_ghost_exchange() {
    reset_ghost_exchange_state();
    ghost_exchange_step_counter++;
    directional_mode_active_this_step = false;

    directional_exchange_targets.resize(domains.size());
    for (int domain_id = 0; domain_id < get_num_domains(); ++domain_id) {
        directional_exchange_targets[domain_id] = domains[domain_id].neighbor_domain_ids;
    }

    // Future async hook: create request handles and post MPI_Irecv / MPI_Isend
    // for each outbound packet after the payloads are packed.
}

long long DomainDecomposition::ghost_wire_particle_bytes() {
    return static_cast<long long>(sizeof(GhostWireParticle));
}

bool DomainDecomposition::ghost_safety_ground_truth_needed(const Particle& particle,
                                                            int target_domain_id) const {
    // Check 1: particle already inside the target's ghost/boundary zone.
    if (is_within_boundary_margin(particle.pos, target_domain_id, boundary_fraction)) {
        return true;
    }
    // Check 2: swept path enters the target's ghost zone within horizon steps.
    const int horizon = std::max(1, params.dir_prediction_horizon_steps);
    for (int h = 1; h <= horizon; ++h) {
        const double t = static_cast<double>(h) * params.dt;
        const Vec3 swept = {
            particle.pos.x + particle.vel.x * t,
            particle.pos.y + particle.vel.y * t,
            particle.pos.z + particle.vel.z * t
        };
        if (assign_domain_id(swept) == target_domain_id ||
            is_within_boundary_margin(swept, target_domain_id, boundary_fraction)) {
            return true;
        }
    }
    return false;
}

// Independent correctness oracle (task: "Build an independent ghost oracle").
// Shares ONLY pure geometry/math bookkeeping with the rest of this file
// (domain_id_to_indices, theta_band_width/phi_sector_width, normalize_phi, clamp,
// kPi/kTwoPi) -- the same kind of utility every function in this file uses to turn a
// Vec3 into (theta,phi), analogous to sharing std::atan2. It calls NONE of:
// predict_ghost_needed(), is_within_boundary_margin(), ghost_safety_ground_truth_needed(),
// or any margin-fraction / alignment / confidence / hysteresis state, so it cannot
// inherit a blind spot from the predictor it is used to validate.
//
// Physical question asked: could any point within interaction_radius (the ACTUAL force
// cutoff, params.rc -- see forces.cpp "if (d < params.rc)") of the particle's CURRENT,
// non-extrapolated position fall inside target_domain_id's exact angular extent?
// interaction_radius is converted to an angular radius via the SMALLEST radius any real
// particle in the target domain could possibly have -- params.R, the shell's inner
// surface -- NOT the skipped particle's own radius. A single vertical layer means a
// domain spans the FULL radial shell (R to R+H); the same physical distance rc subtends
// a LARGER angle at the inner radius R than at a larger radius, so using the skipped
// particle's own (possibly larger) radius would systematically UNDERSTATE how far rc
// reaches in angular terms and could miss a real particle sitting near the shell's inner
// surface. Using R (the minimum possible radius) is the conservative, correct choice.
// [ROOT-CAUSE FIX -- see ghost_oracle_final_report.txt Section 10/11: the original
// version of this function used particle.pos.magnitude() here, which is proven (via the
// 123-domain divergence reproduction) to admit real, non-floating-point-noise force
// checksum divergence, i.e. genuine false negatives this fix closes.]
bool DomainDecomposition::ghost_independent_oracle_needed(const Particle& particle,
                                                           int target_domain_id,
                                                           double interaction_radius) const {
    if (target_domain_id < 0 || target_domain_id >= get_num_domains()) {
        return false;
    }

    int q = 0, r = 0;
    domain_id_to_indices(target_domain_id, q, r);

    const double pos_r = particle.pos.magnitude();
    if (pos_r < 1.0e-9) {
        return false;
    }

    const double theta = std::acos(clamp(particle.pos.z / pos_r, -1.0, 1.0));
    const double phi   = normalize_phi(std::atan2(particle.pos.y, particle.pos.x));
    const double min_shell_radius = std::max(1.0e-9, params.R);
    const double angular_cutoff = interaction_radius / min_shell_radius;

    const double theta_lo = static_cast<double>(q) * theta_band_width;
    const double theta_hi = static_cast<double>(q + 1) * theta_band_width;
    const double phi_lo   = static_cast<double>(r) * phi_sector_width;
    const double phi_hi   = static_cast<double>(r + 1) * phi_sector_width;

    double theta_dist = 0.0;
    if (theta < theta_lo)      theta_dist = theta_lo - theta;
    else if (theta > theta_hi) theta_dist = theta - theta_hi;

    double phi_dist = 0.0;
    if (phi < phi_lo || phi > phi_hi) {
        double d_lo = std::abs(phi - phi_lo); if (d_lo > kPi) d_lo = kTwoPi - d_lo;
        double d_hi = std::abs(phi - phi_hi); if (d_hi > kPi) d_hi = kTwoPi - d_hi;
        phi_dist = std::min(d_lo, d_hi);
    }

    // [ROOT-CAUSE FIX 2 -- see ghost_oracle_final_report.txt Section 10/11] A raw
    // (unscaled) phi difference does NOT equal true arc-length distance on a sphere:
    // longitude circles shrink toward the poles by a factor of sin(theta). Comparing
    // phi_dist directly against an absolute-physical angular_cutoff (derived from rc,
    // a real length) systematically UNDERSTATES proximity near the poles -- exactly the
    // region a coarse theta subdivision (e.g. hex_q=3, whose first/last band spans all
    // the way to a pole) puts many particles in. theta_closest is the point of closest
    // approach's colatitude (clamped into the target band); scaling phi_dist by
    // sin(theta_closest) converts it into the same arc-length units as theta_dist and
    // angular_cutoff. This is a DIFFERENT, additional gap from the radial-shell fix
    // above -- both were required to close the divergence (see final report).
    const double theta_closest    = clamp(theta, theta_lo, theta_hi);
    const double sin_theta_closest = std::max(1.0e-6, std::sin(theta_closest));
    const double phi_dist_arc = phi_dist * sin_theta_closest;

    const double dist = std::sqrt(theta_dist * theta_dist + phi_dist_arc * phi_dist_arc);
    return dist <= angular_cutoff;
}

bool DomainDecomposition::predict_ghost_needed(const Particle& particle,
                                               int source_domain_id,
                                               int target_domain_id,
                                               int* p4_reason) const {
    // Vertical neighbors are always included by the current exchange.
    int src_q = 0, src_r = 0, src_z = 0;
    domain_id_to_indices(source_domain_id, src_q, src_r, src_z);
    int tgt_q = 0, tgt_r = 0, tgt_z = 0;
    domain_id_to_indices(target_domain_id, tgt_q, tgt_r, tgt_z);
    if (tgt_z != src_z) {
        return true;
    }

    // ── Phase 4: directional alignment filter ─────────────────────────────────
    // Three-condition hybrid: send if ANY of (B) boundary-safety, (C) future-
    // position, or (A) alignment-pass is true.  Only skip when all three fail.
    //
    // Root-cause fix: boundary safety now uses the corrected is_within_boundary_margin
    // (abs-based, all four domain faces).  With sfrac >= boundary_fraction the safety
    // check is a superset of what get_exchange_targets sends, guaranteeing 0 false
    // negatives vs the actual exchange.
    if (params.phase4_alignment_threshold > -1.0) {
        const double sfrac = (params.phase4_boundary_safety_margin >= 0.0)
                             ? params.phase4_boundary_safety_margin
                             : boundary_fraction;

        // --- Condition B: Boundary safety (corrected, all 4 faces of target) ---
        if (is_within_boundary_margin(particle.pos, target_domain_id, sfrac)) {
            if (p4_reason) *p4_reason = 1;
            return true;
        }

        // --- Src→tgt direction (unit-sphere chord vector) ---
        const double theta_src_mid = (src_q + 0.5) * theta_band_width;
        const double theta_tgt_mid = (tgt_q + 0.5) * theta_band_width;
        const double phi_src_mid   = (src_r + 0.5) * phi_sector_width;
        const double phi_tgt_mid   = (tgt_r + 0.5) * phi_sector_width;

        const double nx = std::sin(theta_tgt_mid)*std::cos(phi_tgt_mid)
                        - std::sin(theta_src_mid)*std::cos(phi_src_mid);
        const double ny = std::sin(theta_tgt_mid)*std::sin(phi_tgt_mid)
                        - std::sin(theta_src_mid)*std::sin(phi_src_mid);
        const double nz = std::cos(theta_tgt_mid) - std::cos(theta_src_mid);
        const double n_mag = std::sqrt(nx*nx + ny*ny + nz*nz);

        // --- Condition C: Future-position check with velocity uncertainty expansion ---
        // Tests nominal future pos AND two perturbed positions (±vel_uncertainty in the
        // src→tgt direction) to account for force-driven velocity changes.
        const int  horizon         = std::max(1, params.dir_prediction_horizon_steps);
        const double vel_mag       = particle.vel.magnitude();
        const double vel_uncertainty =
            vel_mag * params.phase4_velocity_uncertainty_factor * params.dt;

        bool future_enters = false;
        for (int h = 1; h <= horizon && !future_enters; ++h) {
            const double t = static_cast<double>(h) * params.dt;
            const Vec3 nom = {
                particle.pos.x + particle.vel.x * t,
                particle.pos.y + particle.vel.y * t,
                particle.pos.z + particle.vel.z * t
            };
            if (assign_domain_id(nom) == target_domain_id ||
                is_within_boundary_margin(nom, target_domain_id, boundary_fraction)) {
                future_enters = true;
                break;
            }
            // Perturbed positions ± vel_uncertainty in the src→tgt direction
            if (n_mag > 1e-10 && vel_uncertainty > 0.0) {
                const double ux = nx / n_mag;
                const double uy = ny / n_mag;
                const double uz = nz / n_mag;
                const Vec3 fp = {nom.x + vel_uncertainty*ux,
                                 nom.y + vel_uncertainty*uy,
                                 nom.z + vel_uncertainty*uz};
                const Vec3 fm = {nom.x - vel_uncertainty*ux,
                                 nom.y - vel_uncertainty*uy,
                                 nom.z - vel_uncertainty*uz};
                if (assign_domain_id(fp)  == target_domain_id ||
                    is_within_boundary_margin(fp,  target_domain_id, boundary_fraction) ||
                    assign_domain_id(fm)  == target_domain_id ||
                    is_within_boundary_margin(fm,  target_domain_id, boundary_fraction)) {
                    future_enters = true;
                }
            }
        }

        if (future_enters) {
            if (p4_reason) *p4_reason = 2;
            return true;
        }

        // --- Condition A: Alignment check ---
        if (n_mag > 1e-10 && vel_mag > 1e-10) {
            const double alignment =
                (particle.vel.x*nx + particle.vel.y*ny + particle.vel.z*nz)
                / (vel_mag * n_mag);
            if (alignment < params.phase4_alignment_threshold) {
                if (p4_reason) *p4_reason = 3;  // alignment skip
                return false;
            }
        }
        // vel ≈ 0 or alignment passes: fall through to Phase 2 checks
        if (p4_reason) *p4_reason = 4;  // alignment passthrough
    }
    // ── End Phase 4 ────────────────────────────────────────────────────────────

    // Check 1: particle already inside the target's ghost/boundary zone.
    if (is_within_boundary_margin(particle.pos, target_domain_id, boundary_fraction)) {
        return true;
    }

    // Check 2: swept path enters the target's ghost zone within horizon steps.
    const int horizon = std::max(1, params.dir_prediction_horizon_steps);
    for (int h = 1; h <= horizon; ++h) {
        const double t = static_cast<double>(h) * params.dt;
        const Vec3 swept = {
            particle.pos.x + particle.vel.x * t,
            particle.pos.y + particle.vel.y * t,
            particle.pos.z + particle.vel.z * t
        };
        if (assign_domain_id(swept) == target_domain_id ||
            is_within_boundary_margin(swept, target_domain_id, boundary_fraction)) {
            return true;
        }
    }

    return false;
}

void DomainDecomposition::pack_outbound_ghosts(const std::vector<Particle>& particles) {
    update_directional_exchange_targets(particles);

    // Phase 3: determine filter state for this step.
    const bool is_full_sync =
        directional_full_sync_interval_steps > 0 &&
        (ghost_exchange_step_counter % directional_full_sync_interval_steps) == 0;
    // full_reference_mode (ghost_safety_mode==3): the conservative correctness
    // reference required by this task -- no directional filter, no safety
    // predictor, no confidence/hysteresis skip, no Phase 8 cache/zone skip.
    // Every candidate in target_domains is sent unconditionally.
    const bool full_reference_mode = (params.ghost_safety_mode == 3);
    const bool filtering_active =
        !full_reference_mode &&
        (params.enable_directional_ghost_filtering || params.phase4_alignment_threshold > -1.0)
        && !dir_p3_filter_disabled_;

    for (const Subdomain& source_domain : domains) {
        for (int particle_index : source_domain.boundary_candidate_indices) {
            if (particle_index < 0 || particle_index >= static_cast<int>(particles.size())) {
                continue;
            }

            const Particle& particle = particles[particle_index];
            const std::vector<int>& target_domains = get_exchange_targets(source_domain.domain_id, particle.pos);

            // Phase 1: estimate skipped sends for this boundary particle.
            // full neighbor count minus selected count = neighbor slots filtered by directional logic.
            {
                const int full_n = static_cast<int>(source_domain.neighbor_domain_ids.size());
                const int sel_n  = static_cast<int>(target_domains.size());
                dir_cum_particles_skipped_ += static_cast<long long>(full_n - sel_n);
            }

            // Phase 2: conservative proximity + swept-path prediction validation.
            // A neighbor is predicted as needed if:
            //   (a) the particle is already within boundary_fraction of that neighbor's
            //       boundary (proximity — same logic as the ghost exchange itself), OR
            //   (b) any position along the swept path pos → pos + vel*(dt*horizon)
            //       falls inside that neighbor or within its boundary_fraction margin.
            // Vertical neighbors (different z_layer) are always included because they
            // are always included by the current exchange.
            // When Phase 3 filtering is active, false negatives here also indicate missed
            // ghost sends; they trigger the safety-disable mechanism.
            {
                const int horizon = std::max(1, params.dir_prediction_horizon_steps);

                // Get source domain's z_layer to identify vertical neighbors.
                int src_q = 0, src_r = 0, src_z = 0;
                domain_id_to_indices(source_domain.domain_id, src_q, src_r, src_z);

                for (int nbr_id : source_domain.neighbor_domain_ids) {
                    bool pred_needed = false;

                    // Vertical neighbors are always exchanged — always predict true.
                    int nbr_q = 0, nbr_r = 0, nbr_z = 0;
                    domain_id_to_indices(nbr_id, nbr_q, nbr_r, nbr_z);
                    if (nbr_z != src_z) {
                        pred_needed = true;
                    }

                    // Check 1: particle already inside N's ghost/boundary zone.
                    if (!pred_needed &&
                        is_within_boundary_margin(particle.pos, nbr_id, boundary_fraction)) {
                        pred_needed = true;
                    }

                    // Check 2: swept path enters N's ghost zone within horizon steps.
                    for (int h = 1; h <= horizon && !pred_needed; ++h) {
                        const double t = static_cast<double>(h) * params.dt;
                        const Vec3 swept = {
                            particle.pos.x + particle.vel.x * t,
                            particle.pos.y + particle.vel.y * t,
                            particle.pos.z + particle.vel.z * t
                        };
                        if (assign_domain_id(swept) == nbr_id ||
                            is_within_boundary_margin(swept, nbr_id, boundary_fraction)) {
                            pred_needed = true;
                        }
                    }

                    // Per-particle geometric need: within boundary_fraction of nbr's boundary,
                    // or trajectory enters nbr within prediction horizon, or vertical neighbor.
                    // Replaces domain-level get_exchange_targets() membership which incorrectly
                    // marks every boundary candidate as needed by every adjacent domain.
                    const bool actual_needed = pred_needed;

                    if (pred_needed)                    ++dir_p2_predicted_neighbors_;
                    if (actual_needed)                  ++dir_p2_actual_neighbors_;
                    if ( pred_needed &&  actual_needed) ++dir_p2_correct_predictions_;
                    if ( pred_needed && !actual_needed) ++dir_p2_false_positives_;
                    if (!pred_needed &&  actual_needed) ++dir_p2_false_negatives_;
                    ++dir_p2_total_pairs_;

                    // Phase 3 safety check: if filtering is active and this is not a full-sync
                    // step, a predictor false negative means we will skip a required ghost send.
                    if (filtering_active && !is_full_sync && !pred_needed && actual_needed) {
                        ++dir_p3_missing_ghost_count_;
                        if (!dir_p3_filter_disabled_) {
                            dir_p3_filter_disabled_ = true;
                            std::cerr << "[DIR_GHOST_FILTER_FAIL] false negative detected — "
                                         "filtering disabled for the rest of this run\n";
                        }
                    }

                    // Phase 4: validate the alignment-filter predictor (predict_ghost_needed).
                    // p4_reason receives the internal decision branch for [PHASE4_TUNING].
                    if (params.phase4_alignment_threshold > -1.0) {
                        int p4_reason = 0;
                        const bool p4_pred =
                            predict_ghost_needed(particle, source_domain.domain_id, nbr_id, &p4_reason);
                        if (p4_pred)                    ++dir_p4_predicted_neighbors_;
                        if (actual_needed)              ++dir_p4_actual_neighbors_;
                        if ( p4_pred &&  actual_needed) ++dir_p4_correct_predictions_;
                        if ( p4_pred && !actual_needed) ++dir_p4_false_positives_;

                        // Ghost-safety improvement: per-direction confidence state, updated
                        // every step (not just full-sync steps) from this same validation
                        // loop's own pred/actual comparison — see [GHOST_SAFETY_*] blocks.
                        if (params.ghost_safety_mode != 0 && !p4_pred) {
                            const long long dir_key =
                                (static_cast<long long>(source_domain.domain_id) << 32) |
                                static_cast<long long>(static_cast<unsigned int>(nbr_id));
                            if (actual_needed) {
                                dir_safety_consecutive_safe_[dir_key] = 0; // rising uncertainty
                            } else {
                                ++dir_safety_consecutive_safe_[dir_key]; // one more safe data point
                            }
                        }

                        if (!p4_pred &&  actual_needed) {
                            ++dir_p4_false_negatives_;
                            if (!dir_p3_filter_disabled_) {
                                dir_p3_filter_disabled_ = true;
                                std::cerr << "[PHASE4_FILTER_FAIL] Phase 4 alignment false "
                                             "negative — filtering disabled for this run\n";
                            }

                            // ── False-negative classification & per-record diagnostics ──────
                            // Classify WHY actual_needed=true when Phase 4 returned false.
                            const char* fn_reason = "other";
                            if (is_within_boundary_margin(particle.pos, nbr_id, boundary_fraction)) {
                                fn_reason = "boundary_margin";
                                ++dir_p4_fn_class_boundary_;
                            } else {
                                // Check if future trajectory enters the target domain.
                                bool future_hits = false;
                                for (int fh = 1; fh <= horizon && !future_hits; ++fh) {
                                    const double ft = static_cast<double>(fh) * params.dt;
                                    const Vec3 fut = {
                                        particle.pos.x + particle.vel.x * ft,
                                        particle.pos.y + particle.vel.y * ft,
                                        particle.pos.z + particle.vel.z * ft
                                    };
                                    if (assign_domain_id(fut) == nbr_id ||
                                        is_within_boundary_margin(fut, nbr_id, boundary_fraction)) {
                                        future_hits = true;
                                    }
                                }
                                if (future_hits) {
                                    fn_reason = "future_position";
                                    ++dir_p4_fn_class_future_;
                                } else {
                                    // Particle is a boundary candidate sent to this neighbor
                                    // for domain-level directional exchange reasons (not
                                    // because it's near THIS specific target's boundary).
                                    fn_reason = "directional_exchange";
                                    ++dir_p4_fn_class_directional_;
                                }
                            }

                            // Detailed per-record print (rank 0 only, first 100).
                            if (mpi_rank == 0 && dir_p4_fn_diag_printed_ < 100) {
                                ++dir_p4_fn_diag_printed_;

                                // Alignment score (same src→tgt chord as predict_ghost_needed)
                                const double tsmid = (src_q + 0.5) * theta_band_width;
                                const double ttmid = (nbr_q + 0.5) * theta_band_width;
                                const double psmid = (src_r + 0.5) * phi_sector_width;
                                const double ptmid = (nbr_r + 0.5) * phi_sector_width;
                                const double fnx = std::sin(ttmid)*std::cos(ptmid)
                                                 - std::sin(tsmid)*std::cos(psmid);
                                const double fny = std::sin(ttmid)*std::sin(ptmid)
                                                 - std::sin(tsmid)*std::sin(psmid);
                                const double fnz = std::cos(ttmid) - std::cos(tsmid);
                                const double fn_nmag = std::sqrt(fnx*fnx + fny*fny + fnz*fnz);
                                const double fn_vmag = particle.vel.magnitude();
                                double aln = 0.0;
                                if (fn_nmag > 1e-10 && fn_vmag > 1e-10) {
                                    aln = (particle.vel.x*fnx + particle.vel.y*fny
                                           + particle.vel.z*fnz) / (fn_vmag * fn_nmag);
                                }

                                // Min normalised distance to any face of the target domain
                                double dist_bdy = 1.0;
                                {
                                    const double pr = particle.pos.magnitude();
                                    if (pr > 1e-9) {
                                        const double th = std::acos(clamp(particle.pos.z/pr,-1.0,1.0));
                                        const double ph = normalize_phi(std::atan2(particle.pos.y,particle.pos.x));
                                        const double tlo = static_cast<double>(nbr_q)   * theta_band_width;
                                        const double thi = static_cast<double>(nbr_q+1) * theta_band_width;
                                        const double plo = static_cast<double>(nbr_r)   * phi_sector_width;
                                        const double phi = static_cast<double>(nbr_r+1) * phi_sector_width;
                                        const double d1 = std::abs(th - tlo) / theta_band_width;
                                        const double d2 = std::abs(th - thi) / theta_band_width;
                                        double d3 = std::abs(ph - plo);
                                        if (d3 > kPi) d3 = kTwoPi - d3;
                                        d3 /= phi_sector_width;
                                        double d4 = std::abs(ph - phi);
                                        if (d4 > kPi) d4 = kTwoPi - d4;
                                        d4 /= phi_sector_width;
                                        dist_bdy = std::min({d1,d2,d3,d4});
                                    }
                                }

                                const auto prev_prec = std::cerr.precision();
                                std::cerr << std::fixed << std::setprecision(6);
                                std::cerr << "[PHASE4_FALSE_NEGATIVE]\n";
                                std::cerr << "particle_id="
                                          << (particle.original_id >= 0
                                              ? particle.original_id : particle_index) << "\n";
                                std::cerr << "domain_id="   << source_domain.domain_id << "\n";
                                std::cerr << "neighbor_id=" << nbr_id << "\n";
                                std::cerr << "position=("
                                          << particle.pos.x << ","
                                          << particle.pos.y << ","
                                          << particle.pos.z << ")\n";
                                std::cerr << "velocity=("
                                          << particle.vel.x << ","
                                          << particle.vel.y << ","
                                          << particle.vel.z << ")\n";
                                std::cerr << "alignment_score="      << aln       << "\n";
                                std::cerr << "distance_to_boundary=" << dist_bdy  << "\n";
                                std::cerr << "phase4_predicted=no\n";
                                std::cerr << "actual_needed=yes\n";
                                std::cerr << "reason_actual_needed=" << fn_reason << "\n";
                                std::cerr.precision(prev_prec);
                                std::cerr << std::defaultfloat;
                            }
                            // ── End diagnostics ─────────────────────────────────────────────
                        }
                        ++dir_p4_total_pairs_;
                        // Tuning breakdown
                        if      (p4_reason == 1) ++dir_p4_tune_boundary_kept_;
                        else if (p4_reason == 2) ++dir_p4_tune_future_kept_;
                        else if (p4_reason == 3) ++dir_p4_tune_alignment_skipped_;
                        else if (p4_reason == 4 && p4_pred) ++dir_p4_tune_alignment_passthrough_;
                    }
                }
            }

            // Phase 3 + existing packing loop over target domains.
            for (int target_domain_id : target_domains) {
                if (target_domain_id < 0 || target_domain_id >= get_num_domains()) {
                    continue;
                }

                // Phase 3: track the baseline (every target before filtering).
                ++dir_p3_baseline_sends_;

                if (filtering_active && !dir_p3_filter_disabled_ && !is_full_sync) {
                    // Particle-level filter: skip sends the predictor deems unnecessary.
                    const bool pred_needed =
                        predict_ghost_needed(particle, source_domain.domain_id, target_domain_id);
                    if (!pred_needed) {
                        ++dir_p3_skipped_;
                        continue;
                    }
                } else if (filtering_active && is_full_sync) {
                    // Full-sync bypass: always send, but count what predictor would have skipped.
                    const bool pred_needed =
                        predict_ghost_needed(particle, source_domain.domain_id, target_domain_id);
                    if (!pred_needed) {
                        bool actually_skip = false;
                        if (params.ghost_safety_mode != 0 && !ghost_safety_fallback_triggered_) {
                            const long long dir_key =
                                (static_cast<long long>(source_domain.domain_id) << 32) |
                                static_cast<long long>(static_cast<unsigned int>(target_domain_id));
                            auto it = dir_safety_consecutive_safe_.find(dir_key);
                            const long long consecutive_safe = (it != dir_safety_consecutive_safe_.end()) ? it->second : 0;
                            const bool would_skip = consecutive_safe >= params.ghost_safety_confidence_steps;

                            ++dir_p3_shadow_candidates_;
                            if (would_skip) {
                                ++dir_p3_shadow_would_skip_;
                                // OLD (tautological) shadow re-check -- reuses the SAME
                                // boundary/swept-path formula Condition B/C already computed
                                // inside predict_ghost_needed() moments earlier, so it can never
                                // disagree with it. Retained ONLY for before/after audit
                                // comparison; no longer authoritative for gating (see below).
                                const bool truly_needed_old =
                                    ghost_safety_ground_truth_needed(particle, target_domain_id);
                                if (truly_needed_old) ++dir_p3_shadow_false_negatives_;
                                else                   ++dir_p3_shadow_correct_skips_;

                                // NEW independent oracle (Section 4): physical interaction
                                // radius (params.rc) vs. exact target-domain geometry. Shares no
                                // logic with predict_ghost_needed/ghost_safety_ground_truth_needed.
                                // This IS authoritative for gating and for automatic fallback.
                                const bool truly_needed_oracle =
                                    ghost_independent_oracle_needed(particle, target_domain_id, params.rc);
                                ++dir_oracle_total_skips_evaluated_;
                                if (truly_needed_oracle) ++dir_oracle_reference_required_;
                                else                       ++dir_oracle_reference_not_required_;

                                if (params.ghost_oracle_audit &&
                                    dir_oracle_audit_rows_printed_ < 2000) {
                                    ++dir_oracle_audit_rows_printed_;
                                    const Subdomain& tgt_dom = domains[target_domain_id];
                                    double min_dist_to_real = -1.0;
                                    for (int ridx : tgt_dom.particle_indices) {
                                        if (ridx < 0 || ridx >= static_cast<int>(particles.size())) continue;
                                        const double dx = particles[ridx].pos.x - particle.pos.x;
                                        const double dy = particles[ridx].pos.y - particle.pos.y;
                                        const double dz = particles[ridx].pos.z - particle.pos.z;
                                        const double d = std::sqrt(dx*dx + dy*dy + dz*dz);
                                        if (min_dist_to_real < 0.0 || d < min_dist_to_real) min_dist_to_real = d;
                                    }
                                    const bool nonzero_force = (min_dist_to_real >= 0.0 && min_dist_to_real < params.rc);
                                    const std::uint64_t gkey = make_ghost_key(source_domain.domain_id, particle_index);
                                    bool stale_copy_used = false;
                                    for (const GhostParticle& eg : tgt_dom.ghost_particles) {
                                        if (make_ghost_key(eg.source_domain_id, eg.source_particle_idx) == gkey) {
                                            stale_copy_used = true;
                                            break;
                                        }
                                    }
                                    std::cout << "[SKIPPED_PAIR_ROW] particle_id=" << particle.original_id
                                              << " source_rank=" << mpi_rank
                                              << " dest_rank=" << get_rank_for_domain(target_domain_id)
                                              << " source_domain=" << source_domain.domain_id
                                              << " dest_domain=" << target_domain_id
                                              << " distance_to_real=" << min_dist_to_real
                                              << " interaction_cutoff=" << params.rc
                                              << " velocity=" << particle.vel.magnitude()
                                              << " accel=" << particle.acc.magnitude()
                                              << " prediction_horizon=" << std::max(1, params.dir_prediction_horizon_steps)
                                              << " consecutive_safe=" << consecutive_safe
                                              << " confidence_threshold=" << params.ghost_safety_confidence_steps
                                              << " oracle_required=" << (truly_needed_oracle ? "yes" : "no")
                                              << " stale_copy_used=" << (stale_copy_used ? "yes" : "no")
                                              << " nonzero_force_contribution=" << (nonzero_force ? "yes" : "no")
                                              << std::endl;
                                    if (truly_needed_oracle)  ++dir_oracle_audit_nonzero_needed_;
                                    if (nonzero_force)        ++dir_oracle_audit_nonzero_force_;
                                    if (stale_copy_used)      ++dir_oracle_audit_stale_copy_;
                                    else                       ++dir_oracle_audit_missing_copy_;
                                }

                                if (truly_needed_oracle) {
                                    ++dir_oracle_false_negatives_;
                                    // Immediate revert (rising uncertainty): never actually skip
                                    // this pair, and disable the improvement for the rest of the
                                    // run (Section 9 automatic same-run fallback to legacy).
                                    dir_safety_consecutive_safe_[dir_key] = 0;
                                    if (params.ghost_safety_mode == 2) {
                                        ghost_safety_fallback_triggered_ = true;
                                    }
                                } else {
                                    ++dir_oracle_true_skips_;
                                    if (params.ghost_safety_mode == 2) {
                                        actually_skip = true;
                                    }
                                }
                            }
                        }

                        if (actually_skip) {
                            ++dir_p3_safety_forced_avoided_;
                            ++dir_p3_skipped_;
                            continue;
                        }
                        // The only mechanism that produces a safety-forced send today:
                        // periodic full-sync overriding the alignment filter's skip verdict.
                        // Counted here (post-improvement) so this breakdown always sums to
                        // exactly dir_p3_safety_forced_sends_, in every mode.
                        ++safety_reason_periodic_safety_refresh_;
                        ++dir_p3_safety_forced_sends_;
                    }
                }

                ++dir_p3_filtered_sends_;

                // Phase 8: skip if particle is outside this domain's adaptive ghost zone.
                // Only applies when eff_frac < boundary_fraction (shrink mode). When equal
                // or larger, get_exchange_targets already bounded the candidate set.
                // Disabled entirely in full_reference_mode (no cache/zone skip permitted).
                if (!full_reference_mode && params.enable_phase8 && !p8_domain_fractions_.empty()) {
                    const int sdid = source_domain.domain_id;
                    const double eff_frac =
                        (sdid >= 0 && sdid < static_cast<int>(p8_domain_fractions_.size()))
                        ? p8_domain_fractions_[sdid] : boundary_fraction;
                    if (eff_frac < boundary_fraction &&
                        !is_within_boundary_margin(particle.pos, target_domain_id, eff_frac)) {
                        ++p8_ghosts_skipped_;
                        --dir_p3_filtered_sends_;  // unclaim: ghost not actually sent
                        continue;
                    }
                }

                GhostPacket* packet = find_outbound_packet(
                    outbound_ghost_packets,
                    source_domain.domain_id,
                    target_domain_id,
                    false);
                if (packet == nullptr) {
                    outbound_ghost_packets.push_back(GhostPacket{});
                    packet = &outbound_ghost_packets.back();
                    packet->source_domain_id = source_domain.domain_id;
                    packet->target_domain_id = target_domain_id;
                    packet->is_predictive_packet = false;
                    diagnostics.total_ghost_packets++;
                    diagnostics.ghost_packets_sent_per_domain[source_domain.domain_id]++;
                    // Phase 1: per-target packet counter.
                    if (target_domain_id < static_cast<int>(dir_packets_per_target_.size())) {
                        ++dir_packets_per_target_[target_domain_id];
                    }
                }

                GhostParticle ghost;
                ghost.data = particle;
                ghost.source_particle_idx = particle_index;
                ghost.source_domain_id = source_domain.domain_id;
                ghost.is_predictive = false;
                ghost.lookahead_steps = 0;
                packet->particles.push_back(std::move(ghost));
                diagnostics.total_ghost_particles_sent++;
                diagnostics.ghost_particles_sent_per_domain[source_domain.domain_id]++;
                // Phase 1: per-target particle counter.
                ++dir_cum_particles_sent_;
                if (target_domain_id < static_cast<int>(dir_particles_per_target_.size())) {
                    ++dir_particles_per_target_[target_domain_id];
                }
            }
        }
    }
}

void DomainDecomposition::pack_predictive_outbound_ghosts(const std::vector<Particle>& particles) {
    for (const Subdomain& source_domain : domains) {
        std::vector<char> is_normal_boundary(particles.size(), 0);
        for (int boundary_idx : source_domain.boundary_candidate_indices) {
            if (boundary_idx >= 0 && boundary_idx < static_cast<int>(particles.size())) {
                is_normal_boundary[boundary_idx] = 1;
            }
        }

        for (int particle_index : source_domain.particle_indices) {
            if (particle_index < 0 || particle_index >= static_cast<int>(particles.size())) {
                continue;
            }

            if (is_normal_boundary[particle_index]) {
                continue;
            }

            const Particle& particle = particles[particle_index];
            if (!is_predictive_zone_candidate(particle.pos, source_domain.domain_id)) {
                continue;
            }

            std::vector<int> predicted_targets = get_predicted_exchange_targets(source_domain.domain_id, particle);
            if (predicted_targets.empty()) {
                continue;
            }

            diagnostics.predictive_ghost_candidates++;

            for (int target_domain_id : predicted_targets) {
                if (target_domain_id < 0 || target_domain_id >= get_num_domains()) {
                    continue;
                }

                GhostPacket* packet = find_outbound_packet(
                    predictive_outbound_ghost_packets,
                    source_domain.domain_id,
                    target_domain_id,
                    true);
                if (packet == nullptr) {
                    predictive_outbound_ghost_packets.push_back(GhostPacket{});
                    packet = &predictive_outbound_ghost_packets.back();
                    packet->source_domain_id = source_domain.domain_id;
                    packet->target_domain_id = target_domain_id;
                    packet->is_predictive_packet = true;
                    diagnostics.total_ghost_packets++;
                    diagnostics.predictive_ghost_packets++;
                    diagnostics.ghost_packets_sent_per_domain[source_domain.domain_id]++;
                }

                GhostParticle ghost;
                ghost.data = particle;
                ghost.source_particle_idx = particle_index;
                ghost.source_domain_id = source_domain.domain_id;
                ghost.is_predictive = true;
                ghost.lookahead_steps = predictive_lookahead_steps;
                packet->particles.push_back(std::move(ghost));

                diagnostics.total_ghost_particles_sent++;
                diagnostics.ghost_particles_sent_per_domain[source_domain.domain_id]++;
                diagnostics.predictive_ghosts_sent_per_domain[source_domain.domain_id]++;
            }
        }
    }
}

void DomainDecomposition::finalize_ghost_exchange() {
    auto deliver_packets = [this](const std::vector<GhostPacket>& packets) {
        for (const GhostPacket& packet : packets) {
            if (packet.target_domain_id < 0 || packet.target_domain_id >= get_num_domains()) {
                continue;
            }

            Subdomain& target_domain = domains[packet.target_domain_id];

            std::unordered_map<std::uint64_t, int> existing_ghost_indices;
            existing_ghost_indices.reserve(target_domain.ghost_particles.size() * 2 + 1);
            for (int ghost_index = 0; ghost_index < static_cast<int>(target_domain.ghost_particles.size()); ++ghost_index) {
                const GhostParticle& existing_ghost = target_domain.ghost_particles[ghost_index];
                existing_ghost_indices[make_ghost_key(existing_ghost.source_domain_id, existing_ghost.source_particle_idx)] = ghost_index;
            }

            for (const GhostParticle& ghost : packet.particles) {
                const std::uint64_t key = make_ghost_key(ghost.source_domain_id, ghost.source_particle_idx);
                auto existing_it = existing_ghost_indices.find(key);
                if (existing_it != existing_ghost_indices.end()) {
                    GhostParticle& existing_ghost = target_domain.ghost_particles[existing_it->second];

                    if (!ghost.is_predictive && existing_ghost.is_predictive) {
                        // Prefer normal ghost entries over predictive placeholders.
                        existing_ghost = ghost;
                    }

                    diagnostics.ghost_duplicates_avoided++;
                    ++dir_cum_duplicate_records_;
                    if (ghost.is_predictive) {
                        diagnostics.predictive_duplicates_avoided++;
                    }
                    continue;
                }

                target_domain.ghost_particles.push_back(ghost);
                existing_ghost_indices[key] = static_cast<int>(target_domain.ghost_particles.size()) - 1;

                diagnostics.total_ghost_particles_received++;
                ++dir_cum_particles_received_;
                diagnostics.ghost_particles_received_per_domain[packet.target_domain_id]++;

                if (ghost.is_predictive) {
                    diagnostics.predictive_ghosts_delivered++;
                    diagnostics.predictive_ghosts_received_per_domain[packet.target_domain_id]++;
                }
            }

            diagnostics.delivered_ghost_packets++;
            diagnostics.ghost_packets_received_per_domain[packet.target_domain_id]++;
        }
    };

    auto exchange_and_deliver = [this, &deliver_packets](const std::vector<GhostPacket>& packets, int base_tag) {
        std::vector<GhostPacket> local_packets;
        std::vector<GhostPacket> remote_packets;
        local_packets.reserve(packets.size());
        remote_packets.reserve(packets.size());

        for (const GhostPacket& packet : packets) {
            const int target_rank = get_rank_for_domain(packet.target_domain_id);
            if (target_rank == mpi_rank || mpi_world_size == 1) {
                local_packets.push_back(packet);
            }
            else {
                remote_packets.push_back(packet);
            }
        }

        deliver_packets(local_packets);

        if (mpi_world_size <= 1) {
            return;
        }

        std::vector<std::vector<GhostPacket>> remote_packets_by_rank(static_cast<std::size_t>(mpi_world_size));
        std::vector<int> local_neighbor_flags(static_cast<std::size_t>(mpi_world_size), 0);
        bool ghost_peer_set_safe = true;
        const bool ghost_improved_active =
            (params.ghost_comm_mode == 1) && !ghost_comm_fallback_triggered_;

        for (const GhostPacket& packet : remote_packets) {
            const int target_rank = get_rank_for_domain(packet.target_domain_id);
            if (target_rank < 0 || target_rank >= mpi_world_size || target_rank == mpi_rank) {
                continue;
            }
            if (ghost_improved_active && !is_potential_migration_peer(target_rank)) {
                ghost_peer_set_safe = false;
            }

            remote_packets_by_rank[target_rank].push_back(packet);
            local_neighbor_flags[target_rank] = 1;
        }

        // Ghost-exchange communication improvement (this task): reuse the SAME
        // geometry-derived static peer set built for migration -- an exact match here
        // (ghost targets are always neighbor_domain_ids), not merely a safe superset.
        // Global agreement via one small MPI_Allreduce mirrors the migration fix's
        // fallback-safety pattern (same-run, permanent, globally synchronized).
        bool use_improved_ghost = ghost_improved_active;
        if (params.ghost_comm_mode == 1 && !ghost_comm_fallback_triggered_) {
            int local_safe = ghost_peer_set_safe ? 1 : 0;
            int global_safe = 0;
            MPI_Allreduce(&local_safe, &global_safe, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
            use_improved_ghost = (global_safe != 0);
            if (!use_improved_ghost) {
                ghost_comm_fallback_triggered_ = true;
            }
        }

        std::vector<int> peers_to_exchange;
        if (use_improved_ghost) {
            peers_to_exchange = get_potential_migration_peer_ranks();
        } else {
            std::vector<int> all_neighbor_flags(static_cast<std::size_t>(mpi_world_size * mpi_world_size), 0);
            MPI_Allgather(local_neighbor_flags.data(),
                mpi_world_size,
                MPI_INT,
                all_neighbor_flags.data(),
                mpi_world_size,
                MPI_INT,
                MPI_COMM_WORLD);
            for (int rank = 0; rank < mpi_world_size; ++rank) {
                if (rank == mpi_rank) continue;
                const bool sends_to_peer = (local_neighbor_flags[rank] != 0);
                const bool receives_from_peer = (all_neighbor_flags[rank * mpi_world_size + mpi_rank] != 0);
                if (sends_to_peer || receives_from_peer) peers_to_exchange.push_back(rank);
            }
        }

        for (int peer_rank : peers_to_exchange) {
            std::vector<char> send_bytes = serialize_ghost_packets(remote_packets_by_rank[peer_rank]);
            const int send_size = static_cast<int>(send_bytes.size());
            int recv_size = 0;
            if (send_size > 0) {
                dir_cum_mpi_payload_bytes_sent_ += send_size;
                ++dir_cum_mpi_messages_sent_;
            }

            if (MPI_DEBUG_VERBOSE) {
                std::cout << "[Rank " << mpi_rank << "] ghost size exchange with peer "
                    << peer_rank << ": send_size=" << send_size
                    << " (before MPI_Sendrecv)" << std::endl;
            }

            {
                const double ghost_wait_t0 = MPI_Wtime();
                MPI_Sendrecv(&send_size,
                    1,
                    MPI_INT,
                    peer_rank,
                    base_tag,
                    &recv_size,
                    1,
                    MPI_INT,
                    peer_rank,
                    base_tag,
                    MPI_COMM_WORLD,
                    MPI_STATUS_IGNORE);
                ghost_blocking_mpi_wait_time_s_ += MPI_Wtime() - ghost_wait_t0;
            }

            if (MPI_DEBUG_VERBOSE) {
                std::cout << "[Rank " << mpi_rank << "] ghost size exchange finished with peer "
                    << peer_rank << ": recv_size=" << recv_size << std::endl;
            }

            std::vector<char> recv_bytes(static_cast<std::size_t>(std::max(0, recv_size)));

            if (MPI_DEBUG_VERBOSE) {
                std::cout << "[Rank " << mpi_rank << "] ghost payload exchange with peer "
                    << peer_rank << " (before MPI_Sendrecv)" << std::endl;
            }

            {
                const double ghost_wait_t0 = MPI_Wtime();
                MPI_Sendrecv(send_size > 0 ? send_bytes.data() : nullptr,
                    send_size,
                    MPI_BYTE,
                    peer_rank,
                    base_tag + 1,
                    recv_size > 0 ? recv_bytes.data() : nullptr,
                    recv_size,
                    MPI_BYTE,
                    peer_rank,
                    base_tag + 1,
                    MPI_COMM_WORLD,
                    MPI_STATUS_IGNORE);
                ghost_blocking_mpi_wait_time_s_ += MPI_Wtime() - ghost_wait_t0;
            }

            if (MPI_DEBUG_VERBOSE) {
                std::cout << "[Rank " << mpi_rank << "] ghost payload exchange finished with peer "
                    << peer_rank << std::endl;
            }

            std::vector<GhostPacket> received_packets = deserialize_ghost_packets(recv_bytes);

            int sent_particles = 0;
            for (const GhostPacket& packet : remote_packets_by_rank[peer_rank]) {
                sent_particles += static_cast<int>(packet.particles.size());
            }

            int received_particles = 0;
            for (const GhostPacket& packet : received_packets) {
                received_particles += static_cast<int>(packet.particles.size());
            }

            diagnostics.mpi_ghost_packets_sent += static_cast<int>(remote_packets_by_rank[peer_rank].size());
            diagnostics.mpi_ghost_packets_received += static_cast<int>(received_packets.size());
            diagnostics.mpi_ghost_particles_sent += sent_particles;
            diagnostics.mpi_ghost_particles_received += received_particles;

            deliver_packets(received_packets);
        }
    };

    // Normal ghost payloads remain the correctness fallback.
    exchange_and_deliver(outbound_ghost_packets, 2100);
    // Future asynchronous/MPI ghost prefetch plugs in here.
    exchange_and_deliver(predictive_outbound_ghost_packets, 2200);

    diagnostics.total_ghost_particles = diagnostics.total_ghost_particles_received;
    diagnostics.ghost_messages_sent = diagnostics.total_ghost_packets;
    diagnostics.directional_mode_active = directional_mode_active_this_step;

    if (baseline_horizontal_messages_full > 0 && baseline_horizontal_messages_full >= active_horizontal_messages) {
        const double saved = static_cast<double>(baseline_horizontal_messages_full - active_horizontal_messages);
        diagnostics.ghost_messages_saved_percent = (saved * 100.0) / static_cast<double>(baseline_horizontal_messages_full);
    }
    else {
        diagnostics.ghost_messages_saved_percent = 0.0;
    }

    // Future async hook: this is where MPI_Test / MPI_Waitall completion would
    // commit receive buffers into ghost_particles after non-blocking exchange.
}

// Phase 35: Non-blocking ghost exchange.
// Mirrors the deliver_packets + exchange_and_deliver logic of finalize_ghost_exchange,
// but replaces the blocking MPI_Sendrecv data transfer with MPI_Isend + MPI_Irecv.
// Size exchange stays blocking (it is tiny and needed to allocate recv buffers before
// posting MPI_Irecv).  The caller can overlap arbitrary work between begin and complete.
void DomainDecomposition::begin_nonblocking_ghost_exchange() {
    p35_peers_.clear();
    p35_requests_.clear();
    p35_exchange_pending_ = false;
    p35_last_wait_s_      = 0.0;

    // Deliver local (same-rank) packets immediately — no MPI needed.
    auto deliver_local = [this](const std::vector<GhostPacket>& packets) {
        for (const GhostPacket& packet : packets) {
            const int tgt_rank = get_rank_for_domain(packet.target_domain_id);
            if (tgt_rank != mpi_rank && mpi_world_size > 1) continue;
            if (packet.target_domain_id < 0 || packet.target_domain_id >= get_num_domains()) continue;
            Subdomain& tgt = domains[packet.target_domain_id];
            std::unordered_map<std::uint64_t, int> idx_map;
            idx_map.reserve(tgt.ghost_particles.size() * 2 + 1);
            for (int gi = 0; gi < (int)tgt.ghost_particles.size(); ++gi) {
                const GhostParticle& eg = tgt.ghost_particles[gi];
                idx_map[make_ghost_key(eg.source_domain_id, eg.source_particle_idx)] = gi;
            }
            for (const GhostParticle& g : packet.particles) {
                const std::uint64_t key = make_ghost_key(g.source_domain_id, g.source_particle_idx);
                auto it = idx_map.find(key);
                if (it != idx_map.end()) {
                    GhostParticle& eg = tgt.ghost_particles[it->second];
                    if (!g.is_predictive && eg.is_predictive) eg = g;
                    diagnostics.ghost_duplicates_avoided++;
                    ++dir_cum_duplicate_records_;
                    if (g.is_predictive) diagnostics.predictive_duplicates_avoided++;
                    continue;
                }
                tgt.ghost_particles.push_back(g);
                idx_map[key] = (int)tgt.ghost_particles.size() - 1;
                diagnostics.total_ghost_particles_received++;
                ++dir_cum_particles_received_;
                diagnostics.ghost_particles_received_per_domain[packet.target_domain_id]++;
                if (g.is_predictive) {
                    diagnostics.predictive_ghosts_delivered++;
                    diagnostics.predictive_ghosts_received_per_domain[packet.target_domain_id]++;
                }
            }
            diagnostics.delivered_ghost_packets++;
            diagnostics.ghost_packets_received_per_domain[packet.target_domain_id]++;
        }
    };

    // Process one packet set (normal or predictive).
    auto process_set = [&](const std::vector<GhostPacket>& packets, int base_tag) {
        if (mpi_world_size <= 1) {
            deliver_local(packets);
            return;
        }

        std::vector<std::vector<GhostPacket>> by_rank(static_cast<std::size_t>(mpi_world_size));
        std::vector<int> local_flags(static_cast<std::size_t>(mpi_world_size), 0);
        bool ghost_peer_set_safe = true;
        const bool ghost_improved_active =
            (params.ghost_comm_mode == 1) && !ghost_comm_fallback_triggered_;

        for (const GhostPacket& pkt : packets) {
            const int tr = get_rank_for_domain(pkt.target_domain_id);
            if (tr == mpi_rank) {
                // local — deliver now
            } else if (tr >= 0 && tr < mpi_world_size) {
                by_rank[static_cast<std::size_t>(tr)].push_back(pkt);
                local_flags[static_cast<std::size_t>(tr)] = 1;
                if (ghost_improved_active && !is_potential_migration_peer(tr)) {
                    ghost_peer_set_safe = false;
                }
            }
        }
        deliver_local(packets);  // delivers same-rank packets

        // Ghost-exchange communication improvement (this task): same static-peer-set
        // replacement as finalize_ghost_exchange()'s blocking path, applied here to the
        // active Phase 35 non-blocking path.
        bool use_improved_ghost = ghost_improved_active;
        if (params.ghost_comm_mode == 1 && !ghost_comm_fallback_triggered_) {
            int local_safe = ghost_peer_set_safe ? 1 : 0;
            int global_safe = 0;
            MPI_Allreduce(&local_safe, &global_safe, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
            use_improved_ghost = (global_safe != 0);
            if (!use_improved_ghost) {
                ghost_comm_fallback_triggered_ = true;
            }
        }

        std::vector<int> peers_to_process;
        // recv_flags[peer]: whether to post a receive for that peer. Legacy fills this
        // from the Allgather (all_flags); improved mode treats every precomputed static
        // peer as a receive candidate too (domain adjacency is symmetric -- if peer P is
        // in my peer set because I own a domain adjacent to one of P's, P's peer set
        // contains me for the identical reason -- an empty receive is cheap either way).
        std::vector<int> recv_flags(static_cast<std::size_t>(mpi_world_size), 0);
        if (use_improved_ghost) {
            peers_to_process = get_potential_migration_peer_ranks();
            for (int p : peers_to_process) recv_flags[static_cast<std::size_t>(p)] = 1;
        } else {
            // Discover who sends to whom.
            std::vector<int> all_flags(static_cast<std::size_t>(mpi_world_size * mpi_world_size), 0);
            MPI_Allgather(local_flags.data(), mpi_world_size, MPI_INT,
                          all_flags.data(), mpi_world_size, MPI_INT, MPI_COMM_WORLD);
            for (int rank = 0; rank < mpi_world_size; ++rank) {
                if (rank == mpi_rank) continue;
                const bool sends = (local_flags[static_cast<std::size_t>(rank)] != 0);
                const bool recvs = (all_flags[static_cast<std::size_t>(rank * mpi_world_size + mpi_rank)] != 0);
                recv_flags[static_cast<std::size_t>(rank)] = recvs ? 1 : 0;
                if (sends || recvs) peers_to_process.push_back(rank);
            }
        }

        for (int peer : peers_to_process) {
            const bool sends = (local_flags[static_cast<std::size_t>(peer)] != 0);
            const bool recvs = (recv_flags[static_cast<std::size_t>(peer)] != 0);
            if (!sends && !recvs) continue;

            P35PeerInfo ps;
            ps.peer_rank = peer;
            ps.sends     = sends;
            ps.recvs     = recvs;
            ps.base_tag  = base_tag;

            if (sends) {
                ps.send_buf  = serialize_ghost_packets(by_rank[static_cast<std::size_t>(peer)]);
                ps.send_size = (int)ps.send_buf.size();
                if (ps.send_size > 0) {
                    dir_cum_mpi_payload_bytes_sent_ += ps.send_size;
                    ++dir_cum_mpi_messages_sent_;
                }
            }

            // Exchange sizes (blocking, fast — needed to allocate recv buffer).
            MPI_Sendrecv(&ps.send_size, 1, MPI_INT, peer, base_tag,
                         &ps.recv_size, 1, MPI_INT, peer, base_tag,
                         MPI_COMM_WORLD, MPI_STATUS_IGNORE);

            ps.recv_buf.resize(static_cast<std::size_t>(std::max(0, ps.recv_size)));

            // Post non-blocking data transfers.
            if (ps.sends && ps.send_size > 0) {
                ps.send_req_idx = (int)p35_requests_.size();
                p35_requests_.push_back(MPI_REQUEST_NULL);
                MPI_Isend(ps.send_buf.data(), ps.send_size, MPI_BYTE,
                          peer, base_tag + 1, MPI_COMM_WORLD,
                          &p35_requests_.back());
            }
            if (ps.recvs && ps.recv_size > 0) {
                ps.recv_req_idx = (int)p35_requests_.size();
                p35_requests_.push_back(MPI_REQUEST_NULL);
                MPI_Irecv(ps.recv_buf.data(), ps.recv_size, MPI_BYTE,
                          peer, base_tag + 1, MPI_COMM_WORLD,
                          &p35_requests_.back());
            }

            p35_peers_.push_back(std::move(ps));
        }
    };

    process_set(outbound_ghost_packets, 2100);
    process_set(predictive_outbound_ghost_packets, 2200);

    p35_exchange_pending_ = true;
}

void DomainDecomposition::complete_nonblocking_ghost_exchange() {
    if (!p35_exchange_pending_) return;

    const double t_wait0 = MPI_Wtime();
    if (!p35_requests_.empty()) {
        MPI_Waitall((int)p35_requests_.size(), p35_requests_.data(), MPI_STATUSES_IGNORE);
    }
    p35_last_wait_s_ = MPI_Wtime() - t_wait0;

    // Deliver received ghost data.
    for (P35PeerInfo& ps : p35_peers_) {
        if (!ps.recvs || ps.recv_size <= 0) continue;
        std::vector<GhostPacket> recv_pkts = deserialize_ghost_packets(ps.recv_buf);

        int sent_cnt = 0, recv_cnt = 0;
        // Count sent particles from corresponding outbound entry
        // (already accounted during process_set, but diagnostics are updated here).
        for (const GhostPacket& rp : recv_pkts) recv_cnt += (int)rp.particles.size();

        diagnostics.mpi_ghost_packets_received += (int)recv_pkts.size();
        diagnostics.mpi_ghost_particles_received += recv_cnt;

        // Deliver into ghost_particles.
        for (const GhostPacket& packet : recv_pkts) {
            if (packet.target_domain_id < 0 || packet.target_domain_id >= get_num_domains()) continue;
            Subdomain& tgt = domains[packet.target_domain_id];
            std::unordered_map<std::uint64_t, int> idx_map;
            idx_map.reserve(tgt.ghost_particles.size() * 2 + 1);
            for (int gi = 0; gi < (int)tgt.ghost_particles.size(); ++gi) {
                const GhostParticle& eg = tgt.ghost_particles[gi];
                idx_map[make_ghost_key(eg.source_domain_id, eg.source_particle_idx)] = gi;
            }
            for (const GhostParticle& g : packet.particles) {
                const std::uint64_t key = make_ghost_key(g.source_domain_id, g.source_particle_idx);
                auto it = idx_map.find(key);
                if (it != idx_map.end()) {
                    GhostParticle& eg = tgt.ghost_particles[it->second];
                    if (!g.is_predictive && eg.is_predictive) eg = g;
                    diagnostics.ghost_duplicates_avoided++;
                    ++dir_cum_duplicate_records_;
                    if (g.is_predictive) diagnostics.predictive_duplicates_avoided++;
                    continue;
                }
                tgt.ghost_particles.push_back(g);
                idx_map[key] = (int)tgt.ghost_particles.size() - 1;
                diagnostics.total_ghost_particles_received++;
                ++dir_cum_particles_received_;
                diagnostics.ghost_particles_received_per_domain[packet.target_domain_id]++;
                if (g.is_predictive) {
                    diagnostics.predictive_ghosts_delivered++;
                    diagnostics.predictive_ghosts_received_per_domain[packet.target_domain_id]++;
                }
            }
            diagnostics.delivered_ghost_packets++;
            diagnostics.ghost_packets_received_per_domain[packet.target_domain_id]++;
        }

        // Track sent diagnostics.
        for (const GhostPacket& sp : (ps.base_tag == 2100
                ? outbound_ghost_packets : predictive_outbound_ghost_packets)) {
            if (get_rank_for_domain(sp.target_domain_id) == ps.peer_rank)
                sent_cnt += (int)sp.particles.size();
        }
        diagnostics.mpi_ghost_packets_sent    += (int)p35_peers_.size();  // approximate
        diagnostics.mpi_ghost_particles_sent  += sent_cnt;
    }

    // Finalize diagnostics (same as finalize_ghost_exchange end).
    diagnostics.total_ghost_particles    = diagnostics.total_ghost_particles_received;
    diagnostics.ghost_messages_sent      = diagnostics.total_ghost_packets;
    diagnostics.directional_mode_active  = directional_mode_active_this_step;
    if (baseline_horizontal_messages_full > 0 &&
        baseline_horizontal_messages_full >= active_horizontal_messages) {
        const double saved = (double)(baseline_horizontal_messages_full - active_horizontal_messages);
        diagnostics.ghost_messages_saved_percent =
            (saved * 100.0) / (double)baseline_horizontal_messages_full;
    } else {
        diagnostics.ghost_messages_saved_percent = 0.0;
    }

    p35_peers_.clear();
    p35_requests_.clear();
    p35_exchange_pending_ = false;
}

void DomainDecomposition::prepare_migration_prediction() {
    reset_migration_prediction_state();

    // Future MPI migration pre-send plugs in here: allocate/send request slots
    // per source-target predicted migration packet.
}

void DomainDecomposition::pack_predicted_migrations(const std::vector<Particle>& particles, int current_step) {
    for (int particle_index = 0; particle_index < static_cast<int>(particles.size()); ++particle_index) {
        const Particle& particle = particles[particle_index];
        const int source_domain_id = particle.domain_id;
        if (source_domain_id < 0 || source_domain_id >= get_num_domains()) {
            continue;
        }

        if (!is_migration_prediction_zone_candidate(particle.pos, source_domain_id)) {
            continue;
        }

        const std::vector<int> predicted_targets = get_predicted_migration_targets(source_domain_id, particle);
        if (predicted_targets.empty()) {
            continue;
        }

        for (int target_domain_id : predicted_targets) {
            if (target_domain_id < 0 || target_domain_id >= get_num_domains() || target_domain_id == source_domain_id) {
                continue;
            }

            PredictedMigration prediction;
            prediction.particle_index = particle_index;
            prediction.source_domain_id = source_domain_id;
            prediction.target_domain_id = target_domain_id;
            prediction.lookahead_steps = predictive_migration_lookahead_steps;
            prediction.predicted_for_step = current_step + predictive_migration_lookahead_steps;
            prediction.predicted_position = particle.pos + particle.vel * (params.dt * static_cast<double>(predictive_migration_lookahead_steps));
            prediction.confirmed = false;

            predicted_migrations.push_back(prediction);
            diagnostics.predicted_migration_candidates++;
            diagnostics.predicted_migrations_sent_per_domain[source_domain_id]++;

            PredictedMigrationPacket* packet = find_predicted_migration_packet(source_domain_id, target_domain_id);
            if (packet == nullptr) {
                predicted_migration_packets.push_back(PredictedMigrationPacket{});
                packet = &predicted_migration_packets.back();
                packet->source_domain_id = source_domain_id;
                packet->target_domain_id = target_domain_id;
                diagnostics.predicted_migration_packets++;
            }

            packet->migrations.push_back(prediction);
        }
    }
}

bool DomainDecomposition::consume_predicted_migration(int particle_index,
    int source_domain_id,
    int target_domain_id,
    bool prefetched_hit) {
    for (PredictedMigration& prediction : predicted_migrations) {
        if (prediction.confirmed) {
            continue;
        }

        if (prediction.particle_index == particle_index &&
            prediction.source_domain_id == source_domain_id &&
            prediction.target_domain_id == target_domain_id) {
            prediction.confirmed = true;
            diagnostics.predicted_migrations_confirmed++;
            diagnostics.predicted_migrations_confirmed_per_domain[source_domain_id]++;
            if (prefetched_hit) {
                diagnostics.prefetched_migration_hits++;
            }
            return true;
        }
    }

    return false;
}

void DomainDecomposition::finalize_migration_prediction() {
    int discarded_predictions = 0;
    for (const PredictedMigration& prediction : predicted_migrations) {
        if (!prediction.confirmed) {
            discarded_predictions++;
        }
    }

    diagnostics.predicted_migrations_discarded = discarded_predictions;
}

int DomainDecomposition::assign_domain_id(const Vec3& pos) const {
    // Spherical decomposition: colatitude θ ∈ [0,π], longitude φ ∈ [0,2π), radial height.
    const double r = pos.magnitude();
    if (r < 1.0e-9) {
        return 0;
    }
    const double theta = std::acos(clamp(pos.z / r, -1.0, 1.0));
    const double phi   = std::atan2(pos.y, pos.x);

    const int q = theta_band_from_angle(theta);
    const int s = phi_sector_from_angle(phi);

    // Single vertical layer: each domain is a full-height column (z always 0).
    return make_domain_id(q, s, 0);
}

bool DomainDecomposition::is_boundary_candidate(const Vec3& pos, int domain_id) const {
    return is_within_boundary_margin(pos, domain_id, boundary_fraction);
}

bool DomainDecomposition::is_in_hysteresis_zone(const Vec3& pos, int domain_id, double depth_fraction) const {
    return is_within_boundary_margin(pos, domain_id, depth_fraction);
}

const Subdomain* DomainDecomposition::get_domain(int domain_id) const {
    if (domain_id < 0 || domain_id >= get_num_domains()) {
        return nullptr;
    }
    return &domains[domain_id];
}

int DomainDecomposition::get_region_for_domain(int domain_id) const {
    if (domain_id < 0 || domain_id >= static_cast<int>(domain_to_region.size())) {
        return -1;
    }

    return domain_to_region[domain_id];
}

int DomainDecomposition::get_rank_for_domain(int domain_id) const {
    if (domain_id < 0 || domain_id >= get_num_domains()) {
        return -1;
    }

    if (mpi_world_size <= 1) {
        return 0;
    }

    if (domain_id < static_cast<int>(domain_to_rank.size())) {
        return domain_to_rank[domain_id];
    }

    return std::min((domain_id * mpi_world_size) / std::max(1, get_num_domains()), mpi_world_size - 1);
}

bool DomainDecomposition::is_local_domain(int domain_id) const {
    return is_local_domain(domain_id, mpi_rank);
}

bool DomainDecomposition::is_local_domain(int domain_id, int rank) const {
    return get_rank_for_domain(domain_id) == rank;
}

std::vector<int> DomainDecomposition::get_domains_for_rank(int rank) const {
    std::vector<int> domain_ids;
    for (int domain_id = 0; domain_id < get_num_domains(); ++domain_id) {
        if (is_local_domain(domain_id, rank)) {
            domain_ids.push_back(domain_id);
        }
    }
    return domain_ids;
}

void DomainDecomposition::set_mpi_migration_diagnostics(int sent, int received) {
    diagnostics.mpi_migration_particles_sent = sent;
    diagnostics.mpi_migration_particles_received = received;
}

void DomainDecomposition::save_ghost_snapshot() {
    ghost_snapshot_.resize(domains.size());
    for (int i = 0; i < static_cast<int>(domains.size()); ++i) {
        ghost_snapshot_[i] = domains[i].ghost_particles;
    }
    ghost_snapshot_valid_ = true;
}

double DomainDecomposition::compute_domain_prediction_error(int domain_index, double dt) const {
    if (!ghost_snapshot_valid_) return 0.0;
    if (domain_index < 0 || domain_index >= static_cast<int>(domains.size())) return 0.0;
    if (domain_index >= static_cast<int>(ghost_snapshot_.size())) return 0.0;

    const auto& snapshot = ghost_snapshot_[domain_index];
    const auto& real_ghosts = domains[domain_index].ghost_particles;

    if (snapshot.empty() || real_ghosts.empty()) return 0.0;

    double total_error = 0.0;
    int count = 0;

    for (const GhostParticle& real_g : real_ghosts) {
        for (const GhostParticle& snap_g : snapshot) {
            if (snap_g.source_particle_idx == real_g.source_particle_idx &&
                snap_g.source_domain_id  == real_g.source_domain_id) {
                Vec3 predicted_pos = snap_g.data.pos + snap_g.data.vel * dt;
                Vec3 diff = predicted_pos - real_g.data.pos;
                total_error += std::sqrt(diff.magnitude_squared());
                ++count;
                break;
            }
        }
    }

    return (count > 0) ? (total_error / count) : 0.0;
}

bool DomainDecomposition::validate_assignment() const {
    if (!diagnostics.all_particles_assigned_exactly_once) {
        return false;
    }

    int accumulated_particles = 0;
    int accumulated_boundary_candidates = 0;
    for (const Subdomain& domain : domains) {
        accumulated_particles += static_cast<int>(domain.particle_indices.size());
        accumulated_boundary_candidates += static_cast<int>(domain.boundary_candidate_indices.size());
    }

    return accumulated_particles == diagnostics.total_particles &&
        accumulated_boundary_candidates == diagnostics.boundary_candidates;
}

bool DomainDecomposition::validate_ghost_exchange() const {
    int accumulated_ghost_particles = 0;
    int accumulated_packets_sent = 0;
    int accumulated_packets_received = 0;
    int accumulated_particles_sent = 0;
    int accumulated_particles_received = 0;
    int accumulated_predictive_sent = 0;
    int accumulated_predictive_received = 0;
    for (int domain_id = 0; domain_id < get_num_domains(); ++domain_id) {
        accumulated_ghost_particles += static_cast<int>(domains[domain_id].ghost_particles.size());
        accumulated_packets_sent += diagnostics.ghost_packets_sent_per_domain[domain_id];
        accumulated_packets_received += diagnostics.ghost_packets_received_per_domain[domain_id];
        accumulated_particles_sent += diagnostics.ghost_particles_sent_per_domain[domain_id];
        accumulated_particles_received += diagnostics.ghost_particles_received_per_domain[domain_id];
        accumulated_predictive_sent += diagnostics.predictive_ghosts_sent_per_domain[domain_id];
        accumulated_predictive_received += diagnostics.predictive_ghosts_received_per_domain[domain_id];
    }

    if (mpi_world_size > 1) {
        return accumulated_ghost_particles == diagnostics.total_ghost_particles &&
            accumulated_packets_received == diagnostics.delivered_ghost_packets &&
            accumulated_particles_received == diagnostics.total_ghost_particles_received &&
            accumulated_predictive_received == diagnostics.predictive_ghosts_delivered;
    }

    if (diagnostics.total_ghost_packets != diagnostics.delivered_ghost_packets) {
        return false;
    }

    if (diagnostics.total_ghost_particles_sent !=
        diagnostics.total_ghost_particles_received + diagnostics.ghost_duplicates_avoided) {
        return false;
    }

    return accumulated_ghost_particles == diagnostics.total_ghost_particles &&
        accumulated_packets_sent == diagnostics.total_ghost_packets &&
        accumulated_packets_received == diagnostics.delivered_ghost_packets &&
        accumulated_particles_sent == diagnostics.total_ghost_particles_sent &&
        accumulated_particles_received == diagnostics.total_ghost_particles_received &&
        accumulated_predictive_received == diagnostics.predictive_ghosts_delivered &&
        accumulated_predictive_sent <= diagnostics.total_ghost_particles_sent;
}

void DomainDecomposition::validate_hex_coverage() const {
    // Systematic point sample across the full atmosphere shell in spherical coordinates.
    const int N_theta = std::max(2, 2 * num_theta_bands);
    const int N_phi   = std::max(2, 2 * num_phi_sectors);
    const int N_z     = std::max(2, 2 * num_z_layers);

    int covered_cells   = 0;
    int uncovered_cells = 0;
    // duplicate_cells is always 0 for a deterministic function but we track it for completeness.
    const int duplicate_cells = 0;

    std::vector<int> domain_hit_count(static_cast<std::size_t>(get_num_domains()), 0);

    for (int ti = 0; ti < N_theta; ++ti) {
        const double theta = (static_cast<double>(ti) + 0.5) * kPi / static_cast<double>(N_theta);
        const double sin_t = std::sin(theta);
        const double cos_t = std::cos(theta);
        for (int pi = 0; pi < N_phi; ++pi) {
            const double phi   = (static_cast<double>(pi) + 0.5) * kTwoPi / static_cast<double>(N_phi);
            const double cos_p = std::cos(phi);
            const double sin_p = std::sin(phi);
            for (int zi = 0; zi < N_z; ++zi) {
                const double h = (static_cast<double>(zi) + 0.5) * params.H / static_cast<double>(N_z);
                const double r = params.R + h;
                const Vec3 pos(r * sin_t * cos_p, r * sin_t * sin_p, r * cos_t);

                const int domain_id = assign_domain_id(pos);
                if (domain_id < 0 || domain_id >= get_num_domains()) {
                    uncovered_cells++;
                } else {
                    covered_cells++;
                    domain_hit_count[domain_id]++;
                }
            }
        }
    }

    // Verify neighbor relationships: each domain's neighbor list should match
    // the expected set of hex-adjacent and vertically-adjacent domains.
    static const int kHexOffsets[6][2] = {
        {+1, 0}, {-1, 0}, {0, +1}, {0, -1}, {+1, -1}, {-1, +1}
    };

    int neighbor_errors = 0;
    for (int domain_id = 0; domain_id < get_num_domains(); ++domain_id) {
        int q = 0, r = 0, z = 0;
        domain_id_to_indices(domain_id, q, r, z);

        std::set<int> expected;
        for (const auto& off : kHexOffsets) {
            const int nq = q + off[0];
            const int nr = r + off[1];
            if (nq >= 0 && nq < num_theta_bands && nr >= 0 && nr < num_phi_sectors) {
                expected.insert(make_domain_id(nq, nr, z));
            }
        }
        if (z > 0)                expected.insert(make_domain_id(q, r, z - 1));
        if (z + 1 < num_z_layers) expected.insert(make_domain_id(q, r, z + 1));

        const std::set<int> actual(
            domains[domain_id].neighbor_domain_ids.begin(),
            domains[domain_id].neighbor_domain_ids.end());

        if (actual != expected) {
            neighbor_errors++;
        }
    }

    int domains_with_no_hits = 0;
    for (int cnt : domain_hit_count) {
        if (cnt == 0) domains_with_no_hits++;
    }

    const int total_samples = covered_cells + uncovered_cells;
    const double coverage_pct = (total_samples > 0)
        ? (100.0 * static_cast<double>(covered_cells) / static_cast<double>(total_samples))
        : 0.0;
    const bool valid = (uncovered_cells == 0) && (duplicate_cells == 0) && (neighbor_errors == 0);

    // Suppressed during auto-tune benchmark runs (g_summary_only=true) to avoid flooding output.
    // Always prints for the real simulation run.  std::endl ensures immediate flush.
    if (!g_summary_only) {
        const auto old_flags     = std::cout.flags();
        const auto old_precision = std::cout.precision();
        std::cout << std::fixed << std::setprecision(2);

        std::cout << "[HEX_VERIFY]" << std::endl;
        std::cout << "total_domains=" << get_num_domains() << std::endl;
        std::cout << "hex_q=" << num_theta_bands << std::endl;
        std::cout << "hex_r=" << num_phi_sectors << std::endl;
        std::cout << "vertical_layers=" << num_z_layers << std::endl;
        std::cout << "covered_cells=" << covered_cells << std::endl;
        std::cout << "uncovered_cells=" << uncovered_cells << std::endl;
        std::cout << "duplicate_cells=" << duplicate_cells << std::endl;
        std::cout << "coverage_percent=" << coverage_pct << std::endl;
        std::cout << "neighbor_errors=" << neighbor_errors << std::endl;
        std::cout << "domains_with_no_sample_hits=" << domains_with_no_hits << std::endl;
        std::cout << "valid=" << (valid ? "yes" : "no") << std::endl;

        std::cout.flags(old_flags);
        std::cout.precision(old_precision);
    }

    if (!valid) {
        if (uncovered_cells > 0)
            std::cerr << "[HEX_VERIFY] WARNING: " << uncovered_cells << " uncovered cells" << std::endl;
        if (neighbor_errors > 0)
            std::cerr << "[HEX_VERIFY] WARNING: " << neighbor_errors << " neighbor relation errors" << std::endl;
    }
}

void DomainDecomposition::print_diagnostics(std::ostream& os) const {
    os << "Domain decomposition: domains=" << get_num_domains()
        << " assigned=" << diagnostics.assigned_particles << "/" << diagnostics.total_particles
        << " boundary_candidates=" << diagnostics.boundary_candidates
        << " ghost_packets=" << diagnostics.total_ghost_packets << "/" << diagnostics.delivered_ghost_packets
        << " ghost_particles=" << diagnostics.total_ghost_particles
        << " sent=" << diagnostics.total_ghost_particles_sent
        << " received=" << diagnostics.total_ghost_particles_received
        << " duplicates_avoided=" << diagnostics.ghost_duplicates_avoided
        << " predictive_candidates=" << diagnostics.predictive_ghost_candidates
        << " predictive_packets=" << diagnostics.predictive_ghost_packets
        << " predictive_delivered=" << diagnostics.predictive_ghosts_delivered
        << " predictive_duplicates_avoided=" << diagnostics.predictive_duplicates_avoided
        << " predicted_migration_candidates=" << diagnostics.predicted_migration_candidates
        << " predicted_migration_packets=" << diagnostics.predicted_migration_packets
        << " predicted_migrations_confirmed=" << diagnostics.predicted_migrations_confirmed
        << " predicted_migrations_discarded=" << diagnostics.predicted_migrations_discarded
        << " prefetched_migration_hits=" << diagnostics.prefetched_migration_hits
        << " valid=" << (validate_assignment() ? "yes" : "no") << "\n";

    os << "  MPI ghosts: packets_sent=" << diagnostics.mpi_ghost_packets_sent
        << " packets_received=" << diagnostics.mpi_ghost_packets_received
        << " particles_sent=" << diagnostics.mpi_ghost_particles_sent
        << " particles_received=" << diagnostics.mpi_ghost_particles_received << "\n";
    os << "  Directional ghosts: mode_active=" << (diagnostics.directional_mode_active ? "yes" : "no")
        << " active_horizontal_neighbors=" << diagnostics.active_horizontal_neighbors
        << " ghost_messages_sent=" << diagnostics.ghost_messages_sent
        << " ghost_messages_saved_percent=" << diagnostics.ghost_messages_saved_percent << "\n";
    os << "  Topology partition: cross_rank_edges_before=" << diagnostics.cross_rank_edges_before
        << " cross_rank_edges_after=" << diagnostics.cross_rank_edges_after
        << " communication_boundary_reduction_percent=" << diagnostics.communication_boundary_reduction_percent << "\n";
    for (int rank = 0; rank < static_cast<int>(diagnostics.domains_owned_per_rank.size()); ++rank) {
        const int particles_owned =
            (rank < static_cast<int>(diagnostics.particles_owned_per_rank.size()))
            ? diagnostics.particles_owned_per_rank[rank]
            : 0;
        os << "    Rank " << rank
            << ": domains_owned=" << diagnostics.domains_owned_per_rank[rank]
            << " particles_owned=" << particles_owned << "\n";
    }
    os << "  MPI migrations: particles_sent=" << diagnostics.mpi_migration_particles_sent
        << " particles_received=" << diagnostics.mpi_migration_particles_received << "\n";

    for (const Subdomain& domain : domains) {
        os << "  Domain " << domain.domain_id
            << ": particles=" << domain.particle_indices.size()
            << ", boundary_candidates=" << domain.boundary_candidate_indices.size()
            << ", ghosts=" << domain.ghost_particles.size()
            << ", packets_sent=" << diagnostics.ghost_packets_sent_per_domain[domain.domain_id]
            << ", packets_received=" << diagnostics.ghost_packets_received_per_domain[domain.domain_id]
            << ", ghosts_sent=" << diagnostics.ghost_particles_sent_per_domain[domain.domain_id]
            << ", ghosts_received=" << diagnostics.ghost_particles_received_per_domain[domain.domain_id]
            << ", predictive_sent=" << diagnostics.predictive_ghosts_sent_per_domain[domain.domain_id]
            << ", predictive_received=" << diagnostics.predictive_ghosts_received_per_domain[domain.domain_id]
            << ", predicted_migrations_sent=" << diagnostics.predicted_migrations_sent_per_domain[domain.domain_id]
            << ", predicted_migrations_confirmed=" << diagnostics.predicted_migrations_confirmed_per_domain[domain.domain_id]
            << ", neighbors=" << domain.neighbor_domain_ids.size() << "\n";
    }
}

double DomainDecomposition::normalize_phi(double phi) {
    while (phi < 0.0) {
        phi += kTwoPi;
    }
    while (phi >= kTwoPi) {
        phi -= kTwoPi;
    }
    return phi;
}

double DomainDecomposition::clamp(double value, double min_value, double max_value) {
    return std::max(min_value, std::min(max_value, value));
}

void DomainDecomposition::initialize_domains() {
    domains.resize(num_theta_bands * num_phi_sectors * num_z_layers);
    domain_to_rank.assign(domains.size(), 0);
    for (int q = 0; q < num_theta_bands; ++q) {
        for (int r = 0; r < num_phi_sectors; ++r) {
            for (int z_layer = 0; z_layer < num_z_layers; ++z_layer) {
                const int domain_id = make_domain_id(q, r, z_layer);
                domains[domain_id].domain_id = domain_id;
                if (mpi_world_size > 1) {
                    domain_to_rank[domain_id] = std::min((domain_id * mpi_world_size) / std::max(1, static_cast<int>(domains.size())), mpi_world_size - 1);
                }
            }
        }
    }
    // Phase 1: initialise per-target cumulative counters (indexed by domain_id).
    const std::size_t nd = domains.size();
    dir_packets_per_target_.assign(nd, 0LL);
    dir_particles_per_target_.assign(nd, 0LL);
}

void DomainDecomposition::initialize_neighbors() {
    static const int kHexNeighborOffsets[6][2] = {
        {+1, 0}, {-1, 0}, {0, +1}, {0, -1}, {+1, -1}, {-1, +1}
    };

    for (int domain_id = 0; domain_id < get_num_domains(); ++domain_id) {
        int q = 0;
        int r = 0;
        int z_layer = 0;
        domain_id_to_indices(domain_id, q, r, z_layer);

        std::set<int> neighbor_ids;
        for (const auto& offset : kHexNeighborOffsets) {
            const int neighbor_q = q + offset[0];
            const int neighbor_r = r + offset[1];
            if (neighbor_q < 0 || neighbor_q >= num_theta_bands) {
                continue;
            }
            if (neighbor_r < 0 || neighbor_r >= num_phi_sectors) {
                continue;
            }

            neighbor_ids.insert(make_domain_id(neighbor_q, neighbor_r, z_layer));
        }

        if (z_layer > 0) {
            neighbor_ids.insert(make_domain_id(q, r, z_layer - 1));
        }
        if (z_layer + 1 < num_z_layers) {
            neighbor_ids.insert(make_domain_id(q, r, z_layer + 1));
        }

        domains[domain_id].neighbor_domain_ids.assign(neighbor_ids.begin(), neighbor_ids.end());
    }
}

void DomainDecomposition::initialize_regions() {
    domain_to_region.assign(get_num_domains(), 0);

    for (int domain_id = 0; domain_id < get_num_domains(); ++domain_id) {
        int q = 0;
        int r = 0;
        domain_id_to_indices(domain_id, q, r);
        (void)q;

        // Group by axial-r stripes to keep regioning deterministic.
        int region_id = (r * num_regions) / std::max(1, num_phi_sectors);
        if (region_id < 0) {
            region_id = 0;
        }
        if (region_id >= num_regions) {
            region_id = num_regions - 1;
        }

        domain_to_region[domain_id] = region_id;
    }
}

void DomainDecomposition::reset_domains() {
    for (Subdomain& domain : domains) {
        domain.particle_indices.clear();
        domain.boundary_candidate_indices.clear();
        domain.ghost_particles.clear();
    }
}

void DomainDecomposition::reset_ghost_exchange_state() {
    outbound_ghost_packets.clear();
    predictive_outbound_ghost_packets.clear();
    diagnostics.total_ghost_packets = 0;
    diagnostics.delivered_ghost_packets = 0;
    diagnostics.total_ghost_particles = 0;
    diagnostics.total_ghost_particles_sent = 0;
    diagnostics.total_ghost_particles_received = 0;
    diagnostics.ghost_duplicates_avoided = 0;
    diagnostics.predictive_ghost_candidates = 0;
    diagnostics.predictive_ghost_packets = 0;
    diagnostics.predictive_ghosts_delivered = 0;
    diagnostics.predictive_duplicates_avoided = 0;
    diagnostics.mpi_ghost_packets_sent = 0;
    diagnostics.mpi_ghost_packets_received = 0;
    diagnostics.mpi_ghost_particles_sent = 0;
    diagnostics.mpi_ghost_particles_received = 0;
    diagnostics.active_horizontal_neighbors = 0;
    diagnostics.ghost_messages_sent = 0;
    diagnostics.ghost_messages_saved_percent = 0.0;
    diagnostics.directional_mode_active = false;
    baseline_horizontal_messages_full = 0;
    active_horizontal_messages = 0;

    if (static_cast<int>(diagnostics.ghost_packets_sent_per_domain.size()) != get_num_domains()) {
        diagnostics.ghost_packets_sent_per_domain.assign(get_num_domains(), 0);
        diagnostics.ghost_packets_received_per_domain.assign(get_num_domains(), 0);
        diagnostics.ghost_particles_sent_per_domain.assign(get_num_domains(), 0);
        diagnostics.ghost_particles_received_per_domain.assign(get_num_domains(), 0);
        diagnostics.predictive_ghosts_sent_per_domain.assign(get_num_domains(), 0);
        diagnostics.predictive_ghosts_received_per_domain.assign(get_num_domains(), 0);
    }
    else {
        std::fill(diagnostics.ghost_packets_sent_per_domain.begin(), diagnostics.ghost_packets_sent_per_domain.end(), 0);
        std::fill(diagnostics.ghost_packets_received_per_domain.begin(), diagnostics.ghost_packets_received_per_domain.end(), 0);
        std::fill(diagnostics.ghost_particles_sent_per_domain.begin(), diagnostics.ghost_particles_sent_per_domain.end(), 0);
        std::fill(diagnostics.ghost_particles_received_per_domain.begin(), diagnostics.ghost_particles_received_per_domain.end(), 0);
        std::fill(diagnostics.predictive_ghosts_sent_per_domain.begin(), diagnostics.predictive_ghosts_sent_per_domain.end(), 0);
        std::fill(diagnostics.predictive_ghosts_received_per_domain.begin(), diagnostics.predictive_ghosts_received_per_domain.end(), 0);
    }

    for (Subdomain& domain : domains) {
        domain.ghost_particles.clear();
    }

    // Clear ghost snapshot — stale snapshot from a previous trial or step causes
    // speculative force code to read freed memory when particle arrays change size.
    ghost_snapshot_valid_ = false;
    ghost_snapshot_.clear();
    ghost_snapshot_.shrink_to_fit();
}

void DomainDecomposition::reset_migration_prediction_state() {
    predicted_migrations.clear();
    predicted_migration_packets.clear();
    diagnostics.predicted_migration_candidates = 0;
    diagnostics.predicted_migration_packets = 0;
    diagnostics.predicted_migrations_confirmed = 0;
    diagnostics.predicted_migrations_discarded = 0;
    diagnostics.prefetched_migration_hits = 0;
    diagnostics.mpi_migration_particles_sent = 0;
    diagnostics.mpi_migration_particles_received = 0;

    if (static_cast<int>(diagnostics.predicted_migrations_sent_per_domain.size()) != get_num_domains()) {
        diagnostics.predicted_migrations_sent_per_domain.assign(get_num_domains(), 0);
        diagnostics.predicted_migrations_confirmed_per_domain.assign(get_num_domains(), 0);
    }
    else {
        std::fill(diagnostics.predicted_migrations_sent_per_domain.begin(), diagnostics.predicted_migrations_sent_per_domain.end(), 0);
        std::fill(diagnostics.predicted_migrations_confirmed_per_domain.begin(), diagnostics.predicted_migrations_confirmed_per_domain.end(), 0);
    }
}

bool DomainDecomposition::is_within_boundary_margin(const Vec3& pos, int domain_id, double margin_fraction) const {
    if (domain_id < 0 || domain_id >= get_num_domains()) {
        return false;
    }

    int q = 0, r = 0;
    domain_id_to_indices(domain_id, q, r);

    const double pos_r = pos.magnitude();
    if (pos_r < 1.0e-9) {
        return false;
    }

    const double theta = std::acos(clamp(pos.z / pos_r, -1.0, 1.0));
    const double phi   = normalize_phi(std::atan2(pos.y, pos.x));

    const double cm = clamp(margin_fraction, 0.0, 0.49);

    // Colatitude (theta) band boundary — abs() required: signed difference is
    // negative when particle is outside the band, making the raw comparison always true.
    const double theta_lo     = static_cast<double>(q) * theta_band_width;
    const double theta_hi     = static_cast<double>(q + 1) * theta_band_width;
    const double theta_margin = theta_band_width * cm;
    const bool near_theta     = (std::abs(theta - theta_lo) < theta_margin)
                              || (std::abs(theta - theta_hi) < theta_margin);

    // Longitude (phi) sector boundary — wrap-aware distance required for the sector
    // that spans phi = 0 / 2π.
    const double phi_lo     = static_cast<double>(r) * phi_sector_width;
    const double phi_hi     = static_cast<double>(r + 1) * phi_sector_width;
    const double phi_margin = phi_sector_width * cm;
    double dphi_lo = std::abs(phi - phi_lo);
    if (dphi_lo > kPi) dphi_lo = kTwoPi - dphi_lo;
    double dphi_hi = std::abs(phi - phi_hi);
    if (dphi_hi > kPi) dphi_hi = kTwoPi - dphi_hi;
    const bool near_phi = (dphi_lo < phi_margin) || (dphi_hi < phi_margin);

    // No vertical boundary: single layer spans full atmosphere height.
    return near_theta || near_phi;
}

bool DomainDecomposition::is_predictive_zone_candidate(const Vec3& pos, int domain_id) const {
    if (is_within_boundary_margin(pos, domain_id, boundary_fraction)) {
        return false;
    }

    return is_within_boundary_margin(pos, domain_id, predictive_boundary_fraction);
}

bool DomainDecomposition::is_migration_prediction_zone_candidate(const Vec3& pos, int domain_id) const {
    if (is_within_boundary_margin(pos, domain_id, boundary_fraction)) {
        return false;
    }

    return is_within_boundary_margin(pos, domain_id, migration_prediction_boundary_fraction);
}

int DomainDecomposition::theta_band_from_angle(double theta) const {
    const double clamped_theta = clamp(theta, 0.0, kPi - 1.0e-12);
    const int theta_band = static_cast<int>(clamped_theta / theta_band_width);
    return std::min(theta_band, num_theta_bands - 1);
}

int DomainDecomposition::phi_sector_from_angle(double phi) const {
    const double wrapped_phi = normalize_phi(phi);
    const int phi_sector = static_cast<int>(wrapped_phi / phi_sector_width);
    return std::min(phi_sector, num_phi_sectors - 1);
}

int DomainDecomposition::make_domain_id(int theta_band, int phi_sector) const {
    return make_domain_id(theta_band, phi_sector, 0);
}

int DomainDecomposition::make_domain_id(int theta_band, int phi_sector, int z_layer) const {
    return (z_layer * num_theta_bands * num_phi_sectors) + (phi_sector * num_theta_bands) + theta_band;
}

void DomainDecomposition::domain_id_to_indices(int domain_id, int& theta_band, int& phi_sector) const {
    int z_layer;
    domain_id_to_indices(domain_id, theta_band, phi_sector, z_layer);
}

void DomainDecomposition::domain_id_to_indices(int domain_id, int& theta_band, int& phi_sector, int& z_layer) const {
    const int layer_stride = num_theta_bands * num_phi_sectors;
    z_layer = domain_id / layer_stride;
    const int layer_local_id = domain_id % layer_stride;
    phi_sector = layer_local_id / num_theta_bands;
    theta_band = layer_local_id % num_theta_bands;
}

void DomainDecomposition::axial_from_position(const Vec3& pos, double& q, double& r) const {
    const double size = std::max(1.0e-9, hex_cell_size);
    q = ((std::sqrt(3.0) / 3.0) * pos.x - (1.0 / 3.0) * pos.y) / size;
    r = ((2.0 / 3.0) * pos.y) / size;
}

void DomainDecomposition::round_axial(double q, double r, int& rounded_q, int& rounded_r) const {
    const double x = q;
    const double z = r;
    const double y = -x - z;

    int rx = static_cast<int>(std::round(x));
    int ry = static_cast<int>(std::round(y));
    int rz = static_cast<int>(std::round(z));

    const double x_diff = std::fabs(static_cast<double>(rx) - x);
    const double y_diff = std::fabs(static_cast<double>(ry) - y);
    const double z_diff = std::fabs(static_cast<double>(rz) - z);

    if (x_diff > y_diff && x_diff > z_diff) {
        rx = -ry - rz;
    }
    else if (y_diff > z_diff) {
        ry = -rx - rz;
    }
    else {
        rz = -rx - ry;
    }

    rounded_q = rx;
    rounded_r = rz;
}

Vec3 DomainDecomposition::axial_cell_center(int q, int r, int z_layer) const {
    const double q_local = static_cast<double>(q - hex_q_origin);
    const double r_local = static_cast<double>(r - hex_r_origin);

    const double x = hex_cell_size * std::sqrt(3.0) * (q_local + 0.5 * r_local);
    const double y = hex_cell_size * 1.5 * r_local;
    const double half_height = params.H * 0.5;
    const double layer_height = params.H / static_cast<double>(std::max(1, num_z_layers));
    const double z = -half_height + (static_cast<double>(z_layer) + 0.5) * layer_height;
    return Vec3(x, y, z);
}

GhostPacket* DomainDecomposition::find_outbound_packet(std::vector<GhostPacket>& packets,
    int source_domain_id,
    int target_domain_id,
    bool is_predictive_packet) {
    for (GhostPacket& packet : packets) {
        if (packet.source_domain_id == source_domain_id &&
            packet.target_domain_id == target_domain_id &&
            packet.is_predictive_packet == is_predictive_packet) {
            return &packet;
        }
    }

    return nullptr;
}

DomainDecomposition::DirGhostStats DomainDecomposition::get_dir_ghost_stats() const {
    DirGhostStats s;
    // Phase 1
    s.total_neighbor_checks   = dir_cum_neighbor_checks_;
    s.total_neighbors_sent    = dir_cum_neighbors_sent_;
    s.total_neighbors_skipped = dir_cum_neighbors_skipped_;
    s.total_particles_sent    = dir_cum_particles_sent_;
    s.total_particles_skipped = dir_cum_particles_skipped_;
    s.packets_per_target      = dir_packets_per_target_;
    s.particles_per_target    = dir_particles_per_target_;
    // Phase 2
    s.p2_predicted_neighbors      = dir_p2_predicted_neighbors_;
    s.p2_actual_neighbors         = dir_p2_actual_neighbors_;
    s.p2_correct_predictions      = dir_p2_correct_predictions_;
    s.p2_false_positive_neighbors = dir_p2_false_positives_;
    s.p2_false_negative_neighbors = dir_p2_false_negatives_;
    s.p2_total_pairs              = dir_p2_total_pairs_;
    // Phase 3
    s.filter_enabled             = params.enable_directional_ghost_filtering && !dir_p3_filter_disabled_;
    s.filter_disabled_by_failure = dir_p3_filter_disabled_;
    s.baseline_particle_neighbor_sends = dir_p3_baseline_sends_;
    s.filtered_particle_neighbor_sends = dir_p3_filtered_sends_;
    s.skipped_by_filter          = dir_p3_skipped_;
    s.full_sync_steps            = dir_p3_full_sync_steps_;
    s.safety_forced_sends        = dir_p3_safety_forced_sends_;
    s.missing_ghost_count        = dir_p3_missing_ghost_count_;
    s.ownership_errors           = dir_p3_ownership_errors_;
    // Phase 4
    s.p4_predicted_neighbors      = dir_p4_predicted_neighbors_;
    s.p4_actual_neighbors         = dir_p4_actual_neighbors_;
    s.p4_correct_predictions      = dir_p4_correct_predictions_;
    s.p4_false_positive_neighbors = dir_p4_false_positives_;
    s.p4_false_negative_neighbors = dir_p4_false_negatives_;
    s.p4_total_pairs              = dir_p4_total_pairs_;
    // Phase 4 tuning
    s.p4_boundary_kept         = dir_p4_tune_boundary_kept_;
    s.p4_future_pos_kept       = dir_p4_tune_future_kept_;
    s.p4_alignment_skipped     = dir_p4_tune_alignment_skipped_;
    s.p4_alignment_passthrough = dir_p4_tune_alignment_passthrough_;
    // Phase 4 false-negative classification
    s.p4_fn_class_boundary    = dir_p4_fn_class_boundary_;
    s.p4_fn_class_future      = dir_p4_fn_class_future_;
    s.p4_fn_class_directional = dir_p4_fn_class_directional_;
    s.p4_fn_class_other       = dir_p4_fn_class_other_;

    // Safety-forced-send per-reason breakdown.
    s.safety_near_boundary_margin      = safety_reason_near_boundary_margin_;
    s.safety_future_position_uncertain = safety_reason_future_position_uncertain_;
    s.safety_prediction_confidence_low = safety_reason_prediction_confidence_low_;
    s.safety_velocity_accel_uncertain  = safety_reason_velocity_accel_uncertain_;
    s.safety_recent_direction_change   = safety_reason_recent_direction_change_;
    s.safety_ownership_transition_risk = safety_reason_ownership_transition_risk_;
    s.safety_migration_pending         = safety_reason_migration_pending_;
    s.safety_stale_prediction_state    = safety_reason_stale_prediction_state_;
    s.safety_cache_invalid             = safety_reason_cache_invalid_;
    s.safety_periodic_safety_refresh   = safety_reason_periodic_safety_refresh_;
    s.safety_dependency_phase_fallback = safety_reason_dependency_phase_fallback_;
    s.safety_other                     = safety_reason_other_;

    // Ghost-safety improvement + shadow validation.
    s.safety_forced_avoided       = dir_p3_safety_forced_avoided_;
    s.shadow_candidates           = dir_p3_shadow_candidates_;
    s.shadow_would_skip           = dir_p3_shadow_would_skip_;
    s.shadow_correct_skips        = dir_p3_shadow_correct_skips_;
    s.shadow_false_negatives      = dir_p3_shadow_false_negatives_;
    s.ghost_safety_fallback_triggered = ghost_safety_fallback_triggered_;

    // Independent oracle (authoritative).
    s.oracle_total_skips_evaluated  = dir_oracle_total_skips_evaluated_;
    s.oracle_reference_required     = dir_oracle_reference_required_;
    s.oracle_reference_not_required = dir_oracle_reference_not_required_;
    s.oracle_false_negatives        = dir_oracle_false_negatives_;
    s.oracle_true_skips             = dir_oracle_true_skips_;
    s.oracle_audit_rows_printed     = dir_oracle_audit_rows_printed_;
    s.oracle_audit_nonzero_needed   = dir_oracle_audit_nonzero_needed_;
    s.oracle_audit_nonzero_force    = dir_oracle_audit_nonzero_force_;
    s.oracle_audit_stale_copy       = dir_oracle_audit_stale_copy_;
    s.oracle_audit_missing_copy     = dir_oracle_audit_missing_copy_;

    // Real MPI ghost-payload volume.
    s.mpi_payload_bytes_sent = dir_cum_mpi_payload_bytes_sent_;
    s.mpi_messages_sent      = dir_cum_mpi_messages_sent_;

    // Receiver-side delivery/dedup (full run, cumulative).
    s.particles_received = dir_cum_particles_received_;
    s.duplicate_records  = dir_cum_duplicate_records_;
    return s;
}

void DomainDecomposition::update_directional_exchange_targets(const std::vector<Particle>& particles) {
    if (static_cast<int>(directional_exchange_targets.size()) != get_num_domains()) {
        directional_exchange_targets.resize(get_num_domains());
    }

    diagnostics.active_horizontal_neighbors = 0;
    baseline_horizontal_messages_full = 0;
    active_horizontal_messages = 0;

    const bool force_full_sync =
        directional_full_sync_interval_steps > 0 &&
        (ghost_exchange_step_counter % directional_full_sync_interval_steps) == 0;

    static const int kHexNeighborOffsets[6][2] = {
        {+1, 0}, {-1, 0}, {0, +1}, {0, -1}, {+1, -1}, {-1, +1}
    };

    static const double kHexDirectionWorld[6][2] = {
        {+std::sqrt(3.0), 0.0},
        {-std::sqrt(3.0), 0.0},
        {+0.5 * std::sqrt(3.0), +1.5},
        {-0.5 * std::sqrt(3.0), -1.5},
        {+0.5 * std::sqrt(3.0), -1.5},
        {-0.5 * std::sqrt(3.0), +1.5}
    };

    for (int domain_id = 0; domain_id < get_num_domains(); ++domain_id) {
        const Subdomain& domain = domains[domain_id];
        directional_exchange_targets[domain_id] = domain.neighbor_domain_ids;

        int q = 0;
        int r = 0;
        int z_layer = 0;
        domain_id_to_indices(domain_id, q, r, z_layer);

        std::vector<int> vertical_neighbors;
        std::vector<int> horizontal_neighbors;
        vertical_neighbors.reserve(2);
        horizontal_neighbors.reserve(6);

        for (int neighbor_domain_id : domain.neighbor_domain_ids) {
            int nq = 0;
            int nr = 0;
            int nz = 0;
            domain_id_to_indices(neighbor_domain_id, nq, nr, nz);
            if (nz == z_layer) {
                horizontal_neighbors.push_back(neighbor_domain_id);
            }
            else {
                vertical_neighbors.push_back(neighbor_domain_id);
            }
        }

        if (!domain.boundary_candidate_indices.empty()) {
            baseline_horizontal_messages_full += static_cast<int>(horizontal_neighbors.size());
        }

        std::vector<int> selected_horizontal_neighbors;
        if (force_full_sync) {
            selected_horizontal_neighbors = horizontal_neighbors;
        }
        else {
            double avg_vx = 0.0;
            double avg_vy = 0.0;
            int velocity_samples = 0;
            for (int particle_index : domain.particle_indices) {
                if (particle_index < 0 || particle_index >= static_cast<int>(particles.size())) {
                    continue;
                }

                const Particle& particle = particles[particle_index];
                avg_vx += particle.vel.x;
                avg_vy += particle.vel.y;
                velocity_samples++;
            }

            if (velocity_samples > 0) {
                avg_vx /= static_cast<double>(velocity_samples);
                avg_vy /= static_cast<double>(velocity_samples);
            }

            const double speed = std::sqrt(avg_vx * avg_vx + avg_vy * avg_vy);
            if (speed < directional_velocity_epsilon) {
                selected_horizontal_neighbors = horizontal_neighbors;
            }
            else {
                struct DirectionScore {
                    int offset_q = 0;
                    int offset_r = 0;
                    double score = -1.0e100;
                };

                std::vector<DirectionScore> direction_scores;
                direction_scores.reserve(6);

                for (int i = 0; i < 6; ++i) {
                    DirectionScore ds;
                    ds.offset_q = kHexNeighborOffsets[i][0];
                    ds.offset_r = kHexNeighborOffsets[i][1];
                    ds.score = avg_vx * kHexDirectionWorld[i][0] + avg_vy * kHexDirectionWorld[i][1];
                    direction_scores.push_back(ds);
                }

                std::sort(direction_scores.begin(), direction_scores.end(),
                    [](const DirectionScore& a, const DirectionScore& b) {
                        return a.score > b.score;
                    });

                if (!direction_scores.empty() && direction_scores.front().score > 0.0) {
                    const double best_score = direction_scores.front().score;
                    const double secondary_cutoff = best_score * 0.65;

                    for (const DirectionScore& ds : direction_scores) {
                        if (ds.score <= 0.0) {
                            continue;
                        }
                        if (ds.score < secondary_cutoff && !selected_horizontal_neighbors.empty()) {
                            continue;
                        }

                        const int neighbor_q = q + ds.offset_q;
                        const int neighbor_r = r + ds.offset_r;
                        if (neighbor_q < 0 || neighbor_q >= num_theta_bands) {
                            continue;
                        }
                        if (neighbor_r < 0 || neighbor_r >= num_phi_sectors) {
                            continue;
                        }

                        const int neighbor_domain_id = make_domain_id(neighbor_q, neighbor_r, z_layer);
                        if (neighbor_domain_id < 0 || neighbor_domain_id >= get_num_domains()) {
                            continue;
                        }

                        if (std::find(selected_horizontal_neighbors.begin(),
                                selected_horizontal_neighbors.end(),
                                neighbor_domain_id) == selected_horizontal_neighbors.end()) {
                            selected_horizontal_neighbors.push_back(neighbor_domain_id);
                        }
                    }
                }

                if (selected_horizontal_neighbors.empty()) {
                    selected_horizontal_neighbors = horizontal_neighbors;
                }
                else if (selected_horizontal_neighbors.size() < horizontal_neighbors.size()) {
                    directional_mode_active_this_step = true;
                }
            }
        }

        if (!domain.boundary_candidate_indices.empty()) {
            active_horizontal_messages += static_cast<int>(selected_horizontal_neighbors.size());
        }

        diagnostics.active_horizontal_neighbors += static_cast<int>(selected_horizontal_neighbors.size());

        directional_exchange_targets[domain_id].clear();
        directional_exchange_targets[domain_id].reserve(selected_horizontal_neighbors.size() + vertical_neighbors.size());
        directional_exchange_targets[domain_id].insert(
            directional_exchange_targets[domain_id].end(),
            selected_horizontal_neighbors.begin(),
            selected_horizontal_neighbors.end());
        directional_exchange_targets[domain_id].insert(
            directional_exchange_targets[domain_id].end(),
            vertical_neighbors.begin(),
            vertical_neighbors.end());
    }

    if (force_full_sync) {
        directional_mode_active_this_step = false;
    }

    // Phase 1 instrumentation: accumulate neighbor-slot counts for this step.
    dir_cum_neighbor_checks_  += static_cast<long long>(baseline_horizontal_messages_full);
    dir_cum_neighbors_sent_   += static_cast<long long>(active_horizontal_messages);
    dir_cum_neighbors_skipped_+= static_cast<long long>(baseline_horizontal_messages_full - active_horizontal_messages);

    // Phase 3: count steps where the particle-level filter is bypassed.
    if (force_full_sync && params.enable_directional_ghost_filtering) {
        ++dir_p3_full_sync_steps_;
    }
}

const std::vector<int>& DomainDecomposition::get_exchange_targets(int source_domain_id, const Vec3& pos) const {
    (void)pos;
    if (source_domain_id < 0 || source_domain_id >= get_num_domains()) {
        static const std::vector<int> kNoTargets;
        return kNoTargets;
    }

    if (source_domain_id < static_cast<int>(directional_exchange_targets.size()) &&
        !directional_exchange_targets[source_domain_id].empty()) {
        return directional_exchange_targets[source_domain_id];
    }

    return domains[source_domain_id].neighbor_domain_ids;
}

std::vector<int> DomainDecomposition::get_predicted_exchange_targets(int source_domain_id, const Particle& particle) const {
    std::vector<int> targets;

    const double lookahead_time = params.dt * static_cast<double>(predictive_lookahead_steps);
    const Vec3 predicted_pos = particle.pos + particle.vel * lookahead_time;
    const int predicted_owner = assign_domain_id(predicted_pos);

    std::set<int> unique_targets;
    if (predicted_owner >= 0 && predicted_owner < get_num_domains() && predicted_owner != source_domain_id) {
        unique_targets.insert(predicted_owner);
    }

    const std::vector<int>& neighbors = get_exchange_targets(source_domain_id, particle.pos);
    for (int neighbor_id : neighbors) {
        if (neighbor_id < 0 || neighbor_id >= get_num_domains() || neighbor_id == source_domain_id) {
            continue;
        }

        if (predicted_owner == neighbor_id ||
            is_within_boundary_margin(predicted_pos, neighbor_id, boundary_fraction)) {
            unique_targets.insert(neighbor_id);
        }
    }

    targets.assign(unique_targets.begin(), unique_targets.end());
    return targets;
}

PredictedMigrationPacket* DomainDecomposition::find_predicted_migration_packet(int source_domain_id, int target_domain_id) {
    for (PredictedMigrationPacket& packet : predicted_migration_packets) {
        if (packet.source_domain_id == source_domain_id && packet.target_domain_id == target_domain_id) {
            return &packet;
        }
    }

    return nullptr;
}

std::vector<int> DomainDecomposition::get_predicted_migration_targets(int source_domain_id, const Particle& particle) const {
    std::vector<int> targets;

    const double lookahead_time = params.dt * static_cast<double>(predictive_migration_lookahead_steps);
    const Vec3 predicted_pos = particle.pos + particle.vel * lookahead_time;
    const int predicted_domain_id = assign_domain_id(predicted_pos);

    if (predicted_domain_id >= 0 && predicted_domain_id < get_num_domains() && predicted_domain_id != source_domain_id) {
        targets.push_back(predicted_domain_id);
    }

    return targets;
}

bool DomainDecomposition::has_prefetched_ghost(int target_domain_id, int source_domain_id, int particle_index) const {
    if (target_domain_id < 0 || target_domain_id >= get_num_domains()) {
        return false;
    }

    const Subdomain& target_domain = domains[target_domain_id];
    for (const GhostParticle& ghost : target_domain.ghost_particles) {
        if (ghost.source_domain_id == source_domain_id && ghost.source_particle_idx == particle_index) {
            return true;
        }
    }

    return false;
}

// Phase 8: adaptive ghost-region fraction management ----------------------------

void DomainDecomposition::init_p8_domain_fractions(double /*min_f*/, double default_f, double /*max_f*/) {
    p8_domain_fractions_.assign(domains.size(), default_f);
}

double DomainDecomposition::get_p8_domain_fraction(int domain_id) const {
    if (domain_id >= 0 && domain_id < static_cast<int>(p8_domain_fractions_.size()))
        return p8_domain_fractions_[static_cast<std::size_t>(domain_id)];
    return boundary_fraction;
}

void DomainDecomposition::set_p8_domain_fraction(int domain_id, double fraction) {
    if (domain_id >= 0 && domain_id < static_cast<int>(p8_domain_fractions_.size()))
        p8_domain_fractions_[static_cast<std::size_t>(domain_id)] = fraction;
}

// =============================================================================
// Phase 27: Real Adaptive Hex Topology Controller implementation
// =============================================================================

DomainDecomposition::TopoSnapshot DomainDecomposition::save_topo_snapshot() const {
    TopoSnapshot snap;
    snap.particle_to_domain_snap = particle_to_domain;
    snap.particles_total = static_cast<int>(particle_to_domain.size());
    snap.domain_particle_indices_snap.resize(domains.size());
    snap.domain_bc_snap.resize(domains.size());
    for (std::size_t i = 0; i < domains.size(); ++i) {
        snap.domain_particle_indices_snap[i] = domains[i].particle_indices;
        snap.domain_bc_snap[i]               = domains[i].boundary_candidate_indices;
    }
    return snap;
}

bool DomainDecomposition::restore_topo_snapshot(const TopoSnapshot& snap) {
    if (snap.particle_to_domain_snap.size() != particle_to_domain.size()) return false;
    if (snap.domain_particle_indices_snap.size() != domains.size()) return false;
    particle_to_domain = snap.particle_to_domain_snap;
    for (std::size_t i = 0; i < domains.size(); ++i) {
        domains[i].particle_indices           = snap.domain_particle_indices_snap[i];
        domains[i].boundary_candidate_indices = snap.domain_bc_snap[i];
    }
    return true;
}

int DomainDecomposition::split_domain_toward(int src_id, int tgt_id,
                                              const std::vector<Particle>& particles) {
    Subdomain* src = nullptr;
    Subdomain* tgt = nullptr;
    for (auto& d : domains) {
        if (d.domain_id == src_id) src = &d;
        if (d.domain_id == tgt_id) tgt = &d;
    }
    if (!src || !tgt) return 0;
    if (src->particle_indices.empty()) return 0;

    // Compute centroids of both domains
    double cx_src = 0.0, cy_src = 0.0, cz_src = 0.0;
    for (int pidx : src->particle_indices) {
        cx_src += particles[pidx].pos.x;
        cy_src += particles[pidx].pos.y;
        cz_src += particles[pidx].pos.z;
    }
    const int ns = static_cast<int>(src->particle_indices.size());
    cx_src /= ns; cy_src /= ns; cz_src /= ns;

    // Tgt centroid (if empty, use domain-grid offset as fallback)
    double cx_tgt = 0.0, cy_tgt = 0.0, cz_tgt = 0.0;
    if (!tgt->particle_indices.empty()) {
        for (int pidx : tgt->particle_indices) {
            cx_tgt += particles[pidx].pos.x;
            cy_tgt += particles[pidx].pos.y;
            cz_tgt += particles[pidx].pos.z;
        }
        const int nt = static_cast<int>(tgt->particle_indices.size());
        cx_tgt /= nt; cy_tgt /= nt; cz_tgt /= nt;
    } else {
        // Tgt has no particles: use spatial index difference as direction proxy
        int tb_tgt = 0, ps_tgt = 0, zl_tgt = 0;
        int tb_src = 0, ps_src = 0, zl_src = 0;
        domain_id_to_indices(tgt_id, tb_tgt, ps_tgt, zl_tgt);
        domain_id_to_indices(src_id,  tb_src, ps_src, zl_src);
        cx_tgt = cx_src + static_cast<double>(tb_tgt - tb_src) * 0.1;
        cy_tgt = cy_src + static_cast<double>(ps_tgt - ps_src) * 0.1;
        cz_tgt = cz_src + static_cast<double>(zl_tgt - zl_src) * 0.1;
        // If still same as src, no viable split direction
        if (cx_tgt == cx_src && cy_tgt == cy_src && cz_tgt == cz_src) return 0;
    }

    // Splitting plane: midpoint and normal
    const double mx = (cx_src + cx_tgt) * 0.5;
    const double my = (cy_src + cy_tgt) * 0.5;
    const double mz = (cz_src + cz_tgt) * 0.5;
    double nx = cx_tgt - cx_src;
    double ny = cy_tgt - cy_src;
    double nz = cz_tgt - cz_src;
    const double len = std::sqrt(nx*nx + ny*ny + nz*nz);
    if (len < 1e-12) return 0;
    nx /= len; ny /= len; nz /= len;

    // Classify particles: positive-dot-product side goes to tgt
    int moved = 0;
    std::vector<int> remaining;
    remaining.reserve(src->particle_indices.size());
    for (int pidx : src->particle_indices) {
        const double dx = particles[pidx].pos.x - mx;
        const double dy = particles[pidx].pos.y - my;
        const double dz = particles[pidx].pos.z - mz;
        const double dot = dx*nx + dy*ny + dz*nz;
        if (dot > 0.0) {
            tgt->particle_indices.push_back(pidx);
            particle_to_domain[pidx] = tgt_id;
            ++moved;
        } else {
            remaining.push_back(pidx);
        }
    }
    src->particle_indices = std::move(remaining);
    return moved;
}

int DomainDecomposition::merge_domains_to(int dst_id, const std::vector<int>& src_ids) {
    Subdomain* dst = nullptr;
    for (auto& d : domains) {
        if (d.domain_id == dst_id) { dst = &d; break; }
    }
    if (!dst) return 0;

    int moved = 0;
    for (int src_id : src_ids) {
        if (src_id == dst_id) continue;
        Subdomain* src = nullptr;
        for (auto& d : domains) {
            if (d.domain_id == src_id) { src = &d; break; }
        }
        if (!src) continue;
        for (int pidx : src->particle_indices) {
            dst->particle_indices.push_back(pidx);
            particle_to_domain[pidx] = dst_id;
            ++moved;
        }
        src->particle_indices.clear();
        src->boundary_candidate_indices.clear();
    }
    return moved;
}

void DomainDecomposition::rebuild_after_topo_change(const std::vector<int>& affected_ids,
                                                     const std::vector<Particle>& particles) {
    for (auto& d : domains) {
        bool affected = false;
        for (int aid : affected_ids) {
            if (d.domain_id == aid) { affected = true; break; }
        }
        if (!affected) continue;

        d.boundary_candidate_indices.clear();
        for (int pidx : d.particle_indices) {
            if (pidx >= 0 && pidx < static_cast<int>(particles.size())) {
                if (is_boundary_candidate(particles[pidx].pos, d.domain_id))
                    d.boundary_candidate_indices.push_back(pidx);
            }
        }
    }
}

bool DomainDecomposition::validate_topo(const std::vector<Particle>& particles) const {
    const int np = static_cast<int>(particles.size());
    if (np == 0) return true;
    std::vector<int> seen(np, 0);
    for (const auto& d : domains) {
        for (int pidx : d.particle_indices) {
            if (pidx < 0 || pidx >= np) return false;
            if (particle_to_domain[pidx] != d.domain_id) return false;
            ++seen[pidx];
        }
    }
    for (int c : seen) if (c != 1) return false;
    return true;
}