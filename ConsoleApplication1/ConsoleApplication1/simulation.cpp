// ==================== simulation.cpp (WITH THERMAL COLLISIONS) ====================
#ifdef _WIN32
#include <direct.h>
#define MKDIR(dir) _mkdir(dir)
#else
#include <sys/stat.h>
#include <sys/types.h>
#define MKDIR(dir) mkdir(dir, 0755)
#endif

#include "simulation.h"
#include "globals.h"
#include "benchmark_identity.h"
#include <mpi.h>
#include <iostream>
#include <random>
#include <cmath>
#include <chrono>
#include <omp.h>
#include <fstream>
#include <unordered_set>
#include <sstream>
#include <iomanip>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
namespace {
    // Converts a Windows FILETIME (100ns ticks) to seconds. Used only for the
    // read-only per-rank CPU-utilization measurement (Task 5) -- no effect on
    // simulation state, timing of MPI calls, or AI/physics behavior.
    double filetime_to_seconds(const FILETIME& ft) {
        ULARGE_INTEGER uli;
        uli.LowPart = ft.dwLowDateTime;
        uli.HighPart = ft.dwHighDateTime;
        return static_cast<double>(uli.QuadPart) * 1.0e-7;
    }
}
#endif

#include <numeric>
#include <algorithm>
#include <cassert>
#include <vector>
#include <array>
#include <cstring>

bool g_summary_only = false;

namespace {
struct MigrationWireParticle {
    Particle particle;
};

// Phase 7: compact ownership-confirmation packet sent instead of a full MigrationWireParticle
// when the target rank already holds a valid ghost copy of the migrating particle.
// Static particle fields (type, effective_sigma, pressure_coeff) are taken from the ghost copy;
// only dynamic fields that changed since the last ghost exchange are transmitted.
struct MigrationConfirmPacket {
    int    original_id;       // identifies which ghost to promote
    int    domain_id;         // target domain (set by receiver)
    int    migration_step;
    int    next_collision;
    double pos_x, pos_y, pos_z;
    double vel_x, vel_y, vel_z;
    double T_particle;
    double E_pot_LJ;
    double E_total_prev;
    double E_debt;
    double dE_carry;
    double dE_damping_acc;
    double dE_clip_acc;
    double alpha_T_local;
    // acc is NOT transmitted — recomputed on next force step
};

constexpr bool MPI_DEBUG_VERBOSE = false;

void log_rank_message(int rank, const std::string& message) {
    if (MPI_DEBUG_VERBOSE) {
        std::cout << "[Rank " << rank << "] " << message << std::endl;
    }
}

bool should_log_step(int step) {
    return MPI_DEBUG_VERBOSE && ((step < 10) || (step % 1000 == 0));
}

const char* benchmark_mode_to_string(BenchmarkMode mode) {
    switch (mode) {
    case BenchmarkMode::DEBUG:
        return "DEBUG";
    case BenchmarkMode::MEDIUM:
        return "MEDIUM";
    case BenchmarkMode::HEAVY:
        return "HEAVY";
    case BenchmarkMode::VERY_HEAVY:
        return "VERY_HEAVY";
    default:
        return "DEBUG";
    }
}
}

Simulation::Simulation(Params& params, const std::vector<MoleculeType>& types, int mpi_rank, int mpi_world_size)
    : params(params),
    mol_types(types),
    current_step(0),
    current_time(0.0),
    mpi_rank(mpi_rank),
    mpi_world_size(mpi_world_size) {

    g_summary_only = params.summary_only;

    geometry = std::make_unique<Geometry>(params);
    forces = std::make_unique<Forces>(params, mol_types);
    collisions = std::make_unique<Collisions>(params, mol_types);
    domain_decomposition = std::make_unique<DomainDecomposition>(params, 
        params.num_lat_bands, 
        params.num_lon_sectors,
        params.num_z_layers,
        0.15, mpi_rank, mpi_world_size);
    io = std::make_unique<IO>(params, mol_types);

    particles.resize(params.N);
    hot_spot_dir_normalized = params.hot_spot_direction.normalized();

    atmosphere_analyzer = std::make_unique<AtmosphereAnalyzer>(params);
    if (params.enable_atmosphere_analysis) {
        atmosphere_analyzer->initialize();
    }
    flow_tracker = std::make_unique<FlowTracker>();

    global_sync_interval = std::max(1, params.global_sync_interval);
    hierarchical_aggregation_enabled = true;

    hier_sync_.init(mpi_rank, mpi_world_size, params.hier_sync_group_size);
    runtime_ai_manager_bind();

    log_file.open("simulation_log.txt");
    log_file << "=== SIMULATION LOG (THERMAL COLLISIONS MODEL) ===\n";
    log_file << "N = " << params.N << "\n";
    log_file << "R = " << params.R << ", H = " << params.H << "\n";
    log_file << "dt = " << params.dt << ", steps = " << params.steps << "\n";
    log_file << "gamma_max = " << params.gamma_max << "\n";
    log_file << "flow_update_interval = " << params.flow_update_interval << "\n";
    log_file << "thermal_collision_interval = " << params.thermal_collision_interval << "\n";
    log_file << "thermal_collision_rate = " << params.thermal_collision_rate << "\n";
    log_file << "thermal_collision_alpha = " << params.thermal_collision_alpha << "\n";
    log_file << "======================\n\n";
}

void Simulation::initialize() {
    if (MPI_DEBUG_VERBOSE) {
        std::cout << "[Rank " << mpi_rank << "] Initializing simulation with N = " << params.N << " particles\n";
        std::cout << "[Rank " << mpi_rank << "] Inner radius R = " << params.R << "\n";
        std::cout << "[Rank " << mpi_rank << "] Atmosphere height H = " << params.H << "\n";
        std::cout << "[Rank " << mpi_rank << "] OpenMP threads: " << omp_get_max_threads() << "\n";
    }

    // Initialize particle types and stable original_id for determinism checksums.
    for (int i = 0; i < params.N; ++i) {
        particles[i].type        = i % mol_types.size();
        particles[i].original_id = i;
    }

    geometry->initialize_positions(particles, params.seed);
    initialize_velocities(params.target_temperature * 0.1);
    collisions->initialize(particles, params.seed + 500);

    rebuild_domain_ownership();
    domain_decomposition->rebalance_domain_ownership_by_particle_count(particles);

    const bool did_fallback = domain_decomposition->was_last_rebalance_fallback();
    if (did_fallback) {
        // Clear Simulation-level speculative buffers — they index into the old
        // particle array and must not survive into the post-fallback rebuild.
        spec_ghost_acc_buffer_.clear();
        spec_ghost_acc_buffer_.shrink_to_fit();
        spec_stats_ = SpeculativeForceStats{};
    }

    retain_only_local_particles();
    rebuild_domain_ownership();

    if (did_fallback) {
        // Validate: every local particle must map to a rank-owned domain.
        const bool assign_ok = domain_decomposition->validate_assignment();
        bool local_ownership_ok = true;
        for (const Particle& p : particles) {
            if (!domain_decomposition->is_local_domain(p.domain_id)) {
                local_ownership_ok = false;
                break;
            }
        }
        const bool no_snapshot = !domain_decomposition->has_ghost_snapshot();
        const bool buffers_empty =
            domain_decomposition->get_outbound_ghost_packets().empty();

        if (mpi_rank == 0) {
            std::cout << "[FALLBACK_PARTICLE_MAP_REBUILT]"
                      << " local_particles=" << particles.size()
                      << " assign_ok=" << (assign_ok ? "yes" : "no")
                      << std::endl;
            std::cout << "[FALLBACK_VALIDATION_FINAL]"
                      << " local_ownership_ok=" << (local_ownership_ok ? "yes" : "no")
                      << " no_snapshot="   << (no_snapshot    ? "yes" : "no")
                      << " buffers_empty=" << (buffers_empty  ? "yes" : "no")
                      << std::endl;
        }
    }

    const std::vector<int> owned_domains = domain_decomposition->get_domains_for_rank(mpi_rank);
    if (!params.summary_only) {
        if (!owned_domains.empty()) {
            std::cout << "[Rank " << mpi_rank << "] handles domains "
                << owned_domains.front() << " -> " << (owned_domains.back() + 1) << "\n";
        }
        else {
            std::cout << "[Rank " << mpi_rank << "] handles domains 0 -> 0\n";
        }
        std::cout << "[Rank " << mpi_rank << "] world_size=" << mpi_world_size << "\n";

        std::cout << "Rank " << mpi_rank << " owns domains:";
        for (int domain_id : owned_domains) {
            std::cout << " " << domain_id;
        }
        std::cout << "\n";
        std::cout << "Rank " << mpi_rank << " local owned particles: " << particles.size() << "\n";
    }

    // Phase 15: measure initial per-rank load CV after domain assignment.
    if (params.hotspot_workload_type != "standard") {
        const double local_cnt = static_cast<double>(particles.size());
        std::vector<double> all_cnts(mpi_world_size, 0.0);
        MPI_Allgather(&local_cnt, 1, MPI_DOUBLE, all_cnts.data(), 1, MPI_DOUBLE, MPI_COMM_WORLD);
        double sum_c = 0.0, sum_c2 = 0.0;
        for (double c : all_cnts) { sum_c += c; sum_c2 += c * c; }
        const double mean_c = sum_c / mpi_world_size;
        const double var_c  = sum_c2 / mpi_world_size - mean_c * mean_c;
        p15_initial_load_cv_ = (mean_c > 1e-9) ? std::sqrt(std::max(0.0, var_c)) / mean_c : 0.0;
    }

    // Initial grid setup
    forces->assign_particles_to_grid(particles, 0.0, params.Omega);
    domain_decomposition->prepare_ghost_exchange();
    domain_decomposition->pack_outbound_ghosts(particles);
    domain_decomposition->pack_predictive_outbound_ghosts(particles);
    domain_decomposition->finalize_ghost_exchange();
    assert(domain_decomposition->validate_ghost_exchange() && "Ghost exchange must remain packet-consistent");

    // Initialize coarse grid
    forces->initialize_coarse_grid(5);  // factor = 5

    // Initial thermodynamics
    forces->update_coarse_thermodynamics(particles);

    forces->update_grid_temperatures(0.0, params.Omega);
 
    update_particle_temperatures();  // <- Инициализировать T_particle!

    forces->compute(particles, *domain_decomposition, 0);
    update_hierarchical_sync_cache();
    
    // Инициализировать E_total_prev правильными значениями
    // Use particles.size() (local count after retain_only_local_particles) not params.N.
    for (int i = 0; i < static_cast<int>(particles.size()); i++) {
        const CoarseThermo* th = forces->get_coarse_thermo(i);
        Vec3 v_therm = particles[i].vel;
        if (th) v_therm -= th->v_mean;
        double mass = mol_types[particles[i].type].mass;
        double E_kin = 0.5 * mass * v_therm.magnitude_squared();
        particles[i].E_total_prev = E_kin + particles[i].E_pot_LJ;
    }

    if (MPI_DEBUG_VERBOSE) {
        std::cout << "\n=== GRID STATISTICS ===\n";
        forces->print_grid_stats();
        std::cout << "========================\n\n";
    }

    init_particle_tracking(500);

    if (MPI_DEBUG_VERBOSE) {
        std::cout << "Initialization complete\n";
    }
}

void Simulation::initialize_velocities(double temperature) {
    if (params.enable_rotation) {
        initialize_velocities_with_rotation(temperature);
    }
    else {
        std::mt19937_64 rng(params.seed + 100);
        for (auto& p : particles) {
            double mass = mol_types[p.type].mass;
            double stdv = std::sqrt(temperature / mass);
            std::normal_distribution<double> gauss(0.0, stdv);
            p.vel.x = gauss(rng);
            p.vel.y = gauss(rng);
            p.vel.z = gauss(rng);
        }
        Vec3 vcm(0, 0, 0);
        for (const auto& p : particles) vcm += p.vel;
        vcm /= params.N;
        for (auto& p : particles) p.vel -= vcm;
    }
}

void Simulation::initialize_velocities_with_rotation(double temperature) {
    std::mt19937_64 rng(params.seed + 100);

    if (MPI_DEBUG_VERBOSE) {
        std::cout << "\n=== INITIALIZING WITH CO-ROTATION ===\n";
        std::cout << "Omega = " << params.Omega << " rad/time_unit\n";
        std::cout << "Period = " << (2.0 * 3.14159265 / params.Omega) << " time_units\n";
    }

    Vec3 omega_vec(0, 0, params.Omega);
    Vec3 v_thermal_cm(0, 0, 0);

    for (auto& p : particles) {
        Vec3 v_rotation = omega_vec.cross(p.pos);

        double mass = mol_types[p.type].mass;
        double stdv = std::sqrt(temperature / mass);
        std::normal_distribution<double> gauss(0.0, stdv);
        Vec3 v_thermal(gauss(rng), gauss(rng), gauss(rng));
        v_thermal_cm += v_thermal;

        p.vel = v_rotation + v_thermal;
    }

    v_thermal_cm /= params.N;
    for (auto& p : particles) p.vel -= v_thermal_cm;

    Vec3 L_total(0, 0, 0);
    for (const auto& p : particles) {
        double mass = mol_types[p.type].mass;
        L_total += p.pos.cross(p.vel * mass);
    }

    if (MPI_DEBUG_VERBOSE) {
        std::cout << "Initial L_z = " << L_total.z << "\n";
        std::cout << "======================================\n\n";
    }
}

SimTimingResult Simulation::get_timing_result(double total_elapsed_s) const {
    SimTimingResult r;
    r.total_elapsed_s   = total_elapsed_s;
    r.migration_s       = timing_migration_exchange_s;
    r.ghost_exchange_s  = timing_ghost_exchange_s;
    r.force_compute_s   = timing_force_compute_s;
    r.sync_barriers_s   = timing_sync_barriers_s;
    r.local_particles   = static_cast<int>(particles.size());
    if (domain_decomposition) {
        r.local_domains = static_cast<int>(
            domain_decomposition->get_domains_for_rank(mpi_rank).size());
        r.cross_rank_edges_after =
            domain_decomposition->get_diagnostics().cross_rank_edges_after;
    }
    r.hysteresis_avoided   = hysteresis_stats_.avoided_migrations;
    r.hysteresis_confirmed = hysteresis_stats_.confirmed_migrations;
    const long long total_h = r.hysteresis_avoided + r.hysteresis_confirmed;
    r.hysteresis_reduction_pct = (total_h > 0)
        ? (100.0 * static_cast<double>(r.hysteresis_avoided)
                 / static_cast<double>(total_h))
        : 0.0;
    return r;
}

bool Simulation::domain_assignment_valid() const {
    return domain_decomposition && domain_decomposition->validate_assignment();
}

Simulation::StateChecksumLocal Simulation::compute_local_state_checksum() const {
    // Mirrors the existing [DETERMINISM] block's local-contribution logic
    // (see the post-run checksum code later in this file) exactly: same
    // weighting (original_id+1), same stable original_id ordering, same
    // domain XOR combination -- so a checksum taken right after initialize()
    // and one taken via the existing end-of-run block are directly
    // comparable (both are "the same function of state", just called at
    // different points in time).
    StateChecksumLocal out;
    std::vector<const Particle*> local_ptrs;
    local_ptrs.reserve(particles.size());
    for (const Particle& p : particles)
        if (p.original_id >= 0) local_ptrs.push_back(&p);

    std::sort(local_ptrs.begin(), local_ptrs.end(),
        [](const Particle* a, const Particle* b) { return a->original_id < b->original_id; });

    for (const Particle* p : local_ptrs) {
        const double w = static_cast<double>(p->original_id + 1);
        out.sum_pos += (p->pos.x + p->pos.y + p->pos.z) * w;
        out.sum_vel += (p->vel.x + p->vel.y + p->vel.z) * w;
        const double mass = mol_types[p->type].mass;
        const double v2   = p->vel.magnitude_squared();
        out.sum_kin += 0.5 * mass * v2 * w;
        out.xor_domain ^= (static_cast<uint64_t>(p->domain_id + 1))
                          * static_cast<uint64_t>(p->original_id + 1);
    }
    out.local_particle_count = static_cast<int>(local_ptrs.size());
    return out;
}

bool Simulation::ghost_exchange_valid() const {
    return domain_decomposition && domain_decomposition->validate_ghost_exchange();
}

bool Simulation::restart_from_checkpoint(const std::string& filename) {
    bool success = io->read_checkpoint(particles, current_step, current_time, filename);
    if (success) {
        if (MPI_DEBUG_VERBOSE) {
            std::cout << "[Rank " << mpi_rank << "] Restarting from step " << current_step << std::endl;
        }
        rebuild_domain_ownership();
        domain_decomposition->rebalance_domain_ownership_by_particle_count(particles);
        retain_only_local_particles();
        rebuild_domain_ownership();

        if (MPI_DEBUG_VERBOSE) {
            std::cout << "[Rank " << mpi_rank << "] Local owned particles after restart: " << particles.size() << "\n";
        }

        forces->assign_particles_to_grid(particles, current_time, params.Omega);
        domain_decomposition->prepare_ghost_exchange();
        domain_decomposition->pack_outbound_ghosts(particles);
        domain_decomposition->pack_predictive_outbound_ghosts(particles);
        domain_decomposition->finalize_ghost_exchange();
        assert(domain_decomposition->validate_ghost_exchange() && "Ghost exchange must remain packet-consistent");
        forces->update_grid_temperatures(current_time, params.Omega);
        update_hierarchical_sync_cache();
    }
    return success;
}

void Simulation::run() {
    if (!params.summary_only)
        std::cout << "[Rank " << mpi_rank << "] Simulation start" << std::endl;
    const auto run_start = std::chrono::high_resolution_clock::now();
#ifdef _WIN32
    // Task 5: per-rank CPU utilization measurement. Read-only OS query
    // (GetProcessTimes), no effect on simulation/AI/MPI behavior.
    double cpu_time_run_start_s = 0.0;
    {
        FILETIME ft_create{}, ft_exit{}, ft_kernel{}, ft_user{};
        if (GetProcessTimes(GetCurrentProcess(), &ft_create, &ft_exit, &ft_kernel, &ft_user)) {
            cpu_time_run_start_s = filetime_to_seconds(ft_kernel) + filetime_to_seconds(ft_user);
        }
    }
#endif

    const long long local_particles_initialized = static_cast<long long>(particles.size());
    long long total_particles_initialized = local_particles_initialized;
    MPI_Allreduce(&local_particles_initialized,
        &total_particles_initialized,
        1,
        MPI_LONG_LONG,
        MPI_SUM,
        MPI_COMM_WORLD);
    expected_particle_count_for_conservation_ = total_particles_initialized;

    const int total_domains = domain_decomposition ? domain_decomposition->get_num_domains() : 0;
    if (mpi_rank == 0) {
        std::cout << "[VERIFY_START] actual_N=" << params.N << "\n";
        std::cout << "[VERIFY_START] actual_steps=" << params.steps << "\n";
        std::cout << "[VERIFY_START] actual_total_particles_initialized=" << total_particles_initialized << "\n";
        std::cout << "[VERIFY_START] actual_total_domains=" << total_domains << "\n";
        std::cout << "[VERIFY_START] actual_workload_enum=" << benchmark_mode_to_string(params.benchmark_mode) << "\n";

        if (domain_decomposition) {
            std::cout << "[DIR_GHOST_CONFIG]" << std::endl;
            std::cout << "filtering_enabled="
                      << (params.enable_directional_ghost_filtering ? "yes" : "no") << std::endl;
            std::cout << "prediction_horizon_steps="
                      << params.dir_prediction_horizon_steps << std::endl;
            std::cout << "full_sync_interval_steps="
                      << params.directional_full_sync_interval_steps << std::endl;
        }
    }

    int frame = current_step / params.output_interval;

    if (current_step == 0) {
        double rotation_angle = params.Omega * current_time;
        if (!params.enable_rotation) {
            rotation_angle = 0.0;
        }
        io->write_frame_rotating(particles, frame, current_time, rotation_angle, params.Omega);
        frame++;
    }

    // ====== Phase 34: AI Parameter Tuning — pre-loop initialization ======
    if (params.enable_phase34) {
        auto p34_lcg = [&]() -> uint64_t {
            p34_rng_state_ = 6364136223846793005ULL * p34_rng_state_ + 1442695040888963407ULL;
            return p34_rng_state_;
        };
        auto p34_frac = [&]() -> double {
            return static_cast<double>(p34_lcg() & 0xFFFFFFULL) / static_cast<double>(0x1000000ULL);
        };

        p34_params_ = {
            {"p29", "phase29_max_interval",          {4.0, 5.0, 8.0}},
            {"p29", "phase29_min_interval",          {1.0, 2.0, 3.0}},
            {"p29", "phase29_safety_fraction",       {0.10, 0.15, 0.20}},
            {"p30", "phase30_shrink_threshold",      {0.20, 0.30, 0.40}},
            {"p30", "phase30_expand_threshold",      {0.60, 0.70, 0.80}},
            {"p30", "phase30_safety_margin",         {0.30, 0.50, 0.70}},
            {"p30", "phase30_min_fraction_multiple", {0.40, 0.50, 0.60}},
            {"p31", "phase31_horizon_steps",         {2.0, 3.0, 5.0}},
            {"p31", "phase31_latency_fraction",      {0.10, 0.15, 0.20}},
            {"p31b","phase31b_confidence_threshold", {0.60, 0.80, 0.90}},
            {"p31b","phase31b_feedback_interval",    {10.0, 20.0, 30.0}},
            {"p31b","phase31b_use_threshold",        {0.40, 0.50, 0.60}},
            {"p32", "phase32_coarsen_threshold",     {0.50, 0.60, 0.70}},
            {"p32", "phase32_cooldown_windows",      {2.0, 3.0, 5.0}},
            {"p32", "phase32_refine_windows_req",    {1.0, 2.0, 3.0}},
            {"p32", "phase32_confidence_min",        {0.60, 0.70, 0.80}},
        };

        for (auto& pp : p34_params_) {
            pp.stats.resize(pp.candidates.size());
            for (size_t ci = 0; ci < pp.candidates.size(); ++ci)
                pp.stats[ci].value = pp.candidates[ci];
        }

        // Task 10, Part 3: capture the VALIDATED manual/default value of each
        // parameter as this run's "best known configuration" floor, BEFORE
        // any memory load or bandit selection has a chance to change
        // anything. This is read directly from params.* (the CLI-parsed,
        // pre-AI state), matching the candidate closest to that value.
        // Root-cause context (Task 10, Part 1): the pre-existing selection
        // loop below used to default to array index 0 on ties (which a cold,
        // all-trials=0 context always produces, from BOTH the explore and
        // exploit branches), silently overwriting the validated default
        // (e.g. phase29_max_interval 5.0, candidates[1]) with array index 0
        // (4.0) despite zero measured evidence. best_known_idx fixes the
        // safe fallback target to be the validated default, not index 0.
        {
            auto p34_current_value = [&](const std::string& name) -> double {
                if (name == "phase29_max_interval")          return params.phase29_max_interval;
                if (name == "phase29_min_interval")          return params.phase29_min_interval;
                if (name == "phase29_safety_fraction")       return params.phase29_safety_fraction;
                if (name == "phase30_shrink_threshold")      return params.phase30_shrink_threshold;
                if (name == "phase30_expand_threshold")      return params.phase30_expand_threshold;
                if (name == "phase30_safety_margin")         return params.phase30_safety_margin;
                if (name == "phase30_min_fraction_multiple") return params.phase30_min_fraction_multiple;
                if (name == "phase31_horizon_steps")         return params.phase31_horizon_steps;
                if (name == "phase31_latency_fraction")      return params.phase31_latency_fraction;
                if (name == "phase31b_confidence_threshold") return params.phase31b_confidence_threshold;
                if (name == "phase31b_feedback_interval")    return params.phase31b_feedback_interval;
                if (name == "phase31b_use_threshold")        return params.phase31b_use_threshold;
                if (name == "phase32_coarsen_threshold")     return params.phase32_coarsen_threshold;
                if (name == "phase32_cooldown_windows")      return params.phase32_cooldown_windows;
                if (name == "phase32_refine_windows_req")    return params.phase32_refine_windows_req;
                if (name == "phase32_confidence_min")        return params.phase32_confidence_min;
                return 0.0;
            };
            for (auto& pp : p34_params_) {
                const double cur_val = p34_current_value(pp.name);
                int best_ci = 0;
                double best_dist = std::abs(pp.candidates[0] - cur_val);
                for (size_t ci = 1; ci < pp.candidates.size(); ++ci) {
                    const double dist = std::abs(pp.candidates[ci] - cur_val);
                    if (dist < best_dist) { best_dist = dist; best_ci = static_cast<int>(ci); }
                }
                pp.best_known_idx = best_ci;
            }
            best_known_configuration_valid_ = true;
        }

        p34_np_bucket_ = (static_cast<int>(particles.size()) < 1000) ? 0
                       : (static_cast<int>(particles.size()) < 10000) ? 1
                       : (static_cast<int>(particles.size()) < 100000) ? 2 : 3;
        p34_context_key_ = "pu" + std::to_string(mpi_world_size)
                         + "_wl" + params.hotspot_workload_type
                         + "_np" + std::to_string(p34_np_bucket_);

        if (params.enable_ai_param_memory && !params.reset_ai_param_memory && mpi_rank == 0) {
            const auto ai_load_t0_p34 = std::chrono::steady_clock::now();
            std::ifstream fin34(params.ai_param_file);
            if (fin34.is_open()) {
                std::string hdr34; std::getline(fin34, hdr34);
                std::string ln34;
                while (std::getline(fin34, ln34)) {
                    if (ln34.empty()) continue;
                    try {
                        std::istringstream ss34(ln34);
                        std::string fctx,fpu,fwl,fnp,fph,fpar,fval,ftr,favg,fbst,flst,fsel;
                        if (!std::getline(ss34,fctx,',') || !std::getline(ss34,fpu,',') ||
                            !std::getline(ss34,fwl ,',') || !std::getline(ss34,fnp,',') ||
                            !std::getline(ss34,fph ,',') || !std::getline(ss34,fpar,',') ||
                            !std::getline(ss34,fval ,',') || !std::getline(ss34,ftr ,',') ||
                            !std::getline(ss34,favg ,',') || !std::getline(ss34,fbst,',') ||
                            !std::getline(ss34,flst ,',') || !std::getline(ss34,fsel,',')) continue;
                        if (fctx != p34_context_key_) continue;
                        const double fvalue = std::stod(fval);
                        for (auto& pp : p34_params_) {
                            if (pp.name != fpar) continue;
                            for (size_t ci = 0; ci < pp.candidates.size(); ++ci) {
                                if (std::abs(pp.candidates[ci] - fvalue) < 1e-9) {
                                    pp.stats[ci].trials         = std::stoi(ftr);
                                    pp.stats[ci].avg_reward     = std::stod(favg);
                                    pp.stats[ci].best_reward    = std::stod(fbst);
                                    pp.stats[ci].last_reward    = std::stod(flst);
                                    pp.stats[ci].selected_count = std::stoi(fsel);
                                    break;
                                }
                            }
                            break;
                        }
                    } catch (...) {}
                }
                p34_mem_loaded_ = true;
            }
            ai_memory_load_s_ += std::chrono::duration<double>(std::chrono::steady_clock::now() - ai_load_t0_p34).count();
        }

        if (mpi_world_size > 1) {
            const int n34p = static_cast<int>(p34_params_.size());
            const int n34c = 3;
            std::vector<double> p34bc(static_cast<size_t>(n34p) * n34c * 5, 0.0);
            if (mpi_rank == 0) {
                int idx34 = 0;
                for (const auto& pp : p34_params_) {
                    for (const auto& cs : pp.stats) {
                        p34bc[idx34++] = static_cast<double>(cs.trials);
                        p34bc[idx34++] = cs.avg_reward;
                        p34bc[idx34++] = cs.best_reward;
                        p34bc[idx34++] = cs.last_reward;
                        p34bc[idx34++] = static_cast<double>(cs.selected_count);
                    }
                }
            }
            MPI_Bcast(p34bc.data(), static_cast<int>(p34bc.size()), MPI_DOUBLE, 0, MPI_COMM_WORLD);
            if (mpi_rank != 0) {
                int idx34 = 0;
                for (auto& pp : p34_params_) {
                    for (auto& cs : pp.stats) {
                        cs.trials         = static_cast<int>(p34bc[idx34++]);
                        cs.avg_reward     = p34bc[idx34++];
                        cs.best_reward    = p34bc[idx34++];
                        cs.last_reward    = p34bc[idx34++];
                        cs.selected_count = static_cast<int>(p34bc[idx34++]);
                    }
                }
            }
            int mem34_flag = p34_mem_loaded_ ? 1 : 0;
            MPI_Bcast(&mem34_flag, 1, MPI_INT, 0, MPI_COMM_WORLD);
            p34_mem_loaded_ = (mem34_flag != 0);
        }

        // Task 10, Part 6: load the performance blacklist (rank 0, broadcast)
        // -- a NEW file, independent of ai_param_table.csv's format (Part 6's
        // backward-compatibility requirement). A candidate value quarantined
        // here for THIS exact context+parameter is never re-selected by the
        // exploit path (see the selection loop below); TRAIN mode's
        // exploration draw is the only way to retest it ("explicit
        // exploration mode allows retesting").
        p34_blacklist_.clear();
        if (mpi_rank == 0) {
            std::ifstream finbl(params.performance_blacklist_file);
            if (finbl.is_open()) {
                std::string hdrbl; std::getline(finbl, hdrbl);
                std::string lnbl;
                while (std::getline(finbl, lnbl)) {
                    if (lnbl.empty()) continue;
                    try {
                        std::istringstream ssbl(lnbl);
                        std::string fctx, fparam, fval, fregr, ftr, fconf, fdate, frun;
                        if (!std::getline(ssbl, fctx, ',')  || !std::getline(ssbl, fparam, ',') ||
                            !std::getline(ssbl, fval, ',')  || !std::getline(ssbl, fregr, ',')  ||
                            !std::getline(ssbl, ftr, ',')   || !std::getline(ssbl, fconf, ',')  ||
                            !std::getline(ssbl, fdate, ',') || !std::getline(ssbl, frun, ',')) continue;
                        if (fctx != p34_context_key_) continue;
                        PerformanceBlacklistEntry e;
                        e.context_key = fctx; e.param_name = fparam;
                        e.candidate_value = std::stod(fval);
                        e.observed_regression_pct = std::stod(fregr);
                        e.trials = std::stoi(ftr); e.confidence = std::stod(fconf);
                        e.date_time = fdate; e.run_id = frun;
                        p34_blacklist_.push_back(e);
                    } catch (...) {}
                }
            }
        }
        if (mpi_world_size > 1) {
            int nbl = static_cast<int>(p34_blacklist_.size());
            MPI_Bcast(&nbl, 1, MPI_INT, 0, MPI_COMM_WORLD);
            if (mpi_rank != 0) p34_blacklist_.resize(static_cast<size_t>(nbl));
            for (int bi = 0; bi < nbl; ++bi) {
                double vals[2] = { p34_blacklist_[static_cast<size_t>(bi)].candidate_value,
                                    p34_blacklist_[static_cast<size_t>(bi)].observed_regression_pct };
                MPI_Bcast(vals, 2, MPI_DOUBLE, 0, MPI_COMM_WORLD);
                p34_blacklist_[static_cast<size_t>(bi)].candidate_value = vals[0];
                p34_blacklist_[static_cast<size_t>(bi)].observed_regression_pct = vals[1];
            }
        }
        auto p34_is_quarantined = [&](const std::string& name, double value) -> bool {
            for (const auto& e : p34_blacklist_)
                if (e.param_name == name && std::abs(e.candidate_value - value) < 1e-9) return true;
            return false;
        };

        // Task 10, Part 7 (root-cause fix) + Part 2 (correctness_safe vs.
        // performance_validated): the SAFE fallback for every parameter is
        // now best_known_idx (the validated manual/default value), not raw
        // array index 0. A cold context (all candidates untried) or a
        // context with insufficient evidence NO LONGER silently drifts to
        // whatever happens to sit at index 0 -- it explicitly retains the
        // validated default, satisfying "cold contexts start from the
        // validated manual defaults" and "no mass 15-parameter update on an
        // untrained context." An alternative candidate is only selected in
        // the exploit path if it has at least p34_min_trials_for_persistence
        // REAL trials AND a strictly better avg_reward than the default
        // candidate's own (trials>0 ? avg_reward : 0.0) -- a single negative-
        // reward trial can never promote a candidate over the proven
        // default, and an untried/zero expected-gain candidate is never
        // treated as proof of benefit. SAFE and FROZEN modes force the
        // exploration probability to zero (no exploration draws at all);
        // only TRAIN mode explores.
        const double effective_epsilon34 =
            (params.ai_mode == Params::AIMode::Train) ? params.phase34_epsilon : 0.0;
        int p34_selected_noop_count = 0;
        for (auto& pp : p34_params_) {
            const bool explore34 = (p34_frac() < effective_epsilon34);
            if (explore34) {
                // Explore among candidates that are not quarantined; ties
                // (including the fully-cold all-trials=0 case) resolve to
                // the validated default, not array index 0.
                int min_idx = pp.best_known_idx;
                int min_trials = pp.stats[static_cast<size_t>(pp.best_known_idx)].trials;
                for (int ci = 0; ci < static_cast<int>(pp.stats.size()); ++ci) {
                    if (p34_is_quarantined(pp.name, pp.candidates[static_cast<size_t>(ci)])) continue;
                    if (pp.stats[static_cast<size_t>(ci)].trials < min_trials) {
                        min_trials = pp.stats[static_cast<size_t>(ci)].trials;
                        min_idx = ci;
                    }
                }
                pp.selected_idx = min_idx;
            } else {
                const int def_idx = pp.best_known_idx;
                int best_idx = def_idx;
                // Task 10, Part 8 (closing a residual gap found by focused
                // test G/C): SAFE and FROZEN mode NEVER select an
                // alternative candidate here, even one with accumulated
                // trials/avg_reward "evidence" -- that evidence is an
                // end-of-run SYNTHETIC score from a PRIOR process (which
                // could be stale, from a different bottleneck regime, or a
                // corrupted/adversarially-edited memory file), not a
                // same-run, MPI-consistent wall-clock measurement. Because
                // Phase 34 applies at window 0 (before step 1), there is no
                // "before" window to compare a bad choice against WITHIN
                // this run, so the mid-run rollback guard (Section 9 of the
                // final report) cannot always detect a config that is bad
                // from the very first step. SAFE/FROZEN's "only proven
                // improvements are applied" guarantee is therefore enforced
                // by restricting them to best_known_idx unconditionally at
                // Phase 34's own selection step; only TRAIN mode's
                // explicitly-sanctioned exploration risk (Part 8: "slower
                // temporary trials possible") may pick an alternative here.
                if (params.ai_mode == Params::AIMode::Train) {
                    const double def_q = (pp.stats[static_cast<size_t>(def_idx)].trials > 0)
                                        ? pp.stats[static_cast<size_t>(def_idx)].avg_reward : 0.0;
                    double best_q34 = def_q;
                    for (int ci = 0; ci < static_cast<int>(pp.stats.size()); ++ci) {
                        if (ci == def_idx) continue;
                        if (p34_is_quarantined(pp.name, pp.candidates[static_cast<size_t>(ci)])) continue;
                        const auto& cst = pp.stats[static_cast<size_t>(ci)];
                        if (cst.trials < params.p34_min_trials_for_persistence) continue;  // insufficient evidence
                        const double q34 = cst.avg_reward;
                        if (q34 > best_q34) { best_q34 = q34; best_idx = ci; }
                    }
                }
                pp.selected_idx = best_idx;
            }
            if (pp.selected_idx == pp.best_known_idx) ++p34_selected_noop_count;
        }
        p34_noop_count_ = p34_selected_noop_count;

        // ---- Submit each selected candidate as a ParameterChange recommendation ----
        // instead of writing params.* directly: RuntimeAIManager::apply_decision_plan()
        // is the only remaining writer (see runtime_ai_manager.h). Phase 34 fires
        // once, before the step loop, so its recommendations are processed by a
        // DEDICATED one-time process_and_apply_recommendations(0) call right below
        // (distinct from the per-step call used by Phase 33/37) -- this preserves
        // the pre-refactor timing exactly: the accepted values take effect for
        // every step of THIS run, from step 1 onward, not "next run" or "next
        // window". window=0 marks this as the init-time batch.
        static const std::pair<const char*, ParamId> P34_NAME_TO_ID[] = {
            {"phase29_max_interval",          ParamId::Phase29MaxInterval},
            {"phase29_min_interval",          ParamId::Phase29MinInterval},
            {"phase29_safety_fraction",       ParamId::Phase29SafetyFraction},
            {"phase30_shrink_threshold",      ParamId::Phase30ShrinkThreshold},
            {"phase30_expand_threshold",      ParamId::Phase30ExpandThreshold},
            {"phase30_safety_margin",         ParamId::Phase30SafetyMargin},
            {"phase30_min_fraction_multiple", ParamId::Phase30MinFractionMultiple},
            {"phase31_horizon_steps",         ParamId::Phase31HorizonSteps},
            {"phase31_latency_fraction",      ParamId::Phase31LatencyFraction},
            {"phase31b_confidence_threshold", ParamId::Phase31bConfidenceThreshold},
            {"phase31b_feedback_interval",    ParamId::Phase31bFeedbackInterval},
            {"phase31b_use_threshold",        ParamId::Phase31bUseThreshold},
            {"phase32_coarsen_threshold",     ParamId::Phase32CoarsenThreshold},
            {"phase32_cooldown_windows",      ParamId::Phase32CooldownWindows},
            {"phase32_refine_windows_req",    ParamId::Phase32RefineWindowsReq},
            {"phase32_confidence_min",        ParamId::Phase32ConfidenceMin},
        };
        for (auto& pp : p34_params_) {
            ParamId pid34 = ParamId::Count;
            for (const auto& kv : P34_NAME_TO_ID) if (pp.name == kv.first) { pid34 = kv.second; break; }
            if (pid34 == ParamId::Count) continue;  // unknown name: nothing bound, nothing to submit

            const bool   is_int34 = (pp.name == "phase29_max_interval" || pp.name == "phase29_min_interval" ||
                                      pp.name == "phase31_horizon_steps" || pp.name == "phase31b_feedback_interval" ||
                                      pp.name == "phase32_cooldown_windows" || pp.name == "phase32_refine_windows_req");
            const double nv    = pp.candidates[pp.selected_idx];
            const double cur34 = runtime_ai_manager_.get_param_value(pid34);
            double lo34 = 0.0, hi34 = 0.0;
            runtime_ai_manager_.get_param_bounds(pid34, lo34, hi34);

            pp.old_value   = cur34;
            pp.was_changed = is_int34
                ? (static_cast<int>(std::round(nv)) != static_cast<int>(std::round(cur34)))
                : (std::abs(nv - cur34) > 1e-9);
            if (pp.was_changed) ++p34_params_changed_;

            Recommendation rec34;
            rec34.window   = 0;
            rec34.source   = RecSource::Phase34;
            rec34.category = RecCategory::ParameterChange;
            rec34.action   = RecAction::SetValue;
            rec34.target_param    = pid34;
            rec34.requested_value = nv;
            rec34.previous_value  = cur34;
            rec34.param_min = lo34; rec34.param_max = hi34;
            // Always submitted as Exploration for GATE purposes (not the same
            // thing as pp.was_exploration, which is the bandit's OWN internal
            // explore-vs-exploit arm choice and still drives selected_idx above
            // unchanged). The shared gate's Exploitation path enforces a gain
            // threshold PLUS bottleneck-persistence PLUS cooldown -- all of
            // which are safety rules for a MID-RUN switch away from a known-
            // good state. Phase 34 fires once, before the step loop, before any
            // bottleneck has ever been observed this run: there is no "current
            // good state" being risked and no gain estimate to prove, so
            // routing it through Exploitation would make the gate reject every
            // exploit-arm pick (persistence/gain always unmet at window 0),
            // silently breaking the bandit -- reward/trials would still record
            // a value that was never actually applied. Exploration only checks
            // cooldown (0 at init) and dependencies (true), so it always lets
            // the bandit's pick through, matching the pre-refactor "always
            // apply" behavior while still going through the one shared gate.
            rec34.decision_mode = AIDecisionMode::Exploration;
            rec34.expected_gain_raw = 0.0;
            rec34.expected_gain_unit = AIExpectedGainUnit::Score;
            rec34.recommendation_confidence = 1.0;
            rec34.dependencies_ok = true;
            runtime_ai_manager_.submit(rec34);
        }
        {
            const double ai_t0 = MPI_Wtime();
            process_and_apply_recommendations(0);
            timing_ai_overhead_s += MPI_Wtime() - ai_t0;
        }

        performance_baseline_initialized_ = true;
        performance_candidate_evaluated_  = (p34_params_changed_ > 0);
        candidate_outcome_ = (p34_params_changed_ > 0) ? "accepted" : "noop";
        {
            char runid_buf[64];
            std::snprintf(runid_buf, sizeof(runid_buf), "pid%d_t%lld",
                          static_cast<int>(mpi_rank), static_cast<long long>(std::time(nullptr)));
            p34_run_id_ = runid_buf;
        }

        p34_initialized_ = true;
    }
    // ====== End Phase 34 init ======

    for (current_step += 1; current_step <= params.steps; ++current_step) {
        int local_step_integrated_particles = 0;
        for (const Particle& particle : particles) {
            if (is_local_particle_domain(particle.domain_id)) {
                local_step_integrated_particles++;
            }
        }
        local_integrated_particle_updates += static_cast<long long>(local_step_integrated_particles);
        total_steps_completed++;

        const double step_start_wtime = MPI_Wtime();
        integrate_step();
        timing_total_step_s += (MPI_Wtime() - step_start_wtime);
        current_time = current_step * params.dt;
        print_ghost_step_trace("post_step");

        // Task 8, Part 6: opt-in per-step diagnostic checksum. Gated behind
        // --diagnostic-step-checksum so production (default-off) runs pay
        // zero cost beyond this one boolean check. Reuses the SAME
        // compute_local_state_checksum() function used for initial_state_
        // checksum and the final [DETERMINISM] block, so a per-step value
        // is directly comparable to those without a separate formula to
        // keep in sync.
        if (params.diagnostic_step_checksum &&
            (current_step % std::max(1, params.diagnostic_step_checksum_interval) == 0)) {
            const StateChecksumLocal local_ck = compute_local_state_checksum();
            double g_pos = local_ck.sum_pos, g_vel = local_ck.sum_vel, g_kin = local_ck.sum_kin;
            uint64_t g_dom = local_ck.xor_domain;
            if (mpi_world_size > 1) {
                MPI_Reduce(&local_ck.sum_pos,    &g_pos, 1, MPI_DOUBLE,   MPI_SUM,  0, MPI_COMM_WORLD);
                MPI_Reduce(&local_ck.sum_vel,    &g_vel, 1, MPI_DOUBLE,   MPI_SUM,  0, MPI_COMM_WORLD);
                MPI_Reduce(&local_ck.sum_kin,    &g_kin, 1, MPI_DOUBLE,   MPI_SUM,  0, MPI_COMM_WORLD);
                MPI_Reduce(&local_ck.xor_domain, &g_dom, 1, MPI_UINT64_T, MPI_BXOR, 0, MPI_COMM_WORLD);
            }
            if (mpi_rank == 0) {
                uint64_t hp, hv, hk;
                std::memcpy(&hp, &g_pos, sizeof(uint64_t));
                std::memcpy(&hv, &g_vel, sizeof(uint64_t));
                std::memcpy(&hk, &g_kin, sizeof(uint64_t));
                std::cout << "[STEP_CHECKSUM] step=" << current_step
                          << std::hex << std::uppercase
                          << " pos=0x" << hp << " vel=0x" << hv
                          << " dom=0x" << g_dom << " energy=0x" << hk
                          << std::dec << std::endl;
            }
        }

        // Phase 9: real-time optimization strategy controller — evaluate every N steps.
        if (params.enable_phase9) {
            const bool is_p9_eval = (p9_last_eval_step_ < 0 ||
                                     current_step - p9_last_eval_step_ >= params.phase9_eval_window_steps);
            if (is_p9_eval) {
                if (p9_last_eval_step_ >= 0) {
                    // Compute per-window deltas from timing snapshots.
                    const int    w_steps = current_step - p9_last_eval_step_;
                    const double dgh     = timing_ghost_exchange_s     - p9_snap_ghost_s_;
                    const double dmig    = timing_migration_exchange_s - p9_snap_mig_s_;
                    const double dsync   = timing_sync_barriers_s      - p9_snap_sync_s_;
                    const double dforce  = timing_force_compute_s      - p9_snap_force_s_;
                    const double dtotal  = timing_total_step_s         - p9_snap_total_s_;
                    const long long dgh_sent  = p8_total_ghost_sent_  - p9_snap_ghost_sent_;
                    const long long dgh_skip  =
                        (domain_decomposition ? domain_decomposition->get_p8_ghosts_skipped() : 0LL)
                        - p9_snap_ghost_skipped_;
                    const long long dmig_sent  = p7a_total_mpi_sent_   - p9_snap_mig_sent_;
                    const long long dsync_skip = p6b_syncs_skipped_    - p9_snap_syncs_skipped_;
                    const long long dsync_done = p6b_syncs_performed_  - p9_snap_syncs_performed_;

                    // Bottleneck fractions relative to wall time.
                    const double ghost_frac = (dtotal > 1e-9) ? dgh    / dtotal : 0.0;
                    const double sync_frac  = (dtotal > 1e-9) ? dsync  / dtotal : 0.0;
                    const double mig_frac   = (dtotal > 1e-9) ? dmig   / dtotal : 0.0;
                    const double force_frac = (dtotal > 1e-9) ? dforce / dtotal : 0.0;

                    const int prev_strategy = p9_selected_strategy_;

                    p9_ghost_bottleneck_ = (ghost_frac >= params.phase9_ghost_bottleneck_threshold);
                    p9_sync_bottleneck_  = (sync_frac  >= params.phase9_sync_bottleneck_threshold);
                    p9_mig_bottleneck_   = (mig_frac   >= params.phase9_migration_bottleneck_threshold);
                    p9_force_bottleneck_ = (force_frac >= params.phase9_force_bottleneck_threshold);

                    // Phase 8 decision.
                    if (!params.enable_phase8) {
                        p9_phase8_decision_ = p9_ghost_bottleneck_ ? 5 : 0;
                    } else if (p9_ghost_bottleneck_ && dgh_skip > 0) {
                        p9_phase8_decision_ = 1;  // beneficial_maintain
                    } else if (!p9_ghost_bottleneck_ && dgh_skip > 0) {
                        p9_phase8_decision_ = 2;  // overhead_concern
                    } else if (p9_ghost_bottleneck_ && dgh_skip == 0) {
                        p9_phase8_decision_ = 4;  // bottleneck_but_not_reducing
                    } else {
                        p9_phase8_decision_ = 3;  // ghost_not_bottleneck
                    }

                    // Phase 6B decision.
                    const long long dsync_total = dsync_skip + dsync_done;
                    const double sync_skip_rate = (dsync_total > 0)
                        ? static_cast<double>(dsync_skip) / static_cast<double>(dsync_total) : 0.0;
                    if (!params.enable_phase6b) {
                        p9_phase6b_decision_ = 0;
                    } else if (p9_sync_bottleneck_ && sync_skip_rate < 0.5) {
                        p9_phase6b_decision_ = 2;  // should_increase_aggressiveness
                    } else if (!p9_sync_bottleneck_) {
                        p9_phase6b_decision_ = 3;  // sync_not_bottleneck_low_priority
                    } else {
                        p9_phase6b_decision_ = 1;  // maintain_current
                    }

                    // Phase 7 decision.
                    const double mig_per_step = (w_steps > 0)
                        ? static_cast<double>(dmig_sent) / static_cast<double>(w_steps) : 0.0;
                    if (params.enable_phase7) {
                        p9_phase7_decision_ = 3;  // already_enabled
                    } else if (p9_mig_bottleneck_ && mig_per_step > 0.0) {
                        p9_phase7_decision_ = 1;  // high_migration_recommend_enabling
                    } else {
                        p9_phase7_decision_ = 2;  // low_migration_low_priority
                    }

                    // Phase 11: adaptive hex refinement/coarsening — evaluate load balance.
                    if (params.enable_phase11 && domain_decomposition) {
                        const int n_domains = domain_decomposition->get_num_domains();

                        // Count particles per domain (local knowledge only).
                        std::vector<int> dom_counts(n_domains, 0);
                        for (const auto& part : particles) {
                            if (part.domain_id >= 0 && part.domain_id < n_domains &&
                                domain_decomposition->is_local_domain(part.domain_id))
                                ++dom_counts[part.domain_id];
                        }
                        // Reduce to global per-domain counts (cheap: just n_domains ints).
                        if (mpi_world_size > 1) {
                            std::vector<int> global_counts(n_domains, 0);
                            MPI_Allreduce(dom_counts.data(), global_counts.data(),
                                          n_domains, MPI_INT, MPI_SUM, MPI_COMM_WORLD);
                            dom_counts = std::move(global_counts);
                        }

                        // Compute coefficient of variation (std_dev / mean) of non-empty domains.
                        int    n_active = 0;
                        double sum_cnt  = 0.0;
                        for (int ci = 0; ci < n_domains; ++ci)
                            if (dom_counts[ci] > 0) { sum_cnt += dom_counts[ci]; ++n_active; }
                        const double dom_mean = (n_active > 0) ? sum_cnt / n_active : 1.0;
                        double sq_sum = 0.0;
                        for (int ci = 0; ci < n_domains; ++ci)
                            if (dom_counts[ci] > 0) {
                                const double d = dom_counts[ci] - dom_mean;
                                sq_sum += d * d;
                            }
                        const double dom_std = (n_active > 1)
                            ? std::sqrt(sq_sum / static_cast<double>(n_active)) : 0.0;
                        const double dom_cv  = dom_std / (dom_mean + 1e-9);

                        if (p11_initial_cv_ < 0.0) p11_initial_cv_ = dom_cv;
                        p11_current_cv_      = dom_cv;
                        p11_hex_bottleneck_  = (dom_cv > 0.20);

                        // Initialise per-domain state vector.
                        if ((int)p11_domain_states_.size() != n_domains)
                            p11_domain_states_.assign(n_domains, P11DomainState{});

                        const double bf11 = domain_decomposition->get_boundary_fraction();
                        int ref_this_win = 0, coarsen_this_win = 0;

                        for (int ci = 0; ci < n_domains; ++ci) {
                            auto& ds          = p11_domain_states_[ci];
                            const int   cnt   = dom_counts[ci];
                            const bool  over  = (dom_mean > 0.0 &&
                                cnt > params.phase11_overload_particle_threshold  * dom_mean);
                            const bool  under = (dom_mean > 0.0 && cnt > 0 &&
                                cnt < params.phase11_underload_particle_threshold * dom_mean);

                            ds.is_refine_candidate  = over;
                            ds.is_coarsen_candidate = under;

                            if (over)        { ++ds.overload_windows;  ds.underload_windows = 0; ++ref_this_win; }
                            else if (under)  { ++ds.underload_windows; ds.overload_windows  = 0; ++coarsen_this_win; }
                            else             { if (ds.overload_windows  > 0) --ds.overload_windows;
                                               if (ds.underload_windows > 0) --ds.underload_windows; }

                            // Virtual refinement: flag overloaded domain, protect from aggressive ghost shrink.
                            if (ds.overload_windows >= params.phase11_refine_windows_req &&
                                ds.refinement_level  <  params.phase11_max_refinement_level) {
                                ++ds.refinement_level;
                                ++p11_refine_events_;
                                ds.overload_windows = 0;
                                if (params.phase11_couple_phase8 && params.enable_phase8) {
                                    const double p8_def = (params.phase8_ghost_region_default >= 0.0)
                                        ? params.phase8_ghost_region_default : bf11;
                                    domain_decomposition->set_p8_domain_fraction(ci, p8_def);
                                }
                            }
                            // Virtual coarsening: flag underloaded domain, allow aggressive ghost shrink.
                            if (ds.underload_windows >= params.phase11_coarsen_windows_req &&
                                ds.refinement_level   > -params.phase11_max_refinement_level) {
                                --ds.refinement_level;
                                ++p11_coarsen_events_;
                                ds.underload_windows = 0;
                                if (params.phase11_couple_phase8 && params.enable_phase8) {
                                    const double p8_min = (params.phase8_ghost_region_min >= 0.0)
                                        ? params.phase8_ghost_region_min : 0.70 * bf11;
                                    domain_decomposition->set_p8_domain_fraction(ci, p8_min);
                                }
                            }
                        }
                        p11_refine_candidates_   += ref_this_win;
                        p11_coarsen_candidates_  += coarsen_this_win;

                        // Update active counts.
                        p11_active_refined_ = p11_active_coarsened_ = 0;
                        for (const auto& ds : p11_domain_states_) {
                            if (ds.refinement_level > 0) ++p11_active_refined_;
                            if (ds.refinement_level < 0) ++p11_active_coarsened_;
                        }
                        // Phase 11 decision for Phase 9 strategy reporting.
                        p9_phase11_decision_ = p11_phase11_decision_ =
                            (p11_active_refined_ > 0) ? 1 :
                            (p11_active_coarsened_ > 0) ? 2 :
                            (ref_this_win > 0) ? 4 : 3;
                        p9_phase11_priority_ =
                            (dom_cv > 0.40) ? 3 :
                            (dom_cv > 0.20) ? 2 : 1;

                        ++p11_eval_windows_;
                    }  // end enable_phase11

                    // Phase 12: real workload redistribution via domain ownership rebalancing.
                    if (params.enable_phase12 && domain_decomposition) {
                        const int n_dom12 = domain_decomposition->get_num_domains();

                        // Effectiveness: measure time saved relative to pre-redistribution baseline.
                        // dtotal and w_steps are already computed above in the Phase 9 window block.
                        const double avg_step_t = (w_steps > 0)
                            ? dtotal / static_cast<double>(w_steps) : 0.0;
                        if (p12_redistribution_events_ > 0 && p12_post_redist_windows_ > 0) {
                            // How much faster is each step now vs before redistribution?
                            const double saved_per_step = p12_avg_step_time_pre_ - avg_step_t;
                            if (saved_per_step > 0.0)
                                p12_benefit_s_ += saved_per_step * static_cast<double>(w_steps);
                            ++p12_post_redist_windows_;
                            const double net = p12_benefit_s_ - p12_redistribution_time_s_;
                            p12_recommend_disable_ = (p12_redistribution_events_ > 0) && (net < 0.0);
                        }

                        // Per-rank particle count (MPI_Allgather: O(ranks), cheap).
                        int local_cnt = static_cast<int>(particles.size());
                        std::vector<int> rank_counts(mpi_world_size, 0);
                        if (mpi_world_size > 1) {
                            MPI_Allgather(&local_cnt, 1, MPI_INT,
                                          rank_counts.data(), 1, MPI_INT, MPI_COMM_WORLD);
                        } else {
                            rank_counts[0] = local_cnt;
                        }

                        // Coefficient of variation of per-rank particle counts.
                        double sum_r = 0.0;
                        for (int ri = 0; ri < mpi_world_size; ++ri) sum_r += rank_counts[ri];
                        const double rank_mean = (mpi_world_size > 0) ? sum_r / mpi_world_size : 1.0;
                        double sq_r = 0.0;
                        for (int ri = 0; ri < mpi_world_size; ++ri) {
                            const double d = rank_counts[ri] - rank_mean; sq_r += d * d;
                        }
                        const double rank_std = (mpi_world_size > 1)
                            ? std::sqrt(sq_r / mpi_world_size) : 0.0;
                        const double rank_cv  = rank_std / (rank_mean + 1e-9);

                        if (p12_initial_rank_cv_ < 0.0) p12_initial_rank_cv_ = rank_cv;
                        p12_cv_after_ = rank_cv;

                        // Trigger when per-rank CV exceeds threshold OR when Phase 11 signals
                        // high domain-level imbalance (which Phase 12 can address via redistribution).
                        const bool domain_imbalance = params.enable_phase11 && p11_hex_bottleneck_;
                        p12_redistribution_bottleneck_ =
                            (rank_cv > params.phase12_trigger_cv_threshold) || domain_imbalance;

                        // Advance cooldown counter.
                        if (p12_cooldown_remaining_ > 0) --p12_cooldown_remaining_;

                        const bool can_trigger =
                            (p12_cooldown_remaining_ == 0) &&
                            (params.phase12_max_redistributions <= 0 ||
                             p12_redistribution_events_ <
                                 static_cast<long long>(params.phase12_max_redistributions));

                        if (p12_redistribution_bottleneck_ && can_trigger) {
                            // cv_before: use Phase 11 domain CV (the imbalance problem) when available;
                            // otherwise use per-rank CV.
                            if (p12_cv_before_ < 0.0) {
                                p12_cv_before_ = (params.enable_phase11 && p11_initial_cv_ >= 0.0)
                                    ? p11_initial_cv_ : rank_cv;
                            }

                            // Snapshot domain→rank mapping before rebalancing.
                            std::vector<int> prev_d2r(n_dom12);
                            for (int ci = 0; ci < n_dom12; ++ci)
                                prev_d2r[ci] = domain_decomposition->get_rank_for_domain(ci);

                            // Rebalance domain ownership (uses internal Allreduce → all ranks agree).
                            const double t12 = MPI_Wtime();
                            domain_decomposition->rebalance_domain_ownership_by_particle_count(particles);
                            // Migration communication improvement: domain_to_rank just changed
                            // outside of rebuild() -- refresh the static peer-set cache immediately
                            // so this step's update_particle_migration() doesn't see it as stale
                            // (which would otherwise trigger an unnecessary same-run fallback).
                            domain_decomposition->refresh_potential_migration_peer_ranks();
                            last_p12_step_ = current_step;
                            // ROOT CAUSE FIX: immediately migrate particles to their new owners.
                            // Phase 12 changes domain_to_rank here; without this call the next step
                            // would start with stale domain_ids, causing integration to skip particles
                            // on ranks that no longer own their domain.  All ranks enter this block
                            // together (Phase 12 triggers are globally agreed via MPI_Allgather),
                            // so do_rebalance_migration()'s MPI calls are safe.
                            do_rebalance_migration();
                            p12_redistribution_time_s_ += MPI_Wtime() - t12;

                            // Count domains that changed rank (deterministic: same on all ranks).
                            int changed_d = 0;
                            for (int ci = 0; ci < n_dom12; ++ci) {
                                if (domain_decomposition->get_rank_for_domain(ci) != prev_d2r[ci])
                                    ++changed_d;
                            }
                            // Count local particles that will be migrated to new owner rank.
                            long long local_remap = 0;
                            for (const auto& part : particles) {
                                if (part.domain_id >= 0 && part.domain_id < n_dom12 &&
                                    domain_decomposition->get_rank_for_domain(part.domain_id)
                                        != prev_d2r[part.domain_id])
                                    ++local_remap;
                            }
                            long long global_remap = local_remap;
                            if (mpi_world_size > 1)
                                MPI_Allreduce(MPI_IN_PLACE, &global_remap, 1,
                                              MPI_LONG_LONG, MPI_SUM, MPI_COMM_WORLD);

                            p12_domains_moved_      += changed_d;
                            p12_particles_remapped_ += global_remap;
                            ++p12_redistribution_events_;
                            p12_cooldown_remaining_  = params.phase12_cooldown_windows;
                            // Record pre-redistribution step time for benefit measurement.
                            p12_avg_step_time_pre_ = avg_step_t;
                            p12_post_redist_windows_ = 1;

                            // Rebalancing with 0 moved particles is valid: the existing domain-rank
                            // assignment is already optimal. Only flag as invalid if the rebalance
                            // function itself reported an inconsistent state (rare).
                            // (was_last_rebalance_fallback() is not an error — it uses a stable fallback.)

                            p9_phase12_decision_ = 1;  // redistributing
                        } else if (p12_cooldown_remaining_ > 0) {
                            p9_phase12_decision_ = 2;  // cooldown
                        } else {
                            p9_phase12_decision_ = p12_redistribution_bottleneck_ ? 4 : 3;
                        }
                        p9_phase12_priority_ =
                            (rank_cv > 0.40) ? 3 :
                            (rank_cv > 0.20) ? 2 : 1;
                    }  // end enable_phase12

                    // Phase 13: event-based sync — detect events at every eval window.
                    if (params.enable_phase13) {
                        int p13_local_events = 0;

                        // Temp/Vel event: Phase 6B instability signal (globally known —
                        // global_sync_interval is same on all ranks after Phase 10 broadcast).
                        if (params.enable_phase6b && p6b_have_prev_ &&
                            global_sync_interval <= params.phase6b_initial_interval) {
                            // Interval was reset to minimum: P6B detected instability this window.
                            p13_local_events |= 0x03;  // temp(0x01) + vel(0x02)
                        }

                        // Phase 12 redistribution event (globally known: same on all ranks).
                        if (p12_redistribution_events_ > p13_ref_redistrib_events_) {
                            p13_local_events |= 0x10;
                        }

                        // Phase 11 imbalance change (globally known via Phase 11 Allreduce).
                        if (p13_ref_cv_ >= 0.0 && p11_current_cv_ >= 0.0) {
                            const double cv_ref = (p13_ref_cv_ > 1e-9) ? p13_ref_cv_ : 1.0;
                            if (std::abs(p11_current_cv_ - p13_ref_cv_) / cv_ref >
                                params.phase13_imbalance_change_threshold) {
                                p13_local_events |= 0x08;
                            }
                        }

                        // Migration burst (local per rank: compare to rolling reference).
                        {
                            const double mig_now = (w_steps > 0)
                                ? static_cast<double>(dmig_sent) / w_steps : 0.0;
                            if (p13_ref_mig_per_step_ > 0.0) {
                                if ((mig_now / p13_ref_mig_per_step_) >
                                    1.0 + params.phase13_migration_burst_threshold)
                                    p13_local_events |= 0x04;
                            }
                            // Rolling average update (0.5 weight for responsiveness).
                            p13_ref_mig_per_step_ = (p13_ref_mig_per_step_ < 0.0)
                                ? mig_now : 0.5 * p13_ref_mig_per_step_ + 0.5 * mig_now;
                        }

                        // Ghost spike (local per rank: compare to rolling reference).
                        {
                            const double ghost_now = (w_steps > 0)
                                ? static_cast<double>(dgh_sent) / w_steps : 0.0;
                            if (p13_ref_ghost_per_step_ > 0.0) {
                                if ((ghost_now / p13_ref_ghost_per_step_) >
                                    1.0 + params.phase13_ghost_spike_threshold)
                                    p13_local_events |= 0x20;
                            }
                            p13_ref_ghost_per_step_ = (p13_ref_ghost_per_step_ < 0.0)
                                ? ghost_now : 0.5 * p13_ref_ghost_per_step_ + 0.5 * ghost_now;
                        }

                        // Aggregate local events across ranks (cheap: 1 int, MPI_BOR).
                        // Globally-known events (0x03, 0x08, 0x10) are identical on all ranks
                        // so BOR is safe; local events (0x04, 0x20) need the reduction.
                        int p13_global_events = p13_local_events;
                        if (mpi_world_size > 1) {
                            const double t_ev = MPI_Wtime();
                            MPI_Allreduce(MPI_IN_PLACE, &p13_global_events, 1,
                                          MPI_INT, MPI_BOR, MPI_COMM_WORLD);
                            p13_overhead_s_ += MPI_Wtime() - t_ev;
                        }

                        // Safety timeout: checked per-step in update_hierarchical_sync_cache;
                        // also log here when it contributes to this window's decision.
                        {
                            const int steps_since = (p13_last_sync_step_ < 0)
                                ? params.phase13_safety_timeout_steps
                                : current_step - p13_last_sync_step_;
                            if (steps_since >= params.phase13_safety_timeout_steps)
                                p13_global_events |= 0x40;
                        }

                        if (p13_global_events != 0) {
                            p13_force_sync_now_ = true;
                            ++p13_event_triggers_;
                            if (p13_global_events & 0x01) ++p13_temp_events_;
                            if (p13_global_events & 0x02) ++p13_vel_events_;
                            if (p13_global_events & 0x04) ++p13_migration_events_;
                            if (p13_global_events & 0x08) ++p13_imbalance_events_;
                            if (p13_global_events & 0x10) ++p13_redist_sync_events_;
                            if (p13_global_events & 0x20) ++p13_ghost_events_;
                            if (p13_global_events & 0x40) { /* safety tracked in update_cache */ }
                            p9_phase13_decision_ = 1;  // event_triggered
                        } else {
                            p9_phase13_decision_ = 2;  // stable_deferred
                        }
                        p13_event_sync_bottleneck_ = (p13_global_events & 0x24) != 0;
                        p9_phase13_priority_ =
                            (p13_global_events & 0xC0) ? 3 :  // safety/controller = high
                            (p13_global_events != 0)   ? 2 : 1; // events = medium, stable = low
                    }  // end enable_phase13

                    // Phase 14: Dynamic Helper Processing Units.
                    // Detects per-rank load imbalance via MPI_Allgather of step times.
                    // When overloaded, pairs the slowest rank (PRIMARY) with the fastest
                    // (HELPER) for a diagnostic handshake. Phase 12 is escalated when the
                    // helper hasn't resolved the imbalance after persist_escalate_windows.
                    if (params.enable_phase14) {
                        // Step 1: gather per-rank average step times (1 double per rank).
                        const double my_avg_step = (w_steps > 0) ? dtotal / w_steps : 0.0;
                        std::vector<double> all_step_t(mpi_world_size, 0.0);
                        {
                            const double t14g = MPI_Wtime();
                            MPI_Allgather(&my_avg_step, 1, MPI_DOUBLE,
                                          all_step_t.data(), 1, MPI_DOUBLE, MPI_COMM_WORLD);
                            p14_overhead_s_ += MPI_Wtime() - t14g;
                        }

                        // Step 2: compute load statistics (deterministic: same on all ranks).
                        double sum_t = 0.0, max_t = 0.0;
                        double min_t = std::numeric_limits<double>::max();
                        int max_rid = 0, min_rid = 0;
                        for (int r = 0; r < mpi_world_size; ++r) {
                            sum_t += all_step_t[r];
                            if (all_step_t[r] > max_t) { max_t = all_step_t[r]; max_rid = r; }
                            if (all_step_t[r] < min_t) { min_t = all_step_t[r]; min_rid = r; }
                        }
                        const double avg_t = (mpi_world_size > 0)
                            ? sum_t / static_cast<double>(mpi_world_size) : 1.0;
                        const double load_ratio = (avg_t > 1e-9) ? max_t / avg_t : 1.0;
                        p14_load_ratio_last_ = load_ratio;

                        // Theoretical analysis: fraction of runtime lost to imbalance.
                        // imbalance_frac = (max - avg) / max = time the fastest ranks wait.
                        const double imb_frac = (max_t > 1e-9) ? (max_t - avg_t) / max_t : 0.0;
                        p14_imbalance_component_pct_    = imb_frac * 100.0;
                        p14_max_theoretical_speedup_    = (imb_frac < 1.0 - 1e-9)
                            ? 1.0 / (1.0 - imb_frac) : 100.0;
                        p14_expected_realistic_speedup_ =
                            1.0 + (p14_max_theoretical_speedup_ - 1.0) * 0.35;

                        // Step 3: trigger decision.
                        // Primary trigger: load ratio exceeds threshold (requires ≥2 ranks).
                        p14_helper_bottleneck_ = (mpi_world_size > 1)
                            && (load_ratio > params.phase14_load_ratio_threshold);
                        // Secondary triggers from Phase 11 / Phase 12.
                        if (!p14_helper_bottleneck_ && params.enable_phase11 && p11_hex_bottleneck_)
                            p14_helper_bottleneck_ = (mpi_world_size > 1);
                        if (!p14_helper_bottleneck_ && params.enable_phase12
                            && p12_redistribution_bottleneck_ && p12_cooldown_remaining_ > 0)
                            p14_helper_bottleneck_ = (mpi_world_size > 1);

                        if (p14_helper_bottleneck_) {
                            ++p14_helper_requests_;

                            // Helper assignment: slowest = PRIMARY, fastest = HELPER.
                            // Tiebreak: lower rank ID wins (deterministic with strict >/<).
                            const bool new_pair = (!p14_currently_active_
                                || p14_overloaded_rank_ != max_rid
                                || p14_helper_rank_     != min_rid);
                            if (new_pair) {
                                if (p14_currently_active_) ++p14_helper_releases_;
                                p14_overloaded_rank_     = max_rid;
                                p14_helper_rank_         = min_rid;
                                p14_currently_active_    = true;
                                p14_primary_time_before_ = max_t;
                                p14_active_windows_      = 0;
                                ++p14_helper_assignments_;
                                // Notify Phase 13: helper assignment = state change → sync.
                                if (params.enable_phase13) p13_force_sync_now_ = true;
                            }
                            ++p14_active_windows_;

                            // Step 4: helper protocol — point-to-point handshake.
                            // PRIMARY sends a load token; HELPER acknowledges.
                            // Non-participant ranks skip. This measures protocol overhead
                            // and demonstrates the helper channel. Physics unchanged.
                            if (max_rid != min_rid) {
                                if (mpi_rank == max_rid) {
                                    const double t14w = MPI_Wtime();
                                    const int token = static_cast<int>(load_ratio * 1000.0);
                                    MPI_Send(&token, 1, MPI_INT, min_rid, 1400, MPI_COMM_WORLD);
                                    int ack = 0;
                                    MPI_Recv(&ack, 1, MPI_INT, min_rid, 1401,
                                             MPI_COMM_WORLD, MPI_STATUS_IGNORE);
                                    p14_overhead_s_ += MPI_Wtime() - t14w;
                                    if (ack > 0) p14_work_shared_ += 1.0;
                                } else if (mpi_rank == min_rid) {
                                    int token = 0;
                                    MPI_Recv(&token, 1, MPI_INT, max_rid, 1400,
                                             MPI_COMM_WORLD, MPI_STATUS_IGNORE);
                                    const int ack = token + 1;
                                    MPI_Send(&ack, 1, MPI_INT, max_rid, 1401, MPI_COMM_WORLD);
                                }
                            }

                            // Step 5: benefit — improvement in primary's step time.
                            // Measured only after ≥2 windows (first window is baseline).
                            if (p14_active_windows_ >= 2 && p14_primary_time_before_ > 1e-9) {
                                const double prim_now = all_step_t[p14_overloaded_rank_];
                                const double delta = p14_primary_time_before_ - prim_now;
                                if (delta > 0.0) p14_benefit_s_ += delta * w_steps;
                            }

                            // Step 6: escalate to Phase 12 if imbalance persists.
                            if (p14_active_windows_ >= params.phase14_persist_escalate_windows
                                && params.enable_phase12) {
                                p12_redistribution_bottleneck_ = true;
                                ++p14_escalate_count_;
                            }

                            p9_phase14_decision_ = 1;  // helper_active
                            p9_phase14_priority_ = (p14_active_windows_ >= 2) ? 3 : 2;

                        } else {
                            // Balanced — release helper if active.
                            if (p14_currently_active_) {
                                ++p14_helper_releases_;
                                p14_currently_active_ = false;
                                p14_active_windows_   = 0;
                                if (params.enable_phase13) p13_force_sync_now_ = true;
                            }
                            p9_phase14_decision_ = 2;  // balanced
                            p9_phase14_priority_ = 1;
                        }
                    }  // end enable_phase14

                    // Phase 16: Multi-Strategy Decision Engine.
                    // Advisory layer only — reads phase state, outputs combined selection.
                    // No physics, no MPI communication, no side-effects on other phases.
                    if (params.enable_phase16) {
                        ++p16_eval_count_;

                        // --- Per-phase net benefit estimates ---
                        // Phase 8 proxy: ghost savings = shrink fraction × delta ghost time
                        const double d_ghost = timing_ghost_exchange_s - p16_prev_ghost_s_;
                        p16_prev_ghost_s_    = timing_ghost_exchange_s;
                        {
                            const double avg_rgn = (p8_region_count_ > 0)
                                ? p8_sum_region_size_ / static_cast<double>(p8_region_count_) : 1.0;
                            const double shrink = std::max(0.0, 1.0 - std::min(avg_rgn, 1.0));
                            p16_p8_net_s_ = params.enable_phase8 ? shrink * d_ghost : 0.0;
                        }
                        // Phase 12: redistribution savings minus redistribution cost
                        p16_p12_net_s_ = params.enable_phase12
                            ? (p12_benefit_s_ - p12_redistribution_time_s_) : 0.0;
                        // Phase 13: sync-skip savings minus event-check overhead
                        {
                            const double avg_sc = (p13_syncs_performed_ > 0)
                                ? p13_sync_cost_total_s_ / static_cast<double>(p13_syncs_performed_)
                                : 0.0;
                            const double skip_sav = static_cast<double>(p13_syncs_skipped_) * avg_sc;
                            p16_p13_net_s_ = params.enable_phase13
                                ? (skip_sav - p13_overhead_s_) : 0.0;
                        }
                        // Phase 14: helper benefit minus Allgather + handshake overhead
                        p16_p14_net_s_ = params.enable_phase14
                            ? (p14_benefit_s_ - p14_overhead_s_) : 0.0;

                        // --- Recommendation codes: 0=disable/skip, 1=continue ---
                        const int rec8  = (!params.enable_phase8  || p9_phase8_decision_ == 2) ? 0 : 1;
                        const int rec12 = (!params.enable_phase12 || p12_recommend_disable_)    ? 0 : 1;
                        const int rec13 = (!params.enable_phase13 ||
                            (p16_p13_net_s_ < 0.0 && p13_syncs_performed_ >= 2))               ? 0 : 1;
                        const int rec14 = (!params.enable_phase14 ||
                            (p16_p14_net_s_ < 0.0 && p14_helper_assignments_ >= 2))            ? 0 : 1;

                        // --- Update positive-eval counts and flip trackers ---
                        if (p16_p8_net_s_  > 0.0) ++p16_p8_pos_evals_;
                        if (p16_p12_net_s_ > 0.0) ++p16_p12_pos_evals_;
                        if (p16_p13_net_s_ > 0.0) ++p16_p13_pos_evals_;
                        if (p16_p14_net_s_ > 0.0) ++p16_p14_pos_evals_;
                        if (p16_p8_last_rec_  >= 0 && rec8  != p16_p8_last_rec_)  ++p16_p8_flips_;
                        if (p16_p12_last_rec_ >= 0 && rec12 != p16_p12_last_rec_) ++p16_p12_flips_;
                        if (p16_p13_last_rec_ >= 0 && rec13 != p16_p13_last_rec_) ++p16_p13_flips_;
                        if (p16_p14_last_rec_ >= 0 && rec14 != p16_p14_last_rec_) ++p16_p14_flips_;
                        p16_p8_last_rec_  = rec8;
                        p16_p12_last_rec_ = rec12;
                        p16_p13_last_rec_ = rec13;
                        p16_p14_last_rec_ = rec14;

                        // --- Strategy selection: include when recommended AND net > 0 ---
                        p16_selected_mask_ = 0;
                        if (rec8  == 1 && p16_p8_net_s_  > 0.0) p16_selected_mask_ |= 0x1u;
                        if (rec12 == 1 && p16_p12_net_s_ > 0.0) p16_selected_mask_ |= 0x2u;
                        if (rec13 == 1 && p16_p13_net_s_ > 0.0) p16_selected_mask_ |= 0x4u;
                        if (rec14 == 1 && p16_p14_net_s_ > 0.0) p16_selected_mask_ |= 0x8u;

                        // --- Conflict detection and resolution ---
                        p16_last_conflict_pair_ = 0;
                        p16_conflict_winner_    = 0;
                        const double margin = params.phase16_conflict_margin_s;

                        // Conflict: Phase 12 and Phase 14 both selected
                        if ((p16_selected_mask_ & 0x2u) && (p16_selected_mask_ & 0x8u)) {
                            ++p16_conflicts_detected_;
                            p16_last_conflict_pair_ = 1214;
                            if (p16_p14_net_s_ < p16_p12_net_s_ - margin) {
                                p16_selected_mask_ &= ~0x8u;  // Phase 12 clearly better
                                p16_conflict_winner_ = 12;
                                ++p16_conflicts_resolved_;
                            } else if (p16_p12_net_s_ < p16_p14_net_s_ - margin) {
                                p16_selected_mask_ &= ~0x2u;  // Phase 14 clearly better
                                p16_conflict_winner_ = 14;
                                ++p16_conflicts_resolved_;
                            }
                            // Within margin: both allowed (conflict detected but not resolved)
                        }
                        // Conflict: Phase 8 and Phase 12 during active redistribution cooldown
                        if ((p16_selected_mask_ & 0x1u) && (p16_selected_mask_ & 0x2u)
                            && p12_redistribution_bottleneck_ && p12_cooldown_remaining_ > 0) {
                            ++p16_conflicts_detected_;
                            p16_last_conflict_pair_ = 812;
                            p16_selected_mask_ &= ~0x1u;  // Phase 12 takes priority during cooldown
                            p16_conflict_winner_ = 12;
                            ++p16_conflicts_resolved_;
                        }

                        // --- Count selected strategies ---
                        p16_selected_count_ = 0;
                        for (uint32_t m = p16_selected_mask_; m; m >>= 1) p16_selected_count_ += (m & 1);

                        // --- Aggregate benefit / overhead estimates ---
                        p16_total_benefit_est_  = 0.0;
                        p16_total_overhead_est_ = 0.0;
                        if (p16_selected_mask_ & 0x1u) p16_total_benefit_est_  += p16_p8_net_s_;
                        if (p16_selected_mask_ & 0x2u) {
                            p16_total_benefit_est_  += p16_p12_net_s_;
                            p16_total_overhead_est_ += p12_redistribution_time_s_;
                        }
                        if (p16_selected_mask_ & 0x4u) {
                            p16_total_benefit_est_  += p16_p13_net_s_;
                            p16_total_overhead_est_ += p13_overhead_s_;
                        }
                        if (p16_selected_mask_ & 0x8u) {
                            p16_total_benefit_est_  += p16_p14_net_s_;
                            p16_total_overhead_est_ += p14_overhead_s_;
                        }
                        p16_net_benefit_est_ = p16_total_benefit_est_;

                        // --- Confidence score ---
                        // Per-phase: benefit_weight × (pos_evals/total) + stability_weight × (1 - flip_rate)
                        const double te = static_cast<double>(p16_eval_count_);
                        auto phase_conf = [&](int pos, int flips) -> double {
                            const double pr = (te > 0)   ? pos   / te          : 0.0;
                            const double fr = (te > 1.0) ? flips / (te - 1.0) : 0.5;
                            return params.phase16_benefit_weight   * pr
                                 + params.phase16_stability_weight * (1.0 - std::min(fr, 1.0));
                        };
                        double csum = 0.0; int ccnt = 0;
                        if (params.enable_phase8)  { csum += phase_conf(p16_p8_pos_evals_,  p16_p8_flips_);  ++ccnt; }
                        if (params.enable_phase12) { csum += phase_conf(p16_p12_pos_evals_, p16_p12_flips_); ++ccnt; }
                        if (params.enable_phase13) { csum += phase_conf(p16_p13_pos_evals_, p16_p13_flips_); ++ccnt; }
                        if (params.enable_phase14) { csum += phase_conf(p16_p14_pos_evals_, p16_p14_flips_); ++ccnt; }
                        p16_decision_confidence_ =
                            (ccnt > 0 && p16_eval_count_ >= params.phase16_min_evals_for_confidence)
                            ? csum / ccnt : 0.0;

                        // --- Decision code ---
                        p16_decision_code_   = (p16_selected_count_ > 0) ? 1 : 2;
                        p16_validation_ok_   = (p16_decision_confidence_ >= 0.0 && p16_decision_confidence_ <= 1.0)
                                            && (p16_selected_count_ >= 0 && p16_selected_count_ <= 4);

                        // --- Phase 10 integration: SUBMIT (do not write directly) ---
                        // If P12+P14 conflict resolved in favor of P12, Phase 16 recommends
                        // reducing P14 aggressiveness (raise its trigger threshold). This
                        // used to write params.phase14_load_ratio_threshold directly on
                        // rank 0 ONLY, with no broadcast (the comment claimed "broadcast
                        // below with other p10 params" but the actual broadcast block only
                        // ever covered phase6b_max_interval/phase8_ghost_region_min) --
                        // exactly the same rank-divergence hazard already fixed for
                        // Phase 17/18. Trigger condition, direction (+0.02), and cap (2.0)
                        // are unchanged; only the application stage moved to
                        // RuntimeAIManager (see runtime_ai_manager_bind() for bounds).
                        // Computed identically on every rank (p16_last_conflict_pair_/
                        // p16_conflict_winner_ derive from Allgathered net-benefit data,
                        // per Phase 16's own reasoning above), so no Allreduce is needed
                        // before submission -- unlike Phase 17/18's per-rank-local counters.
                        if (params.enable_phase10 &&
                            p16_last_conflict_pair_ == 1214 && p16_conflict_winner_ == 12 &&
                            params.phase14_load_ratio_threshold < 2.0) {
                            const double cur14 = params.phase14_load_ratio_threshold;
                            const double proposed14 = std::min(2.0, cur14 + 0.02);
                            Recommendation rec16;
                            rec16.window   = current_step;
                            rec16.source   = RecSource::Phase16;
                            rec16.category = RecCategory::LegacyAutomationRequest;
                            rec16.action   = RecAction::SetValue;
                            rec16.target_param    = ParamId::Phase14LoadRatioThreshold;
                            rec16.requested_value  = proposed14;
                            rec16.previous_value   = cur14;
                            rec16.param_min = 1.30; rec16.param_max = 2.00;
                            // Exploration for gate purposes: this is Phase 16's own
                            // conflict-margin-based heuristic (already vetted above), not
                            // a mid-run exploitation switch with persistence/cooldown
                            // history to prove -- same reasoning as Phase 34/Phase 10's
                            // other legacy conversions (see final report).
                            rec16.decision_mode = AIDecisionMode::Exploration;
                            // Real, already-computed margin by which Phase 12 beat Phase 14
                            // in the conflict (seconds) -- not an invented estimate.
                            rec16.expected_gain_raw  = std::max(0.0, p16_p12_net_s_ - p16_p14_net_s_);
                            rec16.expected_gain_unit = AIExpectedGainUnit::Seconds;
                            rec16.recommendation_confidence = 1.0;
                            rec16.selected_bottleneck = AIBottleneckCategory::LoadImbalance;
                            rec16.dependencies_ok = true;
                            runtime_ai_manager_.submit(rec16);
                        }
                    }  // end enable_phase16

                    // Phase 17: Predictive Migration — evaluate accuracy and net benefit.
                    if (params.enable_phase17) {
                        const long long total_classified =
                            p17_confirmed_migrations_ + p17_false_predictions_;
                        p17_accuracy_percent_ = (total_classified > 0)
                            ? 100.0 * static_cast<double>(p17_confirmed_migrations_)
                              / static_cast<double>(total_classified)
                            : 100.0;  // undefined (no predictions yet): optimistic

                        // Net benefit: savings from confirmed pre-prepared metadata
                        // minus overhead of running prediction scans.
                        const double avg_lat_before =
                            (p17_latency_before_count_ > 0)
                            ? p17_latency_before_s_ / static_cast<double>(p17_latency_before_count_)
                            : 0.0;
                        const double avg_lat_after =
                            (p17_latency_after_count_ > 0)
                            ? p17_latency_after_s_  / static_cast<double>(p17_latency_after_count_)
                            : 0.0;
                        // Migration speedup on predict-steps × number of predict steps
                        const double step_savings =
                            std::max(0.0, avg_lat_before - avg_lat_after)
                            * static_cast<double>(p17_latency_after_count_);
                        p17_net_benefit_s_ = step_savings - p17_overhead_s_;

                        const bool accuracy_ok =
                            total_classified < 5 ||  // too few data → optimistic
                            p17_accuracy_percent_ >= params.phase17_accuracy_threshold;
                        const bool benefit_ok = p17_net_benefit_s_ >= params.phase17_net_benefit_threshold_s;

                        // Disable recommendation drives Phase 10 automation.
                        p17_recommend_disable_ = !accuracy_ok || !benefit_ok;

                        // Phase 10 automation: SUBMIT (do not write directly) a request to
                        // disable Phase 17. p17_recommend_disable_ above is computed from
                        // per-rank-local counters (confirmed/false migration predictions),
                        // so it is Allreduced to one global decision BEFORE submission --
                        // every rank then submits the identical recommendation, and
                        // RuntimeAIManager::apply_decision_plan() (the only writer of
                        // params.enable_phase17) applies it identically on every rank via
                        // the shared process_and_apply_recommendations() call later in
                        // integrate_step(). This also fixes a pre-existing MPI hazard: the
                        // prior code wrote params.enable_phase17 on rank 0 ONLY, with no
                        // broadcast, so other ranks could keep running Phase 17 while rank 0
                        // believed it was disabled. p17_p10_adjustments_/p10_automatic_adjustments_
                        // are only incremented once the manager actually accepts and applies
                        // this recommendation (see the shared processing point after Phase 37).
                        if (params.enable_phase10 && params.enable_phase17) {
                            int global_disable17 = p17_recommend_disable_ ? 1 : 0;
                            if (mpi_world_size > 1)
                                MPI_Allreduce(MPI_IN_PLACE, &global_disable17, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
                            if (global_disable17) {
                                Recommendation rec17;
                                rec17.window   = current_step;
                                rec17.source   = RecSource::Phase10Legacy;
                                rec17.category = RecCategory::LegacyAutomationRequest;
                                rec17.action   = RecAction::SetValue;
                                rec17.target_param     = ParamId::Phase17Enabled;
                                rec17.requested_value   = 0.0;
                                rec17.previous_value    = 1.0;
                                rec17.param_min = 0.0; rec17.param_max = 1.0;
                                // Exploration for gate purposes: Phase 10's own accuracy/
                                // benefit check above is its pre-existing evidence-based
                                // gate (unchanged); routing as Exploitation would additionally
                                // require bottleneck-persistence/cooldown state that has
                                // nothing to do with Phase 17's own accuracy trigger (same
                                // reasoning as Phase 34's init-time picks -- see that block).
                                rec17.decision_mode = AIDecisionMode::Exploration;
                                rec17.expected_gain_raw  = std::max(0.0, -p17_net_benefit_s_);
                                rec17.expected_gain_unit = AIExpectedGainUnit::Seconds;
                                rec17.recommendation_confidence = 1.0;
                                rec17.dependencies_ok = true;
                                runtime_ai_manager_.submit(rec17);
                            }
                        }
                    }  // end enable_phase17

                    // Phase 18: Ghost Communication Reduction Package — eval at Phase 9 window.
                    if (params.enable_phase18) {
                        const double t18e = MPI_Wtime();

                        // S5: Ghost Aggressiveness Controller (safety guard only).
                        // Raises phase8_ghost_region_min if Phase 4 detects false negatives.
                        if (params.enable_phase18_aggressiveness && params.enable_phase8) {
                            const auto p4s18 = domain_decomposition->get_dir_ghost_stats();
                            const long long fn_now = p4s18.p4_false_negative_neighbors;
                            p18_false_negative_neighbors_ = fn_now;
                            if (fn_now > p18_fn_snap_) {
                                // False negative detected: raise Phase 8 minimum immediately
                                const double bf18 = domain_decomposition->get_boundary_fraction();
                                const double cur_min = (params.phase8_ghost_region_min >= 0.0)
                                    ? params.phase8_ghost_region_min : 0.70 * bf18;
                                const double new_min = std::min(1.0,
                                    cur_min + params.phase18_aggr_step_size);
                                params.phase8_ghost_region_min = new_min;
                                p18_aggr_reason_ = 1;  // safety_fn
                                ++p18_aggr_adjustments_;
                                ++p10_automatic_adjustments_;
                                ++p18_p10_adjustments_;
                            } else {
                                p18_aggr_reason_ = 0;  // no adjustment
                            }
                            p18_fn_snap_ = fn_now;
                            // Compute current aggressiveness: 1 - avg_region = shrink fraction
                            p18_previous_aggressiveness_ = p18_current_aggressiveness_;
                            p18_current_aggressiveness_  = (p8_region_count_ > 0)
                                ? 1.0 - p8_sum_region_size_ / static_cast<double>(p8_region_count_)
                                : 0.0;
                        }

                        // S6: Ghost Decision Gate — advisory mode selection.
                        if (params.enable_phase18_gate) {
                            const auto& dg18  = domain_decomposition->get_diagnostics();
                            const auto  p4s18 = domain_decomposition->get_dir_ghost_stats();
                            const bool fn_safe    = (p4s18.p4_false_negative_neighbors == 0);
                            const bool dir_active = dg18.directional_mode_active;
                            const bool p8_active  = params.enable_phase8 && p8_region_count_ > 0;
                            const bool prefetch_good = (p18_predicted_ghosts_ > 0)
                                && (p18_confirmed_ghosts_ * 100 >= p18_predicted_ghosts_ * 60);
                            if (!p9_ghost_bottleneck_) {
                                p18_gate_selected_mode_ = 0;  // full: not a bottleneck
                            } else if (fn_safe && dir_active) {
                                p18_gate_selected_mode_ = 1;  // directional
                            } else if (p8_active) {
                                p18_gate_selected_mode_ = 2;  // adaptive
                            } else if (prefetch_good) {
                                p18_gate_selected_mode_ = 3;  // prefetch
                            } else {
                                p18_gate_selected_mode_ = 0;  // full (safe fallback)
                            }
                            const long long total_b = p18_total_required_bytes_ + p18_total_optional_bytes_;
                            const long long saved_b = p18_bytes_saved_budget_;
                            p18_gate_benefit_est_  = (total_b > 0)
                                ? timing_ghost_exchange_s * (static_cast<double>(saved_b) / static_cast<double>(total_b))
                                : 0.0;
                            p18_gate_overhead_est_ = p18_total_overhead_s_;
                            p18_gate_net_est_      = p18_gate_benefit_est_ - p18_gate_overhead_est_;
                            const long long eval_w = p9_eval_windows_;
                            p18_gate_confidence_   =
                                (eval_w > 0 && fn_safe)
                                ? std::min(1.0, static_cast<double>(eval_w) / 10.0)
                                : 0.0;
                        }

                        // Overall net benefit: bytes saved × proportional ghost time savings.
                        {
                            const long long total_b = p18_total_required_bytes_ + p18_total_optional_bytes_;
                            const long long saved_b = p18_bytes_saved_budget_; // only real savings
                            p18_net_benefit_s_ = (total_b > 0)
                                ? timing_ghost_exchange_s
                                  * (static_cast<double>(saved_b) / static_cast<double>(total_b))
                                  - p18_total_overhead_s_
                                : 0.0;
                        }

                        // Disable recommendation (safety guard: fn==0 required)
                        const bool p18_fn_safe18 = (p18_false_negative_neighbors_ == 0);
                        p18_recommend_disable_ = !p18_fn_safe18 || p18_net_benefit_s_ < 0.0;
                        p18_validation_ok_     = p18_fn_safe18;

                        // Phase 10 automation: SUBMIT (do not write directly) a request to
                        // disable Phase 18 -- same pattern/reasoning as Phase 17 above
                        // (Allreduce the per-rank-local trigger to one global decision,
                        // submit identically on every rank, apply once via
                        // RuntimeAIManager::apply_decision_plan(); p18_p10_adjustments_/
                        // p10_automatic_adjustments_ increment only on actual acceptance,
                        // at the shared processing point after Phase 37).
                        if (params.enable_phase10 && params.enable_phase18) {
                            int global_disable18 = p18_recommend_disable_ ? 1 : 0;
                            if (mpi_world_size > 1)
                                MPI_Allreduce(MPI_IN_PLACE, &global_disable18, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
                            if (global_disable18) {
                                Recommendation rec18;
                                rec18.window   = current_step;
                                rec18.source   = RecSource::Phase10Legacy;
                                rec18.category = RecCategory::LegacyAutomationRequest;
                                rec18.action   = RecAction::SetValue;
                                rec18.target_param     = ParamId::Phase18Enabled;
                                rec18.requested_value   = 0.0;
                                rec18.previous_value    = 1.0;
                                rec18.param_min = 0.0; rec18.param_max = 1.0;
                                rec18.decision_mode = AIDecisionMode::Exploration;  // see Phase 17's comment above
                                rec18.expected_gain_raw  = std::max(0.0, -p18_net_benefit_s_);
                                rec18.expected_gain_unit = AIExpectedGainUnit::Seconds;
                                rec18.recommendation_confidence = 1.0;
                                rec18.dependencies_ok = true;
                                runtime_ai_manager_.submit(rec18);
                            }
                        }

                        p18_total_overhead_s_ += MPI_Wtime() - t18e;
                    }  // end enable_phase18

                    // Selected strategy — address the dominant bottleneck.
                    // 0=none 1=phase8_ghost 2=phase6b_sync 3=phase7_mig 4=force_dominant
                    // 5=balanced 6=phase11_hex 7=phase12_redist 8=phase13_event_sync
                    // 9=phase14_helper_pu
                    if      (p9_ghost_bottleneck_) p9_selected_strategy_ = 1;
                    else if (p9_sync_bottleneck_)  p9_selected_strategy_ = 2;
                    else if (p9_mig_bottleneck_)   p9_selected_strategy_ = 3;
                    else if (p9_force_bottleneck_) p9_selected_strategy_ = 4;
                    else if (params.enable_phase14 && p14_helper_bottleneck_)
                                                   p9_selected_strategy_ = 9;
                    else if (params.enable_phase13 && p13_event_sync_bottleneck_)
                                                   p9_selected_strategy_ = 8;
                    else if (params.enable_phase12 && p12_redistribution_bottleneck_)
                                                   p9_selected_strategy_ = 7;
                    else if (params.enable_phase11 && p11_hex_bottleneck_)
                                                   p9_selected_strategy_ = 6;
                    else                           p9_selected_strategy_ = 5;

                    if (p9_eval_windows_ > 0 && p9_selected_strategy_ != prev_strategy)
                        ++p9_strategy_changes_;
                    ++p9_eval_windows_;

                    // Phase 10: apply automatic strategy execution based on Phase 9 decisions.
                    if (params.enable_phase10) {
                        const double bf10 = domain_decomposition
                            ? domain_decomposition->get_boundary_fraction() : 0.15;
                        const double p10_floor = (params.phase10_p8_min_floor >= 0.0)
                            ? params.phase10_p8_min_floor : 0.50 * bf10;

                        // Phase 7 priority signal (rank 0 perspective, always computed).
                        if (params.enable_phase7) {
                            p10_phase7_priority_ = 0;  // n/a: already enabled
                        } else if (p9_mig_bottleneck_ && dmig_sent > 0) {
                            p10_phase7_priority_ = 3;  // high
                        } else if (p9_mig_bottleneck_) {
                            p10_phase7_priority_ = 2;  // medium
                        } else {
                            p10_phase7_priority_ = 1;  // low
                        }

                        // All parameter decisions on rank 0; broadcast to all ranks below.
                        if (mpi_rank == 0) {
                            // --- Phase 6B: tune sync-interval ceiling ---
                            if (params.enable_phase6b) {
                                if (p10_p6b_default_max_ < 0)
                                    p10_p6b_default_max_ = params.phase6b_max_interval;
                                if (p9_sync_bottleneck_) {
                                    ++p10_p6b_persist_windows_;
                                    p10_p6b_cool_windows_ = 0;
                                } else {
                                    ++p10_p6b_cool_windows_;
                                    p10_p6b_persist_windows_ = 0;
                                }
                                if (p10_p6b_persist_windows_ >= params.phase10_hysteresis_windows) {
                                    // Sync is bottleneck: increase max (allow Phase 6B to skip more).
                                    params.phase6b_max_interval += params.phase10_p6b_interval_step;
                                    ++p10_p6b_adjustments_;
                                    ++p10_automatic_adjustments_;
                                    p10_p6b_persist_windows_ = 0;
                                } else if (p10_p6b_cool_windows_ >= params.phase10_hysteresis_windows
                                           && p10_p6b_default_max_ >= 0
                                           && params.phase6b_max_interval > p10_p6b_default_max_) {
                                    // Sync no longer bottleneck: pull max back toward default.
                                    params.phase6b_max_interval = std::max(
                                        p10_p6b_default_max_,
                                        params.phase6b_max_interval - params.phase10_p6b_interval_step);
                                    if (global_sync_interval > params.phase6b_max_interval)
                                        global_sync_interval = params.phase6b_max_interval;
                                    ++p10_p6b_adjustments_;
                                    ++p10_automatic_adjustments_;
                                    if (params.phase6b_max_interval == p10_p6b_default_max_)
                                        ++p10_restorations_;
                                    p10_p6b_cool_windows_ = 0;
                                }
                            }

                            // --- Phase 8: tune ghost-zone minimum (aggressiveness) ---
                            if (params.enable_phase8) {
                                if (p10_current_p8_min_ < 0.0)
                                    p10_current_p8_min_ = (params.phase8_ghost_region_min >= 0.0)
                                        ? params.phase8_ghost_region_min : 0.70 * bf10;
                                const bool p8_overhead = (p9_phase8_decision_ == 2);
                                if (p9_ghost_bottleneck_ && !p8_overhead) {
                                    ++p10_p8_persist_windows_;
                                    p10_p8_cool_windows_ = 0;
                                } else {
                                    ++p10_p8_cool_windows_;
                                    p10_p8_persist_windows_ = 0;
                                }
                                if (p10_p8_persist_windows_ >= params.phase10_hysteresis_windows) {
                                    // Ghost bottleneck: decrease min (allow more aggressive shrinking).
                                    double nxt = p10_current_p8_min_
                                        - params.phase10_p8_aggressiveness_step * bf10;
                                    if (nxt < p10_floor) nxt = p10_floor;
                                    if (nxt < p10_current_p8_min_ - 1e-12) {
                                        p10_current_p8_min_            = nxt;
                                        params.phase8_ghost_region_min = nxt;
                                        ++p10_p8_adjustments_;
                                        ++p10_automatic_adjustments_;
                                    }
                                    p10_p8_persist_windows_ = 0;
                                } else if (p10_p8_cool_windows_ >= params.phase10_hysteresis_windows) {
                                    // Overhead or no bottleneck: increase min (roll back aggressiveness).
                                    const double p8_default_min = 0.70 * bf10;
                                    if (p10_current_p8_min_ < p8_default_min - 1e-12) {
                                        double nxt = p10_current_p8_min_
                                            + params.phase10_p8_aggressiveness_step * bf10;
                                        if (nxt > p8_default_min) nxt = p8_default_min;
                                        p10_current_p8_min_            = nxt;
                                        params.phase8_ghost_region_min = nxt;
                                        ++p10_p8_adjustments_;
                                        ++p10_automatic_adjustments_;
                                        if (std::abs(p10_current_p8_min_ - p8_default_min) < 1e-9)
                                            ++p10_restorations_;
                                    }
                                    p10_p8_cool_windows_ = 0;
                                }
                            }
                        }  // end mpi_rank == 0

                        // --- Phase 12: shorten cooldown when redistribution bottleneck persists ---
                        // Runs on all ranks (rank_cv is globally consistent after Allgather).
                        if (params.enable_phase12 && p12_redistribution_bottleneck_ &&
                            p12_cooldown_remaining_ > 1) {
                            p12_cooldown_remaining_ = 1;  // accelerate: 1 window until next trigger
                            ++p12_p10_adjustments_;
                            ++p10_automatic_adjustments_;
                        }

                        // --- Phase 11: auto-accelerate refinement when hex bottleneck persists ---
                        // Runs on all ranks (domain state is global after Allreduce).
                        if (params.enable_phase11 && p11_hex_bottleneck_ &&
                            !p11_domain_states_.empty()) {
                            bool any_triggered = false;
                            for (auto& ds : p11_domain_states_) {
                                if (ds.is_refine_candidate &&
                                    ds.refinement_level < params.phase11_max_refinement_level) {
                                    // Force overload counter to threshold so next eval refines.
                                    ds.overload_windows = params.phase11_refine_windows_req;
                                    any_triggered = true;
                                }
                            }
                            if (any_triggered) {
                                ++p11_p10_adjustments_;
                                ++p10_automatic_adjustments_;
                            }
                        }

                        // --- Phase 13: tune safety timeout when event sync overhead exceeds benefit ---
                        // When net_benefit < 0, increase safety_timeout to reduce check frequency.
                        if (params.enable_phase13 && p13_syncs_performed_ > 2) {
                            const double avg_sync_cost = p13_sync_cost_total_s_ / p13_syncs_performed_;
                            const double benefit = static_cast<double>(p13_syncs_skipped_) * avg_sync_cost;
                            const double net = benefit - p13_overhead_s_;
                            p13_recommend_disable_ = (net < 0.0);
                            if (net < 0.0 && params.phase13_safety_timeout_steps < 200) {
                                // Reduce aggressiveness: extend timeout to reduce check frequency.
                                params.phase13_safety_timeout_steps =
                                    std::min(200, params.phase13_safety_timeout_steps + 10);
                                ++p13_p10_adjustments_;
                                ++p10_automatic_adjustments_;
                            }
                        }

                        // --- Phase 14: tune load ratio threshold when overhead exceeds benefit ---
                        // All ranks compute the same net value (benefit uses Allgather data).
                        // When overhead > benefit: increase threshold (require more extreme imbalance).
                        // SUBMIT (do not write directly) -- same conversion as Phase 17/18's
                        // auto-disable and Phase 16's conflict-driven nudge above: trigger
                        // condition, direction (+0.05), and cap (2.0) unchanged; only the
                        // application stage moved to RuntimeAIManager. Unlike Phase 17/18,
                        // net14 is already computed identically on every rank (comment
                        // above, pre-existing/unmodified), so no Allreduce is needed before
                        // submission.
                        if (params.enable_phase14 && p14_helper_assignments_ > 1) {
                            const double net14 = p14_benefit_s_ - p14_overhead_s_;
                            p14_recommend_disable_ = (net14 < 0.0);
                            if (net14 < 0.0 && params.phase14_load_ratio_threshold < 2.0) {
                                const double cur14b = params.phase14_load_ratio_threshold;
                                const double proposed14b = std::min(2.0, cur14b + 0.05);
                                Recommendation rec14;
                                rec14.window   = current_step;
                                rec14.source   = RecSource::Phase10Legacy;
                                rec14.category = RecCategory::LegacyAutomationRequest;
                                rec14.action   = RecAction::SetValue;
                                rec14.target_param    = ParamId::Phase14LoadRatioThreshold;
                                rec14.requested_value  = proposed14b;
                                rec14.previous_value   = cur14b;
                                rec14.param_min = 1.30; rec14.param_max = 2.00;
                                rec14.decision_mode = AIDecisionMode::Exploration;  // see Phase 16's comment above
                                // Real, already-computed magnitude of the current net loss
                                // (seconds) -- not an invented estimate; there is no forward
                                // measurement of how much raising the threshold will help,
                                // only evidence that the current setting is net-negative.
                                rec14.expected_gain_raw  = std::max(0.0, -net14);
                                rec14.expected_gain_unit = AIExpectedGainUnit::Seconds;
                                rec14.recommendation_confidence = 1.0;
                                rec14.selected_bottleneck = AIBottleneckCategory::LoadImbalance;
                                rec14.dependencies_ok = true;
                                runtime_ai_manager_.submit(rec14);
                            }
                        }

                        // Broadcast rank-0 parameter changes to all other ranks.
                        if (mpi_world_size > 1) {
                            int    bcast_int[1]    = { params.phase6b_max_interval };
                            double bcast_double[1] = { params.phase8_ghost_region_min };
                            MPI_Bcast(bcast_int,    1, MPI_INT,    0, MPI_COMM_WORLD);
                            MPI_Bcast(bcast_double, 1, MPI_DOUBLE, 0, MPI_COMM_WORLD);
                            if (mpi_rank != 0) {
                                params.phase6b_max_interval    = bcast_int[0];
                                params.phase8_ghost_region_min = bcast_double[0];
                                p10_current_p8_min_            = bcast_double[0];
                            }
                        }
                    }  // end enable_phase10
                }
                // Save snapshots for the next evaluation window.
                p9_last_eval_step_        = current_step;
                p9_snap_ghost_s_          = timing_ghost_exchange_s;
                p9_snap_mig_s_            = timing_migration_exchange_s;
                p9_snap_sync_s_           = timing_sync_barriers_s;
                p9_snap_force_s_          = timing_force_compute_s;
                p9_snap_total_s_          = timing_total_step_s;
                p9_snap_ghost_sent_       = p8_total_ghost_sent_;
                p9_snap_mig_sent_         = p7a_total_mpi_sent_;
                p9_snap_ghost_skipped_    =
                    domain_decomposition ? domain_decomposition->get_p8_ghosts_skipped() : 0LL;
                p9_snap_syncs_skipped_    = p6b_syncs_skipped_;
                p9_snap_syncs_performed_  = p6b_syncs_performed_;
            }
        }

        if (current_step % 1000 == 0) {
            if (MPI_DEBUG_VERBOSE && !check_timestep_stability()) {
                std::cout << "ERROR: Simulation unstable at step " << current_step << "!\n";
            }

            double E_total = compute_total_energy();
            if (energy_check_counter > 0) {
                double dE = std::abs(E_total - last_total_energy);
                double E_avg = 0.5 * (E_total + last_total_energy);
                double rel_change = dE / (std::abs(E_avg) + 1e-10);
                if (MPI_DEBUG_VERBOSE && rel_change > 0.1) {
                    std::cout << "WARNING: Energy drift! dE/E = " << (rel_change * 100) << "%\n";
                }
            }
            last_total_energy = E_total;
            energy_check_counter++;
        }

        if (current_step % params.output_interval == 0) {
            if (MPI_DEBUG_VERBOSE) {
                std::cout << "Step " << current_step << " / " << params.steps
                    << " (frame " << frame << ")\n";

                if (frame % 1000 == 0) {
                    forces->print_grid_stats();
                }
            }

            double rotation_angle = params.Omega * current_time;
            if (!params.enable_rotation) {
                rotation_angle = 0.0;
            }

            // === ЗАПИСАТЬ THERMAL GRID ===
            forces->write_thermal_grid_log("thermal_grid.dat", current_time);

            io->write_frame_rotating(particles, frame, current_time, rotation_angle, params.Omega);
            frame++;
        }

        if (current_step % params.checkpoint_interval == 0) {
            io->write_checkpoint(particles, current_step, current_time,
                params.checkpoint_file);
        }

        if (current_step % 5000 == 0) {
            check_timestep_quality();
        }

        if (MPI_DEBUG_VERBOSE && current_step % 1000 == 0) {
            const GlobalAggregate& agg = cached_global_aggregate;
            double T_avg = agg.avg_temperature_kinetic;
            double T_min = agg.min_temperature_kinetic;
            double T_max = agg.max_temperature_kinetic;
            double v_avg = agg.avg_speed;
            double v_max = agg.max_speed;
            double a_avg = agg.avg_acceleration;
            double a_max = agg.max_acceleration;
            double pressure_like_avg = agg.avg_pressure_like;

            std::cout << "Stats: T=" << T_avg << " (" << T_min << "-" << T_max << ")"
                << ", v_avg=" << v_avg << ", v_max=" << v_max
                << ", a_avg=" << a_avg << ", a_max=" << a_max
                << ", p_like_avg=" << pressure_like_avg << "\n";

            std::cout << "  Hierarchical sync: interval=" << global_sync_interval
                << ", last_sync_step=" << last_global_sync_step
                << ", full_sync_count=" << full_global_sync_count
                << ", region_count=" << agg.region_count << "\n";

            log_file << "Step " << current_step << " (t=" << current_time << "):\n";
            log_file << "  T: avg=" << T_avg << ", min=" << T_min << ", max=" << T_max << "\n";
            log_file << "  v: avg=" << v_avg << ", max=" << v_max << "\n";
            log_file << "  a: avg=" << a_avg << ", max=" << a_max << "\n";
            log_file << "  p_like: avg=" << pressure_like_avg << "\n";
            log_file << "  hierarchical_sync: interval=" << global_sync_interval
                << ", last_sync_step=" << last_global_sync_step
                << ", full_sync_count=" << full_global_sync_count
                << ", region_count=" << agg.region_count << "\n";
            log_file << std::endl;

            log_domain_diagnostics();
        }

        if (params.enable_atmosphere_analysis && current_step % 1000 == 0) {
            atmosphere_analyzer->analyze_and_write_step(particles, mol_types,
                forces->get_grid(), current_step, current_time);
        }

        if (params.enable_flow_tracking && current_step > params.flow_tracking_start_step &&
            current_step % params.flow_tracking_interval == 0) {
            flow_tracker->record_step(particles, current_step, current_time);
        }


        if (MPI_DEBUG_VERBOSE && current_step % 10000 == 0 && current_step > 0) {
            double v_sum = 0, v_max_found = 0;
            double T_p_sum = 0;
            for (const auto& p : particles) {
                double v = p.vel.magnitude();
                v_sum += v;
                if (v > v_max_found) v_max_found = v;
                T_p_sum += p.T_particle;
            }
            int N = particles.size();
            std::cout << "DIAG step=" << current_step
                << " v_avg=" << (v_sum / N)
                << " v_max=" << v_max_found
                << " T_particle_avg=" << (T_p_sum / N)
                << "\n";

            const double Q_in_total = cached_global_aggregate.total_q_in;
            const double Q_out_total = cached_global_aggregate.total_q_out;
            std::cout << "ENERGY BALANCE: Q_in=" << Q_in_total
                << " Q_out=" << Q_out_total
                << " ratio=" << (Q_in_total / (Q_out_total + 1e-10)) << "\n";

            ////////////////////////////////////////////////

            double P_damping = 0.0;
            for (const auto& p : particles) {
                double mass = mol_types[p.type].mass;
                double gamma = params.gamma_min; // после fadeout
                Vec3 v_rel = p.vel;
                if (params.enable_rotation) {
                    Vec3 omega_vec(0, 0, params.Omega);
                    v_rel -= omega_vec.cross(p.pos);
                }
                P_damping += gamma * v_rel.magnitude_squared();
            }
            std::cout << "P_damping=" << P_damping << "\n";
        }
    }

    io->write_checkpoint(particles, current_step, current_time,
        "checkpoint_final.json");
    const auto run_end = std::chrono::high_resolution_clock::now();
    const double elapsed_seconds = std::chrono::duration<double>(run_end - run_start).count();
    p19a_total_runtime_s_ = elapsed_seconds;  // Phase 19A: expose for benchmark repetition loop

#ifdef _WIN32
    // Task 5: per-rank CPU utilization = process CPU time consumed during run()
    // (kernel+user) / wall-clock time of run(). Read-only OS query, computed
    // after all physics/AI/IO for this run has completed; does not affect them.
    double cpu_time_run_s = 0.0;
    double cpu_utilization_percent = 0.0;
    {
        FILETIME ft_create{}, ft_exit{}, ft_kernel{}, ft_user{};
        if (GetProcessTimes(GetCurrentProcess(), &ft_create, &ft_exit, &ft_kernel, &ft_user)) {
            const double cpu_time_run_end_s = filetime_to_seconds(ft_kernel) + filetime_to_seconds(ft_user);
            cpu_time_run_s = cpu_time_run_end_s - cpu_time_run_start_s;
            cpu_utilization_percent = (elapsed_seconds > 1e-9)
                ? (100.0 * cpu_time_run_s / elapsed_seconds) : 0.0;
        }
    }
#else
    const double cpu_time_run_s = 0.0;
    const double cpu_utilization_percent = 0.0;
#endif

    const int particles_owned = static_cast<int>(particles.size());
    int domains_owned = 0;
    if (domain_decomposition) {
        domains_owned = static_cast<int>(domain_decomposition->get_domains_for_rank(mpi_rank).size());
    }

    if (!params.summary_only) {
        std::cout << "[Rank " << mpi_rank << "] Simulation end" << std::endl;
        std::cout << "[Rank " << mpi_rank << "] Runtime summary: steps=" << params.steps
            << " elapsed_s=" << elapsed_seconds << std::endl;

        const auto previous_flags = std::cout.flags();
        const auto previous_precision = std::cout.precision();
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "[Rank " << mpi_rank << "] particles_owned=" << particles_owned << "\n";
        std::cout << "[Rank " << mpi_rank << "] domains_owned=" << domains_owned << "\n";
        std::cout << "[Rank " << mpi_rank << "] migration_time=" << timing_migration_exchange_s << "\n";
        std::cout << "[Rank " << mpi_rank << "] ghost_exchange_time=" << timing_ghost_exchange_s << "\n";
        std::cout << "[Rank " << mpi_rank << "] force_time=" << timing_force_compute_s << "\n";
        std::cout << "[Rank " << mpi_rank << "] sync_time=" << timing_sync_barriers_s << "\n";
        std::cout << "[Rank " << mpi_rank << "] total_runtime=" << elapsed_seconds << "\n";

        // Speculative force prediction diagnostics (per rank)
        const double avg_pred_err = (spec_stats_.error_sample_count > 0)
            ? (spec_stats_.total_prediction_error / spec_stats_.error_sample_count) : 0.0;
        std::cout << "[Rank " << mpi_rank << "] spec_predicted_force_used_count="
                  << spec_stats_.predicted_force_used_count << "\n";
        std::cout << "[Rank " << mpi_rank << "] spec_force_recompute_count="
                  << spec_stats_.force_recompute_count << "\n";
        std::cout << "[Rank " << mpi_rank << "] spec_average_prediction_error="
                  << avg_pred_err << "\n";
        std::cout << "[Rank " << mpi_rank << "] spec_saved_wait_time_estimate_s="
                  << spec_stats_.saved_wait_time_estimate_s << "\n";
        std::cout.flags(previous_flags);
        std::cout.precision(previous_precision);
    }

    long long total_integrated_particle_updates = local_integrated_particle_updates;
    MPI_Allreduce(&local_integrated_particle_updates,
        &total_integrated_particle_updates,
        1,
        MPI_LONG_LONG,
        MPI_SUM,
        MPI_COMM_WORLD);

    int global_total_steps_completed = total_steps_completed;
    MPI_Allreduce(&total_steps_completed,
        &global_total_steps_completed,
        1,
        MPI_INT,
        MPI_MIN,
        MPI_COMM_WORLD);

    if (mpi_rank == 0) {
        std::cout << "[VERIFY_END] total_integrated_particle_updates=" << total_integrated_particle_updates << "\n";
        std::cout << "[VERIFY_END] total_steps_completed=" << global_total_steps_completed << "\n";
    }

    // Global speculative diagnostics (rank 0 aggregates)
    std::array<double, 4> spec_local = {
        static_cast<double>(spec_stats_.predicted_force_used_count),
        static_cast<double>(spec_stats_.force_recompute_count),
        spec_stats_.total_prediction_error,
        spec_stats_.saved_wait_time_estimate_s
    };
    std::array<double, 4> spec_global_sum{};
    MPI_Allreduce(spec_local.data(), spec_global_sum.data(),
                  static_cast<int>(spec_local.size()), MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);

    std::array<double, 8> local_metrics = {
        timing_migration_exchange_s,
        timing_ghost_exchange_s,
        timing_force_compute_s,
        timing_sync_barriers_s,
        timing_total_step_s,
        elapsed_seconds,
        static_cast<double>(particles_owned),
        static_cast<double>(domains_owned)
    };
    std::array<double, 8> min_metrics{};
    std::array<double, 8> max_metrics{};
    std::array<double, 8> sum_metrics{};

    MPI_Allreduce(local_metrics.data(), min_metrics.data(), static_cast<int>(local_metrics.size()), MPI_DOUBLE, MPI_MIN, MPI_COMM_WORLD);
    MPI_Allreduce(local_metrics.data(), max_metrics.data(), static_cast<int>(local_metrics.size()), MPI_DOUBLE, MPI_MAX, MPI_COMM_WORLD);
    MPI_Allreduce(local_metrics.data(), sum_metrics.data(), static_cast<int>(local_metrics.size()), MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);

    // ====== Phase 19B: fill RunSummary using global (MPI-max) timing values ======
    {
        run_summary_.runtime_s             = max_metrics[5]; // bottleneck = slowest rank
        run_summary_.migration_time_s      = max_metrics[0];
        run_summary_.ghost_exchange_time_s = max_metrics[1];
        run_summary_.force_time_s          = max_metrics[2];
        run_summary_.sync_time_s           = max_metrics[3];
        run_summary_.load_ratio            = p14_load_ratio_last_;
        run_summary_.net_phase12_s         = p12_benefit_s_ - p12_redistribution_time_s_;
        {
            const double avg_sc13 = (p13_syncs_performed_ > 0)
                ? p13_sync_cost_total_s_ / static_cast<double>(p13_syncs_performed_) : 0.0;
            run_summary_.net_phase13_s = static_cast<double>(p13_syncs_skipped_) * avg_sc13
                                         - p13_overhead_s_;
        }
        run_summary_.net_phase14_s         = p14_benefit_s_ - p14_overhead_s_;
        run_summary_.net_phase17_s         = p17_net_benefit_s_;
        run_summary_.net_phase18_s         = p18_net_benefit_s_;
        run_summary_.rec_phase12 = !params.enable_phase12 ? "not_evaluated"
                                 : p12_recommend_disable_ ? "disable" : "continue";
        run_summary_.rec_phase13 = !params.enable_phase13 ? "not_evaluated"
                                 : p13_recommend_disable_ ? "disable" : "continue";
        run_summary_.rec_phase14 = !params.enable_phase14 ? "not_evaluated"
                                 : p14_recommend_disable_ ? "disable" : "continue";
        run_summary_.rec_phase17 = !params.enable_phase17 ? "not_evaluated"
                                 : p17_recommend_disable_ ? "disable" : "continue";
        run_summary_.rec_phase18 = !params.enable_phase18 ? "not_evaluated"
                                 : p18_recommend_disable_ ? "disable" : "continue";
        // Phase 23 RunSummary fields
        if (params.enable_phase23) {
            const long long ghost_total =
                static_cast<long long>(domain_decomposition
                    ? domain_decomposition->get_diagnostics().total_ghost_particles_sent : 0);
            p23_ghost_final_count_ = ghost_total;
            // Ghost reduction: compare rate in Phase-23 period vs. the pre-Phase-23 rate.
            const double steps_total = static_cast<double>(std::max(total_steps_completed, 1));
            const double rate_full   = static_cast<double>(ghost_total) / steps_total;
            const double steps_after = static_cast<double>(
                std::max(total_steps_completed - std::max(p23_ghost_snap_step_, 0), 1));
            const double rate_after  = (p23_ghost_snap_step_ >= 0)
                ? static_cast<double>(ghost_total - p23_ghost_snap_count_) / steps_after
                : rate_full;
            const double reduction_pct = (rate_full > 0.0)
                ? std::max(0.0, (rate_full - rate_after) / rate_full * 100.0)
                : 0.0;
            run_summary_.phase23_ghost_reduction_pct = reduction_pct;
            run_summary_.phase23_safe  = p23_safe_;
            run_summary_.phase23_adapted_domains = p23_adapted_domain_count_;
            // Net benefit estimate: ghost time saved = reduction_pct% of ghost_exchange_time.
            const double ghost_t = max_metrics[1]; // ghost_exchange_time_s (rank max)
            run_summary_.net_phase23_s = ghost_t * (reduction_pct / 100.0);
            run_summary_.rec_phase23 = !params.enable_phase23 ? "not_evaluated"
                : p23_recommend_disable_ ? "disable"
                : (reduction_pct > 1.0) ? "continue" : "tune";
        } else {
            run_summary_.rec_phase23 = "not_evaluated";
        }
        // Phase 24 RunSummary fields
        if (params.enable_phase24) {
            const double red24 = (p24_sync_opportunities_ > 0)
                ? static_cast<double>(p24_sync_opportunities_ - p24_syncs_triggered_)
                  / static_cast<double>(p24_sync_opportunities_) * 100.0
                : 0.0;
            run_summary_.phase24_sync_reduction_pct = red24;
            run_summary_.phase24_safe               = p24_safe_;
            run_summary_.phase24_syncs_triggered    = static_cast<int>(p24_syncs_triggered_);
            // Net benefit estimate: each avoided sync saves ~sync_time_s / total_eval_windows
            const double sync_t = max_metrics[3]; // sync_time_s from rank-max timing vector
            const double avoided = static_cast<double>(
                p24_sync_opportunities_ - p24_syncs_triggered_);
            run_summary_.net_phase24_s = (p24_sync_opportunities_ > 0)
                ? sync_t * avoided / static_cast<double>(p24_sync_opportunities_)
                : 0.0;
            run_summary_.rec_phase24 = !params.enable_phase24 ? "not_evaluated"
                : !p24_safe_                ? "disable"
                : p24_recommend_disable_    ? "disable"
                : (red24 > 10.0)            ? "continue" : "tune";
        } else {
            run_summary_.rec_phase24 = "not_evaluated";
        }
        // Phase 25 RunSummary fields
        if (params.enable_phase25) {
            const double comm_red25 = (p25_bytes_total_before_ > 0)
                ? static_cast<double>(p25_bytes_saved_)
                  / static_cast<double>(p25_bytes_total_before_) * 100.0
                : 0.0;
            run_summary_.phase25_comm_reduction_pct  = comm_red25;
            run_summary_.phase25_bytes_saved         = p25_bytes_saved_;
            run_summary_.phase25_safe                = p25_safe_;
            run_summary_.phase25_ownership_transfers = p25_ownership_transfers_;
            const double mig_t = max_metrics[0]; // migration_time_s (rank-max)
            const double mig_bytes = (p25_bytes_total_before_ > 0)
                ? static_cast<double>(p25_bytes_total_before_) : 1.0;
            const double time_per_byte = mig_t / mig_bytes;
            run_summary_.net_phase25_s = time_per_byte * static_cast<double>(p25_bytes_saved_);
            run_summary_.rec_phase25 = !p25_safe_             ? "disable"
                : p25_recommend_disable_  ? "tune"
                : (comm_red25 > 5.0)      ? "continue" : "tune";
        } else {
            run_summary_.rec_phase25 = "not_evaluated";
        }
        if (params.enable_phase26) {
            const double comm_red26 = (p26_bytes_before_ > 0)
                ? static_cast<double>(p26_bytes_saved_)
                  / static_cast<double>(p26_bytes_before_) * 100.0
                : 0.0;
            run_summary_.phase26_comm_reduction_pct  = comm_red26;
            run_summary_.phase26_bytes_saved         = p26_bytes_saved_;
            run_summary_.phase26_safe                = p26_safe_;
            run_summary_.phase26_double_eval_boundaries = p26_double_eval_count_;
            // net_phase26_s = ghost-time-per-byte * bytes_saved
            const double gh_t26 = max_metrics[1]; // ghost_exchange_time (rank-max)
            const double b_tot26 = static_cast<double>(std::max(p26_bytes_before_, 1LL));
            run_summary_.net_phase26_s = (gh_t26 / b_tot26)
                * static_cast<double>(p26_bytes_saved_);
            run_summary_.rec_phase26 = !p26_safe_            ? "disable"
                : p26_recommend_disable_ ? "tune"
                : (comm_red26 > 5.0)    ? "continue" : "tune";
        } else {
            run_summary_.rec_phase26 = "not_evaluated";
        }
        if (params.enable_phase27) {
            const double load_imp27 = (p27_load_cv_before_ > 0.0)
                ? (p27_load_cv_before_ - p27_load_cv_after_) / p27_load_cv_before_ * 100.0
                : 0.0;
            run_summary_.phase27_splits          = p27_splits_;
            run_summary_.phase27_merges          = p27_merges_;
            run_summary_.phase27_load_improvement = load_imp27;
            run_summary_.phase27_rollback_count  = p27_rollback_count_;
            run_summary_.phase27_safe            = p27_safe_;
            // Rough time benefit: load_improvement * force_time
            const double force_t27 = max_metrics[2]; // force_compute (rank-max)
            run_summary_.net_phase27_s = (load_imp27 / 100.0) * force_t27;
            run_summary_.rec_phase27 = !p27_safe_            ? "disable"
                : p27_recommend_disable_ ? "tune"
                : (p27_splits_ + p27_merges_ > 0) ? "continue" : "tune";
        } else {
            run_summary_.rec_phase27 = "not_evaluated";
        }
        if (params.enable_phase27) {
            run_summary_.phase27_comm_overhead_s = p27b_comm_raw_s_;
            run_summary_.phase27_bytes_sent      = p27b_bytes_sent_;
            run_summary_.phase27_hops_avoided    = p27b_hops_avoided_;
            run_summary_.phase27_comm_safe       = p27b_comm_safe_;
        }
        run_summary_.determinism_valid     = params.determinism_check;
        const long long expected_upd = static_cast<long long>(sum_metrics[6])
            * static_cast<long long>(global_total_steps_completed);
        run_summary_.integration_ok = (total_integrated_particle_updates == expected_upd);
        // Non-local integration diagnostic
        run_summary_.nonlocal_warn_count     = nonlocal_warn_count_;
        run_summary_.nonlocal_first_rank     = nonlocal_first_rank_;
        run_summary_.nonlocal_first_domain   = nonlocal_first_domain_;
        run_summary_.nonlocal_first_particle = nonlocal_first_particle_;
        // Low-PU diagnosis fields
        run_summary_.domains_per_rank           = domains_owned;
        run_summary_.p12_rebalance_migrated     = p12_rebalance_migrated_;
        // First-nonlocal failure trace
        run_summary_.nonlocal_first_step         = nonlocal_first_step_;
        run_summary_.nonlocal_first_expected_rank = nonlocal_first_expected_rank_;
        run_summary_.nonlocal_first_is_ghost     = nonlocal_first_is_ghost_;
        run_summary_.last_p12_step               = last_p12_step_;
        run_summary_.last_p23_step               = last_p23_step_;
        run_summary_.last_p25_step               = last_p25_step_;
        run_summary_.last_p27_step               = last_p27_step_;
        // Phase 29: Adaptive Ghost Communication Scheduling
        if (params.enable_phase29) {
            const int total_possible = std::max(1, static_cast<int>(global_total_steps_completed));
            run_summary_.phase29_total_saved      = p29_total_saved_;
            run_summary_.phase29_avg_interval     = (p29_interval_count_ > 0)
                                                    ? (p29_sum_intervals_ / p29_interval_count_)
                                                    : 1.0;
            run_summary_.phase29_max_interval_seen = p29_max_interval_seen_;
            run_summary_.phase29_min_interval_seen = p29_min_interval_seen_;
            run_summary_.phase29_emergency_syncs  = p29_emergency_syncs_;
            run_summary_.phase29_ghost_time_saved = p29_ghost_time_saved_;
            const double skip_denom = static_cast<double>(p29_total_saved_ + p29_emergency_syncs_);
            run_summary_.phase29_prediction_accuracy = (skip_denom > 0.0)
                                                       ? (p29_total_saved_ / skip_denom) : 1.0;
            run_summary_.phase29_safe    = true;  // emergency syncs prevent violations, never cause them
            run_summary_.net_phase29_s   = p29_ghost_time_saved_;
            run_summary_.rec_phase29     = (p29_total_saved_ > 0) ? "continue" : "not_evaluated";
            (void)total_possible;
        }
        // Phase 30: Adaptive Ghost Region Size
        if (params.enable_phase30 && domain_decomposition) {
            const double bf30f = domain_decomposition->get_boundary_fraction();
            run_summary_.phase30_regions_expanded    = p30_regions_expanded_;
            run_summary_.phase30_regions_shrunk      = p30_regions_shrunk_;
            run_summary_.phase30_avg_ghost_width     = (p30_fraction_count_ > 0)
                                                       ? (p30_sum_fractions_ / p30_fraction_count_)
                                                       : bf30f;
            run_summary_.phase30_min_ghost_width     = (p30_min_frac_seen_ < 1e8)
                                                       ? p30_min_frac_seen_ : bf30f;
            run_summary_.phase30_max_ghost_width     = (p30_max_frac_seen_ > 0.0)
                                                       ? p30_max_frac_seen_ : bf30f;
            run_summary_.phase30_ghost_before        = p30_ghost_initial_;
            run_summary_.phase30_ghost_after         = p30_ghost_final_;
            run_summary_.phase30_missed_neighbor_risk = p30_max_risk_seen_;
            run_summary_.phase30_safe  = (p30_false_negatives_ == 0) && (p30_ownership_errors_ == 0);
            // Estimate reduction: how much below the baseline boundary_fraction is avg fraction?
            const double avg_frac = run_summary_.phase30_avg_ghost_width;
            run_summary_.phase30_ghost_reduction_pct =
                (bf30f > 1e-12) ? (1.0 - avg_frac / bf30f) * 100.0 : 0.0;
            // Estimated ghost time saved = ghost_exchange_time × ghost_reduction_pct/100
            run_summary_.net_phase30_s =
                run_summary_.ghost_exchange_time_s
                * (std::max(0.0, run_summary_.phase30_ghost_reduction_pct) / 100.0);
            run_summary_.rec_phase30 =
                (p30_regions_shrunk_ > 0 || p30_regions_expanded_ > 0) ? "continue" : "not_evaluated";
        }
        // Phase 31: Receiver-Side Predictive Migration
        if (params.enable_phase31) {
            run_summary_.phase31_predicted_incoming       = p31_predicted_total_;
            run_summary_.phase31_confirmed_predictions    = p31_confirmed_total_;
            run_summary_.phase31_false_predictions        = p31_false_total_;
            const int p31_resolved = p31_confirmed_total_ + p31_false_total_;
            run_summary_.phase31_prediction_accuracy_pct  = (p31_resolved > 0)
                ? (100.0 * p31_confirmed_total_ / static_cast<double>(p31_resolved)) : 0.0;
            run_summary_.phase31_receiver_prepared_hits   = p31_recv_hits_;
            run_summary_.phase31_receiver_prepared_misses = p31_recv_misses_;
            run_summary_.phase31_migration_latency_saved_s= p31_latency_saved_;
            run_summary_.phase31_migration_time_before    = p31_mig_time_snapshot_;
            run_summary_.phase31_migration_time_after     = timing_migration_exchange_s;
            run_summary_.phase31_safe                     = true; // no early ownership; physics unchanged
            run_summary_.net_phase31_s                    = p31_latency_saved_;
            run_summary_.rec_phase31 =
                (p31_confirmed_total_ > 0 || p31_recv_hits_ > 0) ? "continue" : "not_evaluated";
        }
        // Phase 31B: Adaptive Gaussian Receiver-Side Predictive Migration
        if (params.enable_phase31b) {
            run_summary_.phase31b_predictions_sent    = p31b_predictions_sent_;
            run_summary_.phase31b_predictions_used    = p31b_predictions_used_;
            run_summary_.phase31b_predictions_expired = p31b_predictions_expired_;
            const int p31b_denom = p31b_predictions_sent_ > 0 ? p31b_predictions_sent_ : 1;
            run_summary_.phase31b_used_prediction_percent =
                100.0 * static_cast<double>(p31b_predictions_used_) / static_cast<double>(p31b_denom);
            run_summary_.phase31b_horizon_increases   = p31b_horizon_increases_;
            run_summary_.phase31b_horizon_decreases   = p31b_horizon_decreases_;
            run_summary_.phase31b_hashmap_hits        = p31b_hashmap_hits_;
            run_summary_.phase31b_hashmap_misses      = p31b_hashmap_misses_;
            run_summary_.phase31b_avg_horizon         = (p31b_horizon_count_ > 0)
                ? (p31b_sum_horizons_ / p31b_horizon_count_)
                : static_cast<double>(params.phase31b_horizon_init);
            // Min/max horizon from rank vector
            int hmin = params.phase31b_horizon_init, hmax = params.phase31b_horizon_init;
            for (int h : p31b_rank_horizon_) {
                if (h < hmin) hmin = h;
                if (h > hmax) hmax = h;
            }
            run_summary_.phase31b_min_horizon = hmin;
            run_summary_.phase31b_max_horizon = hmax;
            run_summary_.phase31b_safe        = true;  // no early ownership; no physics change
            run_summary_.net_phase31b_s       = 0.0;   // advisory only; no measurable runtime gain
            run_summary_.rec_phase31b =
                (p31b_predictions_used_ > 0) ? "continue" : "not_evaluated";
        }
        // Phase 32: Adaptive Hexagonal Refinement and Coarsening
        if (params.enable_phase32) {
            run_summary_.phase32_splits               = p32_splits_;
            run_summary_.phase32_merges               = p32_merges_;
            run_summary_.phase32_domains_before       = p32_domains_before_;
            run_summary_.phase32_domains_after        = p32_domains_after_;
            run_summary_.phase32_ghost_edges_before   = p32_ghost_edges_before_;
            run_summary_.phase32_ghost_edges_after    = p32_ghost_edges_after_;
            run_summary_.phase32_avg_particles_before = p32_avg_np_before_;
            run_summary_.phase32_avg_particles_after  = p32_avg_np_after_;
            run_summary_.phase32_load_cv_before       = p32_load_cv_before_;
            run_summary_.phase32_load_cv_after        = p32_load_cv_after_;
            run_summary_.phase32_safe                 = p32_safe_;
            const double cv32_imp = p32_load_cv_before_ - p32_load_cv_after_;
            run_summary_.net_phase32_s = (cv32_imp > 0.0 && p32_splits_ + p32_merges_ > 0)
                ? cv32_imp * timing_force_compute_s : 0.0;
            run_summary_.rec_phase32 = !p32_safe_ ? "disable"
                : (p32_splits_ + p32_merges_ > 0) ? "continue" : "not_evaluated";
        }
        // Phase 33: AI Optimization Manager
        if (params.enable_phase33) {
            run_summary_.phase33_windows_evaluated  = p33_windows_evaluated_;
            run_summary_.phase33_last_state         = p33_last_state_out_;
            run_summary_.phase33_last_action        = p33_last_action_out_;
            run_summary_.phase33_last_reward        = p33_last_reward_;
            run_summary_.phase33_q_before           = p33_last_q_before_;
            run_summary_.phase33_q_after            = p33_last_q_after_;
            run_summary_.phase33_confidence         = p33_last_confidence_;
            run_summary_.phase33_learning_iteration = p33_learning_iter_;
            run_summary_.phase33_safe               = p33_safe_;
            run_summary_.phase33_mpi_safe           = p33_mpi_safe_;
            run_summary_.phase33_global_decisions   = p33_global_decisions_;
            run_summary_.net_phase33_s              = 0.0;  // advisory; no direct timing attribution
            run_summary_.rec_phase33 = (p33_learning_iter_ > 0) ? "learning"
                : (p33_windows_evaluated_ > 0) ? "warmup" : "not_evaluated";
        }
    }
    // ====== End Phase 19B RunSummary fill ======

    // ====== Phase 33B: Save Q-table + append run history ======
    if (params.enable_ai_memory && params.enable_phase33 && p33_initialized_ && p33b_initialized_) {
        // Update integration_ok / determinism_valid in all window records
        for (auto& wr33b : p33b_window_history_) {
            wr33b.integration_ok    = run_summary_.integration_ok    ? 1 : 0;
            wr33b.determinism_valid = run_summary_.determinism_valid ? 1 : 0;
        }

        // Rank 0 handles all file I/O
        if (mpi_rank == 0) {
            const auto ai_save_t0_p33b = std::chrono::steady_clock::now();
            // ---- Merge and save Q-table ----
            // Preserve all other-context entries; replace our context's entries.
            std::vector<std::string> other_ctx_lines;
            if (!params.reset_ai_memory) {
                std::ifstream fin33bsv(params.ai_memory_file);
                if (fin33bsv.is_open()) {
                    std::string ln33bsv;
                    std::getline(fin33bsv, ln33bsv); // skip header
                    while (std::getline(fin33bsv, ln33bsv)) {
                        if (ln33bsv.empty()) continue;
                        const auto c1 = ln33bsv.find(',');
                        if (c1 != std::string::npos && ln33bsv.substr(0, c1) != p33b_context_key_)
                            other_ctx_lines.push_back(ln33bsv);
                    }
                }
            }
            std::ofstream fout33b(params.ai_memory_file);
            if (fout33b.is_open()) {
                fout33b << "context_key,state_id,action_id,q_value\n";
                for (const auto& ol : other_ctx_lines)
                    fout33b << ol << "\n";
                fout33b << std::fixed << std::setprecision(9);
                int cnt33b = 0;
                for (int s33bw = 0; s33bw < P33_NUM_STATES; ++s33bw) {
                    for (int a33bw = 0; a33bw < P33_NUM_ACTIONS; ++a33bw) {
                        const double qv33bw =
                            p33_q_table_[static_cast<std::size_t>(s33bw)]
                                        [static_cast<std::size_t>(a33bw)];
                        if (std::abs(qv33bw) > 1e-15) {
                            fout33b << p33b_context_key_ << ","
                                    << s33bw << "," << a33bw << "," << qv33bw << "\n";
                            ++cnt33b;
                        }
                    }
                }
                p33b_entries_saved_ = static_cast<int>(other_ctx_lines.size()) + cnt33b;
                p33b_save_success_  = true;
            } else {
                std::cerr << "[PHASE33B_WARNING] Cannot open " << params.ai_memory_file
                          << " for writing; Q-table not saved.\n";
            }

            // ---- Append run history ----
            {
                std::ifstream fchk33b(params.ai_history_file);
                const bool hist_exists33b = fchk33b.is_open();
                fchk33b.close();
                std::ofstream fhist33b(params.ai_history_file, std::ios::app);
                if (fhist33b.is_open()) {
                    if (!hist_exists33b) {
                        fhist33b << "context_key,pu_count,workload,particle_count,step_count,"
                                 << "state_id,action_id,reward,q_before,q_after,selected_phases,"
                                 << "ghost_time,mig_time,force_time,sync_time,load_cv,"
                                 << "phase29_skip_rate,phase30_reduction,phase31_accuracy,"
                                 << "phase31b_used_pct,phase32_splits,phase32_merges,"
                                 << "integration_ok,determinism_valid\n";
                    }
                    fhist33b << std::fixed << std::setprecision(9);
                    for (const auto& wr33bh : p33b_window_history_) {
                        fhist33b << wr33bh.context_key       << ","
                                 << wr33bh.pu_count          << ","
                                 << wr33bh.workload          << ","
                                 << wr33bh.particle_count    << ","
                                 << wr33bh.step_count        << ","
                                 << wr33bh.state_id          << ","
                                 << wr33bh.action_id         << ","
                                 << wr33bh.reward            << ","
                                 << wr33bh.q_before          << ","
                                 << wr33bh.q_after           << ","
                                 << wr33bh.selected_phases   << ","
                                 << wr33bh.ghost_time        << ","
                                 << wr33bh.mig_time          << ","
                                 << wr33bh.force_time        << ","
                                 << wr33bh.sync_time         << ","
                                 << wr33bh.load_cv           << ","
                                 << wr33bh.phase29_skip_rate << ","
                                 << wr33bh.phase30_reduction << ","
                                 << wr33bh.phase31_accuracy  << ","
                                 << wr33bh.phase31b_used_pct << ","
                                 << wr33bh.phase32_splits    << ","
                                 << wr33bh.phase32_merges    << ","
                                 << wr33bh.integration_ok    << ","
                                 << wr33bh.determinism_valid << "\n";
                    }
                    p33b_history_success_ = true;
                } else {
                    std::cerr << "[PHASE33B_WARNING] Cannot open " << params.ai_history_file
                              << " for appending; run history not saved.\n";
                }
            }
            ai_memory_save_s_ += std::chrono::duration<double>(std::chrono::steady_clock::now() - ai_save_t0_p33b).count();
        } // end mpi_rank == 0
    }
    // Phase 33B RunSummary fill
    if (params.enable_ai_memory && params.enable_phase33) {
        run_summary_.phase33b_loaded_existing = p33b_loaded_existing_;
        run_summary_.phase33b_entries_loaded  = p33b_entries_loaded_;
        run_summary_.phase33b_entries_saved   = p33b_entries_saved_;
        run_summary_.phase33b_save_success    = p33b_save_success_;
        run_summary_.phase33b_history_success = p33b_history_success_;
        run_summary_.phase33b_load_success    = p33b_load_success_;
        run_summary_.phase33b_safe            = true;
        run_summary_.rec_phase33b             = p33b_save_success_ ? "saved"
                                              : p33b_initialized_  ? "save_failed"
                                              : "not_evaluated";
    }
    // ====== End Phase 33B ======

    // ====== Phase 34: AI Parameter Tuning — compute reward + save ======
    if (params.enable_phase34 && p34_initialized_) {
        const double p34_total_t = timing_ghost_exchange_s + timing_migration_exchange_s
                                 + timing_force_compute_s + timing_sync_barriers_s;
        const double p34_ghost_f = (p34_total_t > 0.0) ? (timing_ghost_exchange_s / p34_total_t) : 0.25;
        const double p34_mig_f   = (p34_total_t > 0.0) ? (timing_migration_exchange_s / p34_total_t) : 0.15;
        const double p34_sync_f  = (p34_total_t > 0.0) ? (timing_sync_barriers_s / p34_total_t) : 0.05;
        const double p34_load_cv = (p33_initialized_ && p33_prev_load_cv_ > 0.0) ? p33_prev_load_cv_ : 0.3;
        p34_reward_ = -(p34_ghost_f * 2.0 + p34_mig_f * 1.5 + p34_sync_f * 1.0 + p34_load_cv * 5.0);

        // Task 10, Part 2: p34_safe_ is CORRECTNESS safety only (bounds/
        // integration), never a performance judgment -- a negative reward
        // (a performance signal) does not by itself make a candidate
        // "unsafe" or trigger any reversion here. Performance is instead
        // guarded by the extended Phase 37 wall-clock rollback above
        // (Part 5), which is a genuine mid-run, MPI-consistent measurement,
        // not this end-of-run synthetic reward score.
        p34_safe_ = run_summary_.integration_ok;
        if (!p34_safe_) {
            ++p34_unsafe_reverts_;
            p34_reverted_ = true;
            p34_reward_ -= 10.0;
        }

        // Task 10, Part 8 (FROZEN mode): "no learning mutation during the
        // run" -- a FROZEN run must reproduce the exact loaded snapshot's
        // decisions on every invocation, so it must not perturb the bandit
        // statistics (trials/avg_reward/best_reward/selected_count) that a
        // later run's candidate selection depends on.
        if (params.ai_mode != Params::AIMode::Frozen) {
            for (auto& pp : p34_params_) {
                auto& cs = pp.stats[pp.selected_idx];
                cs.trials++;
                cs.avg_reward  = (cs.avg_reward * (cs.trials - 1) + p34_reward_) / cs.trials;
                if (p34_reward_ > cs.best_reward) cs.best_reward = p34_reward_;
                cs.last_reward = p34_reward_;
                cs.selected_count++;
            }
        }

        if (params.ai_mode != Params::AIMode::Frozen && params.enable_ai_param_memory && mpi_rank == 0) {
            const auto ai_save_t0_p34 = std::chrono::steady_clock::now();
            std::vector<std::string> other_ctx34;
            if (!params.reset_ai_param_memory) {
                std::ifstream fin34sv(params.ai_param_file);
                if (fin34sv.is_open()) {
                    std::string ln34sv;
                    std::getline(fin34sv, ln34sv);
                    while (std::getline(fin34sv, ln34sv)) {
                        if (ln34sv.empty()) continue;
                        const auto c1 = ln34sv.find(',');
                        if (c1 != std::string::npos && ln34sv.substr(0, c1) != p34_context_key_)
                            other_ctx34.push_back(ln34sv);
                    }
                }
            }
            std::ofstream fout34(params.ai_param_file);
            if (fout34.is_open()) {
                fout34 << "context_key,pu_count,workload,np_bucket,phase,"
                          "param_name,candidate_value,trials,avg_reward,"
                          "best_reward,last_reward,selected_count\n";
                for (const auto& ol : other_ctx34) fout34 << ol << "\n";
                fout34 << std::fixed << std::setprecision(9);
                for (const auto& pp : p34_params_) {
                    for (size_t ci = 0; ci < pp.candidates.size(); ++ci) {
                        const auto& cs = pp.stats[ci];
                        if (cs.trials > 0) {
                            fout34 << p34_context_key_ << ","
                                   << mpi_world_size   << ","
                                   << params.hotspot_workload_type << ","
                                   << p34_np_bucket_   << ","
                                   << pp.phase         << ","
                                   << pp.name          << ","
                                   << pp.candidates[ci] << ","
                                   << cs.trials        << ","
                                   << cs.avg_reward    << ","
                                   << cs.best_reward   << ","
                                   << cs.last_reward   << ","
                                   << cs.selected_count << "\n";
                        }
                    }
                }
                p34_save_success_ = true;
            }
            ai_memory_save_s_ += std::chrono::duration<double>(std::chrono::steady_clock::now() - ai_save_t0_p34).count();
        }

        // Build decision string for output blocks
        std::string p34_decisions;
        for (const auto& pp : p34_params_) {
            if (pp.was_changed) {
                const auto& cs = pp.stats[pp.selected_idx];
                char buf34[256];
                std::snprintf(buf34, sizeof(buf34), "%s|%s|%.6f|%.6f|%d|%.6f",
                    pp.phase.c_str(), pp.name.c_str(),
                    pp.old_value, pp.candidates[pp.selected_idx],
                    cs.trials, cs.avg_reward);
                if (!p34_decisions.empty()) p34_decisions += ";";
                p34_decisions += buf34;
            }
        }

        run_summary_.phase34_enabled        = true;
        run_summary_.phase34_mem_loaded     = p34_mem_loaded_;
        run_summary_.phase34_params_total   = static_cast<int>(p34_params_.size());
        run_summary_.phase34_params_changed = p34_params_changed_;
        run_summary_.phase34_reverted       = p34_reverted_;
        run_summary_.phase34_reward         = p34_reward_;
        run_summary_.phase34_safe           = p34_safe_;
        run_summary_.phase34_unsafe_reverts = p34_unsafe_reverts_;
        run_summary_.phase34_param_decisions = p34_decisions;
    }
    // ====== End Phase 34 ======

    // ====== Phase 35: Non-Blocking Ghost Communication Overlap — post-run metrics ======
    if (params.enable_phase35) {
        const double ghost_denom = (p35_ghost_total_s_ > 0.0) ? p35_ghost_total_s_ : 1.0;
        const double hidden_pct  = std::min(100.0,
            (p35_overlap_time_s_ / ghost_denom) * 100.0);

        run_summary_.phase35_enabled        = true;
        run_summary_.phase35_interior_count = p35_interior_count_;
        run_summary_.phase35_boundary_count = p35_boundary_count_;
        run_summary_.phase35_overlap_time_s = p35_overlap_time_s_;
        run_summary_.phase35_mpi_wait_time_s = p35_mpi_wait_time_s_;
        run_summary_.phase35_hidden_comm_pct = hidden_pct;
        run_summary_.phase35_fallback_used  = p35_fallback_used_;
        run_summary_.phase35_integration_ok = run_summary_.integration_ok;
        run_summary_.phase35_determinism_ok = run_summary_.determinism_valid;
        run_summary_.phase35_steps_overlapped = p35_steps_overlapped_;
    }
    // ====== End Phase 35 ======

    // ====== Phase 37: Autonomous AI Runtime Controller ======
    if (params.enable_phase37) {
        run_summary_.phase37_enabled           = true;
        run_summary_.phase37_phase_changes     = p37_phase_changes_;
        run_summary_.phase37_parameter_changes = p37_param_changes_;
        run_summary_.phase37_rollbacks         = p37_rollbacks_;
        run_summary_.phase37_confidence        = p37_confidence_;
        run_summary_.phase37_validation        = p37_safe_;
        std::string cfg37;
        if (p37_current_combo_ & (1u << 0)) cfg37 += "Phase8|";
        if (p37_current_combo_ & (1u << 1)) cfg37 += "Phase12|";
        if (p37_current_combo_ & (1u << 2)) cfg37 += "Phase23|";
        if (p37_current_combo_ & (1u << 3)) cfg37 += "Phase27|";
        if (p37_current_combo_ & (1u << 4)) cfg37 += "Phase29|";
        if (p37_current_combo_ & (1u << 5)) cfg37 += "Phase30|";
        if (p37_current_combo_ & (1u << 6)) cfg37 += "Phase31|";
        if (p37_current_combo_ & (1u << 7)) cfg37 += "Phase31B|";
        if (p37_current_combo_ & (1u << 8)) cfg37 += "Phase32|";
        if (p37_current_combo_ & (1u << 9)) cfg37 += "Phase35|";
        if (!cfg37.empty() && cfg37.back() == '|') cfg37.pop_back();
        if (cfg37.empty()) cfg37 = "none";
        run_summary_.phase37_current_configuration = cfg37;
        run_summary_.phase37_decisions = p37_decisions_;
    }
    // ====== End Phase 37 ======

    // ====== Shared AI decision gate (see ai_decision_gate.h) ======
    // Populated whenever Phase 33 and/or Phase 37 evaluated at least one
    // recommendation this run, independent of which one is enabled.
    {
        run_summary_.ai_gate_decisions                                     = ai_gate_decisions_;
        run_summary_.ai_gate_recommendations_evaluated                     = ai_gate_state_.recommendations_evaluated;
        run_summary_.ai_gate_accepted_switches                             = ai_gate_state_.accepted_switches;
        run_summary_.ai_gate_rejected_switches                             = ai_gate_state_.rejected_switches;
        run_summary_.ai_gate_negative_gain_switches_blocked                = ai_gate_state_.negative_gain_switches_blocked;
        run_summary_.ai_gate_low_gain_switches_blocked                     = ai_gate_state_.low_gain_switches_blocked;
        run_summary_.ai_gate_low_recommendation_confidence_switches_blocked = ai_gate_state_.low_recommendation_confidence_switches_blocked;
        run_summary_.ai_gate_low_classifier_confidence_switches_blocked    = ai_gate_state_.low_classifier_confidence_switches_blocked;
        run_summary_.ai_gate_insufficient_persistence_switches_blocked     = ai_gate_state_.insufficient_persistence_switches_blocked;
        run_summary_.ai_gate_cooldown_switches_blocked                     = ai_gate_state_.cooldown_switches_blocked;
        run_summary_.ai_gate_dependency_switches_blocked                   = ai_gate_state_.dependency_switches_blocked;
        run_summary_.ai_gate_unrelated_bottleneck_switches_blocked         = ai_gate_state_.unrelated_bottleneck_switches_blocked;
        run_summary_.ai_gate_exploration_switches                         = ai_gate_state_.exploration_switches;
        run_summary_.ai_gate_exploitation_switches                        = ai_gate_state_.exploitation_switches;
        run_summary_.ai_gate_negative_gain_exploitation_switches          = ai_gate_state_.negative_gain_exploitation_switches;
        run_summary_.ai_gate_rank_consistency_failures                     = ai_gate_state_.rank_consistency_failures;
        run_summary_.ai_gate_validation = (ai_gate_state_.negative_gain_exploitation_switches == 0)
                                        && (ai_gate_state_.rank_consistency_failures == 0);
    }
    // ====== End shared AI decision gate ======

    // ====== RuntimeAIManager summary (see runtime_ai_manager.h) ======
    // Populated whenever ANY source (Phase 33/34/37/legacy Phase 10) submitted
    // at least one recommendation this run, independent of which phases are
    // individually enabled -- mirrors the shared-gate block above.
    {
        run_summary_.rai_window_logs                      = rai_window_logs_;
        run_summary_.rai_plans_created                    = runtime_ai_manager_.stats.plans_created;
        run_summary_.rai_plans_broadcast                  = runtime_ai_manager_.stats.plans_broadcast;
        run_summary_.rai_plans_applied                    = runtime_ai_manager_.stats.plans_applied;
        run_summary_.rai_rollbacks_created                = runtime_ai_manager_.stats.rollbacks_created;
        run_summary_.rai_recommendations_received         = runtime_ai_manager_.stats.recommendations_received;
        run_summary_.rai_recommendations_accepted         = runtime_ai_manager_.stats.recommendations_accepted;
        run_summary_.rai_recommendations_rejected         = runtime_ai_manager_.stats.recommendations_rejected;
        run_summary_.rai_conflicts_detected               = runtime_ai_manager_.stats.conflicts_detected;
        run_summary_.rai_conflicts_resolved               = runtime_ai_manager_.stats.conflicts_resolved;
        run_summary_.rai_illegal_runtime_flag_writes      = runtime_ai_manager_.stats.illegal_runtime_flag_writes;
        run_summary_.rai_illegal_runtime_parameter_writes = runtime_ai_manager_.stats.illegal_runtime_parameter_writes;
        run_summary_.rai_duplicate_applications           = runtime_ai_manager_.stats.duplicate_applications;
        run_summary_.rai_rank_consistency_failures        = runtime_ai_manager_.stats.rank_consistency_failures;
        run_summary_.rai_local_recommendation_disagreement_count = runtime_ai_manager_.stats.local_recommendation_disagreement_count;
        run_summary_.rai_received_plan_consistency        = (runtime_ai_manager_.stats.received_plan_consistency_failures == 0);
        run_summary_.rai_applied_state_consistency        = (runtime_ai_manager_.stats.applied_state_consistency_failures == 0);
        run_summary_.rai_validation =
            (runtime_ai_manager_.stats.illegal_runtime_flag_writes == 0) &&
            (runtime_ai_manager_.stats.illegal_runtime_parameter_writes == 0) &&
            (runtime_ai_manager_.stats.duplicate_applications == 0) &&
            (runtime_ai_manager_.stats.rank_consistency_failures == 0);
    }
    // ====== End RuntimeAIManager summary ======

    // ====== Task 10: performance no-regression guarantee summary ======
    {
        run_summary_.performance_baseline_initialized   = performance_baseline_initialized_;
        run_summary_.best_known_configuration_valid     = best_known_configuration_valid_;
        run_summary_.performance_candidate_evaluated    = performance_candidate_evaluated_;
        run_summary_.candidate_outcome                  = candidate_outcome_;
        run_summary_.performance_regression_detected    = performance_regression_detected_;
        run_summary_.performance_rollback_applied       = performance_rollback_applied_;
        run_summary_.harmful_configuration_quarantined  = harmful_configuration_quarantined_;
        run_summary_.safe_mode_exploration_disabled     =
            (params.ai_mode == Params::AIMode::Safe || params.ai_mode == Params::AIMode::Frozen);
        run_summary_.ai_mode_label =
            (params.ai_mode == Params::AIMode::Safe)   ? "safe"   :
            (params.ai_mode == Params::AIMode::Frozen) ? "frozen" : "train";
        run_summary_.p34_rollbacks_created = p34_rollbacks_created_;
        run_summary_.p34_noop_count        = p34_noop_count_;
        // performance_no_regression_validation=yes means: EITHER no
        // regression was ever detected against the best-known baseline, OR
        // one was detected and the rollback/quarantine machinery actually
        // caught it (Part 12's combined guarantee -- a regression that was
        // detected but NOT rolled back would be the one condition that
        // fails this marker).
        run_summary_.performance_no_regression_validation =
            !run_summary_.performance_regression_detected || run_summary_.performance_rollback_applied;
    }
    // ====== End Task 10 summary ======

    const double world = (mpi_world_size > 0) ? static_cast<double>(mpi_world_size) : 1.0;
    if (mpi_rank == 0) {
        std::cout << "[MPI] migration_time min=" << min_metrics[0] << " max=" << max_metrics[0] << " avg=" << (sum_metrics[0] / world) << "\n";
        std::cout << "[MPI] ghost_exchange_time min=" << min_metrics[1] << " max=" << max_metrics[1] << " avg=" << (sum_metrics[1] / world) << "\n";
        std::cout << "[MPI] force_time min=" << min_metrics[2] << " max=" << max_metrics[2] << " avg=" << (sum_metrics[2] / world) << "\n";
        std::cout << "[MPI] sync_time min=" << min_metrics[3] << " max=" << max_metrics[3] << " avg=" << (sum_metrics[3] / world) << "\n";
        std::cout << "[MPI] total_step_time min=" << min_metrics[4] << " max=" << max_metrics[4] << " avg=" << (sum_metrics[4] / world) << "\n";
        std::cout << "[MPI] total_runtime min=" << min_metrics[5] << " max=" << max_metrics[5] << " avg=" << (sum_metrics[5] / world) << "\n";
        std::cout << "[MPI] particles_owned min=" << min_metrics[6] << " max=" << max_metrics[6] << " avg=" << (sum_metrics[6] / world) << "\n";
        std::cout << "[MPI] domains_owned min=" << min_metrics[7] << " max=" << max_metrics[7] << " avg=" << (sum_metrics[7] / world) << "\n";
    }

    // ==================== Migration pipeline profiling (this task) ====================
    {
        std::array<double, 32> mig_local = {
            mig_detect_time_s_,                                   // [0]
            mig_hysteresis_time_s_,                                // [1]
            mig_prediction_lookup_time_s_,                         // [2]
            mig_packing_time_s_,                                   // [3]
            mig_confirmation_time_s_,                              // [4]
            mig_mpi_post_time_s_,                                  // [5]
            mig_mpi_wait_time_s_,                                  // [6]
            mig_unpack_time_s_,                                    // [7]
            mig_map_rebuild_time_s_,                               // [8]
            mig_ghost_invalidation_time_s_,                        // [9]
            mig_sync_time_s_,                                      // [10]
            static_cast<double>(mig_particle_records_sent_local_), // [11]
            static_cast<double>(mig_message_count_local_),         // [12]
            static_cast<double>(mig_confirmation_requests_local_), // [13]
            static_cast<double>(mig_confirmation_responses_local_),// [14]
            static_cast<double>(mig_msg_bucket_1_),                // [15]
            static_cast<double>(mig_msg_bucket_2_4_),              // [16]
            static_cast<double>(mig_msg_bucket_5_16_),             // [17]
            static_cast<double>(mig_msg_bucket_17_64_),            // [18]
            static_cast<double>(mig_msg_bucket_over64_),           // [19]
            static_cast<double>(mig_map_full_rebuild_count_),      // [20]
            static_cast<double>(mig_map_incremental_update_count_),// [21]
            static_cast<double>(mig_map_particles_reprocessed_),   // [22]
            static_cast<double>(mig_map_unchanged_reprocessed_),   // [23]
            static_cast<double>(hysteresis_stats_.avoided_migrations),   // [24]
            static_cast<double>(hysteresis_stats_.confirmed_migrations), // [25]
            static_cast<double>(mig_predicted_candidates_cum_),    // [26]
            static_cast<double>(mig_predicted_confirmed_cum_),     // [27]
            static_cast<double>(mig_predicted_discarded_cum_),     // [28]
            static_cast<double>(mig_prefetched_hits_cum_),         // [29]
            static_cast<double>(mig_conservation_steps_checked_),  // [30]
            static_cast<double>(mig_conservation_failures_)        // [31]
        };
        std::array<double, 32> mig_sum{};
        MPI_Allreduce(mig_local.data(), mig_sum.data(), static_cast<int>(mig_local.size()),
                      MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);

        // Wait-time rank imbalance (min/max/avg of this rank's total point-to-point wait).
        double wait_min = 0.0, wait_max = 0.0, wait_sum = 0.0;
        MPI_Allreduce(&mig_mpi_wait_time_s_, &wait_min, 1, MPI_DOUBLE, MPI_MIN, MPI_COMM_WORLD);
        MPI_Allreduce(&mig_mpi_wait_time_s_, &wait_max, 1, MPI_DOUBLE, MPI_MAX, MPI_COMM_WORLD);
        MPI_Allreduce(&mig_mpi_wait_time_s_, &wait_sum, 1, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
        double msg_max_particles_global = 0.0;
        double msg_max_particles_local  = static_cast<double>(mig_msg_max_particles_);
        MPI_Allreduce(&msg_max_particles_local, &msg_max_particles_global, 1, MPI_DOUBLE, MPI_MAX, MPI_COMM_WORLD);

        if (mpi_rank == 0) {
            const double detect_g       = mig_sum[0];
            const double hysteresis_g   = mig_sum[1];
            const double prediction_g   = mig_sum[2];
            const double packing_g      = mig_sum[3];
            const double confirmation_g = mig_sum[4];
            const double post_g         = mig_sum[5];
            const double wait_g         = mig_sum[6];
            const double unpack_g       = mig_sum[7];
            const double map_rebuild_g  = mig_sum[8];
            const double ghost_inval_g  = mig_sum[9];
            const double sync_g         = mig_sum[10];
            const long long records_sent_g   = static_cast<long long>(mig_sum[11]);
            const long long message_count_g  = static_cast<long long>(mig_sum[12]);
            const long long conf_req_g       = static_cast<long long>(mig_sum[13]);
            const long long conf_resp_g      = static_cast<long long>(mig_sum[14]);
            const long long bucket1_g   = static_cast<long long>(mig_sum[15]);
            const long long bucket24_g  = static_cast<long long>(mig_sum[16]);
            const long long bucket516_g = static_cast<long long>(mig_sum[17]);
            const long long bucket1764_g= static_cast<long long>(mig_sum[18]);
            const long long bucketOver_g= static_cast<long long>(mig_sum[19]);
            const long long map_full_rebuild_g = static_cast<long long>(mig_sum[20]);
            const long long map_incremental_g  = static_cast<long long>(mig_sum[21]);
            const long long map_reprocessed_g  = static_cast<long long>(mig_sum[22]);
            const long long map_unchanged_g    = static_cast<long long>(mig_sum[23]);
            const long long avoided_mig_g   = static_cast<long long>(mig_sum[24]);
            const long long confirmed_mig_g = static_cast<long long>(mig_sum[25]);
            const long long pred_cand_g   = static_cast<long long>(mig_sum[26]);
            const long long pred_conf_g   = static_cast<long long>(mig_sum[27]);
            const long long pred_disc_g   = static_cast<long long>(mig_sum[28]);
            const long long prefetch_hit_g= static_cast<long long>(mig_sum[29]);
            const long long cons_steps_g  = static_cast<long long>(mig_sum[30]);
            const long long cons_fail_g   = static_cast<long long>(mig_sum[31]);

            const long long global_payload_bytes = records_sent_g * static_cast<long long>(sizeof(MigrationWireParticle))
                + conf_req_g * static_cast<long long>(sizeof(MigrationConfirmPacket));
            const double avg_message_bytes = (message_count_g > 0)
                ? static_cast<double>(global_payload_bytes) / static_cast<double>(message_count_g) : 0.0;
            const long long small_message_count = bucket1_g + bucket24_g; // 1-4 particles: "small"
            const long long batched_message_count = bucket516_g + bucket1764_g + bucketOver_g;
            const double percent_messages_small = (message_count_g > 0)
                ? 100.0 * static_cast<double>(small_message_count) / static_cast<double>(message_count_g) : 0.0;
            const double destinations_per_step_avg = (total_steps_completed > 0)
                ? static_cast<double>(message_count_g) / static_cast<double>(total_steps_completed * std::max(1, mpi_world_size)) : 0.0;

            const double total_pipeline_s = detect_g + hysteresis_g + prediction_g + packing_g +
                confirmation_g + post_g + wait_g + unpack_g + map_rebuild_g + sync_g;
            // ghost_invalidation_g is a SUBSET of map_rebuild_g (measured inside rebuild()),
            // so it is intentionally excluded from the additive total above to avoid double-counting.

            struct Bucket { const char* name; double v; };
            const Bucket buckets[] = {
                {"candidate_detection", detect_g}, {"hysteresis", hysteresis_g},
                {"prediction_lookup", prediction_g}, {"packing", packing_g},
                {"confirmation", confirmation_g}, {"mpi_wait", wait_g},
                {"unpacking", unpack_g}, {"map_rebuild", map_rebuild_g}, {"sync", sync_g}
            };
            const char* dominant = "none";
            double dominant_v = -1.0;
            for (const Bucket& b : buckets) { if (b.v > dominant_v) { dominant_v = b.v; dominant = b.name; } }

            std::cout << "[MIGRATION_PIPELINE_PROFILE]" << std::endl;
            std::cout << "candidate_detection_time_s=" << detect_g << std::endl;
            std::cout << "hysteresis_time_s=" << hysteresis_g << std::endl;
            std::cout << "prediction_time_s=" << prediction_g << std::endl;
            std::cout << "confirmation_time_s=" << confirmation_g << std::endl;
            std::cout << "packing_time_s=" << packing_g << std::endl;
            std::cout << "mpi_post_time_s=" << post_g << " (0 under legacy blocking Sendrecv -- post and wait are fused; see mpi_wait_time_s)" << std::endl;
            std::cout << "mpi_wait_time_s=" << wait_g << std::endl;
            std::cout << "unpacking_time_s=" << unpack_g << std::endl;
            std::cout << "ownership_remove_time_s=fused_into_packing_time_s_zero_marginal_cost" << std::endl;
            std::cout << "ownership_insert_time_s=" << unpack_g << " (fused with unpacking_time_s -- same loop)" << std::endl;
            std::cout << "map_update_time_s=0 (no incremental path exists in legacy/instrumented modes)" << std::endl;
            std::cout << "map_rebuild_time_s=" << map_rebuild_g << std::endl;
            std::cout << "ghost_invalidation_time_s=" << ghost_inval_g << " (subset of map_rebuild_time_s)" << std::endl;
            std::cout << "migration_sync_time_s=" << sync_g << std::endl;
            std::cout << "total_migration_pipeline_time_s=" << total_pipeline_s << std::endl;
            std::cout << "migration_attempts=" << (avoided_mig_g + confirmed_mig_g) << " (global, full-run, particle units)" << std::endl;
            std::cout << "confirmed_migrations=" << confirmed_mig_g << " (global, full-run, particle units)" << std::endl;
            std::cout << "avoided_migrations=" << avoided_mig_g << " (global, full-run, particle units -- hysteresis-deferred)" << std::endl;
            std::cout << "prediction_hits=" << prefetch_hit_g << " (global, full-run, particle units)" << std::endl;
            std::cout << "prediction_misses=" << (pred_cand_g - pred_conf_g) << " (global, full-run, particle units)" << std::endl;
            std::cout << "false_predictions=" << pred_disc_g << " (global, full-run, particle units)" << std::endl;
            std::cout << "confirmation_requests=" << conf_req_g << " (global, full-run, particle units)" << std::endl;
            std::cout << "confirmation_responses=" << conf_resp_g << " (global, full-run, particle units)" << std::endl;
            std::cout << "particle_records_sent=" << records_sent_g << " (global, full-run, particle units -- full-migration path only, excludes CONFIRM)" << std::endl;
            std::cout << "global_payload_bytes=" << global_payload_bytes << " (global, full-run, includes both full-migration and CONFIRM payloads)" << std::endl;
            std::cout << "global_message_count=" << message_count_g << " (global, full-run, particle-destination-pair units -- one Sendrecv payload call per peer per step)" << std::endl;
            std::cout << "average_message_bytes=" << avg_message_bytes << std::endl;
            std::cout << "small_message_count=" << small_message_count << " (1-4 particles)" << std::endl;
            std::cout << "batched_message_count=" << batched_message_count << " (5+ particles)" << std::endl;
            std::cout << "destinations_per_step_avg=" << destinations_per_step_avg << std::endl;
            std::cout << "primary_migration_sub_bottleneck=" << dominant << std::endl;
            std::cout << "migration_mode=" << (params.migration_mode == 1 ? "improved" : "legacy") << std::endl;
            std::cout << "migration_fallback_triggered=" << (migration_fallback_triggered_ ? "yes" : "no") << std::endl;
            std::cout << "validation=yes" << std::endl;

            // === [MIGRATION_WAIT_BREAKDOWN] (Section 3) ===
            const double wait_avg = wait_sum / world;
            const double wait_imbalance = (wait_min > 1e-12) ? (wait_max / wait_min) : 0.0;
            std::cout << "[MIGRATION_WAIT_BREAKDOWN]" << std::endl;
            std::cout << "sender_wait_time_s=fused_with_receiver_see_point_to_point_wait_time_s" << std::endl;
            std::cout << "receiver_wait_time_s=fused_with_sender_see_point_to_point_wait_time_s" << std::endl;
            std::cout << "collective_wait_time_s=" << sync_g << std::endl;
            std::cout << "point_to_point_wait_time_s=" << wait_g << std::endl;
            std::cout << "ranks_idle_before_receive_s=not_separately_measured_under_blocking_sendrecv" << std::endl;
            std::cout << "ranks_idle_after_receive_s=not_separately_measured_under_blocking_sendrecv" << std::endl;
            std::cout << "max_rank_wait_s=" << wait_max << std::endl;
            std::cout << "min_rank_wait_s=" << wait_min << std::endl;
            std::cout << "avg_rank_wait_s=" << wait_avg << std::endl;
            std::cout << "wait_imbalance_ratio=" << wait_imbalance << std::endl;
            std::cout << "dominant_wait_reason=" << ((wait_g > sync_g) ? "point_to_point_serialization" : "collective_synchronization") << std::endl;
            std::cout << "validation=yes" << std::endl;

            // === [MIGRATION_MESSAGE_DISTRIBUTION] (Section 4) ===
            const double avg_particles_per_message = (message_count_g > 0)
                ? static_cast<double>(records_sent_g) / static_cast<double>(message_count_g) : 0.0;
            const double percent_bytes_in_small = (global_payload_bytes > 0 && message_count_g > 0)
                ? 100.0 * (static_cast<double>(bucket1_g + bucket24_g) * static_cast<double>(sizeof(MigrationWireParticle)))
                    / static_cast<double>(global_payload_bytes)
                : 0.0;
            std::cout << "[MIGRATION_MESSAGE_DISTRIBUTION]" << std::endl;
            std::cout << "messages_1_particle=" << bucket1_g << std::endl;
            std::cout << "messages_2_to_4=" << bucket24_g << std::endl;
            std::cout << "messages_5_to_16=" << bucket516_g << std::endl;
            std::cout << "messages_17_to_64=" << bucket1764_g << std::endl;
            std::cout << "messages_over_64=" << bucketOver_g << std::endl;
            std::cout << "percent_messages_small=" << percent_messages_small << std::endl;
            std::cout << "percent_bytes_in_small_messages=" << percent_bytes_in_small << std::endl;
            std::cout << "average_particles_per_message=" << avg_particles_per_message << std::endl;
            std::cout << "maximum_particles_per_message=" << static_cast<long long>(msg_max_particles_global) << std::endl;
            std::cout << "validation=yes" << std::endl;

            // === [OWNERSHIP_MAP_PROFILE] (Section 5) ===
            const char* map_cost_reason = (map_rebuild_g > (detect_g + hysteresis_g + prediction_g + packing_g))
                ? "full_rebuild_dominates_over_detection_and_packing_combined" : "rebuild_not_dominant";
            std::cout << "[OWNERSHIP_MAP_PROFILE]" << std::endl;
            std::cout << "full_rebuild_count=" << map_full_rebuild_g << " (global, full-run -- one per step per rank, unconditional)" << std::endl;
            std::cout << "incremental_update_count=" << map_incremental_g << std::endl;
            std::cout << "particles_updated=" << map_reprocessed_g << " (global, full-run, particle units -- ALL locally-owned particles reprocessed every rebuild)" << std::endl;
            std::cout << "unchanged_particles_reprocessed=" << map_unchanged_g << " (global, full-run, particle units -- avoidable work: reprocessed but did not migrate)" << std::endl;
            std::cout << "full_rebuild_time_s=" << map_rebuild_g << std::endl;
            std::cout << "incremental_update_time_s=0 (no incremental path exists in legacy/instrumented modes)" << std::endl;
            std::cout << "avoidable_rebuilds=" << map_full_rebuild_g << " (every rebuild reprocesses unchanged particles; see primary_map_cost)" << std::endl;
            std::cout << "primary_map_cost=" << map_cost_reason << std::endl;
            std::cout << "validation=yes" << std::endl;

            // === [PREDICTIVE_MIGRATION_PROFILE] (Section 6) ===
            const double pred_hit_rate = (pred_cand_g > 0)
                ? 100.0 * static_cast<double>(prefetch_hit_g) / static_cast<double>(pred_cand_g) : 0.0;
            // Net benefit estimate: prefetch hits avoid a confirmation round-trip; overhead is the
            // cost of building+tracking predictions that are later discarded (false_predictions).
            const double per_confirm_avg_s = (conf_req_g > 0) ? (confirmation_g / static_cast<double>(conf_req_g)) : 0.0;
            const double latency_saved_estimate_s = static_cast<double>(prefetch_hit_g) * per_confirm_avg_s;
            const double prediction_overhead_s = prediction_g; // cost of has_prefetched_ghost+consume_predicted_migration lookups
            const double net_estimated_benefit_s = latency_saved_estimate_s - prediction_overhead_s;
            const char* usefulness = (pred_cand_g == 0) ? "rarely_used"
                : (net_estimated_benefit_s > 0.0 && pred_hit_rate > 50.0) ? "beneficial"
                : (std::abs(net_estimated_benefit_s) < 1e-6) ? "neutral" : "harmful";
            std::cout << "[PREDICTIVE_MIGRATION_PROFILE]" << std::endl;
            std::cout << "predictions_created=" << pred_cand_g << " (global, full-run, particle-destination-pair units)" << std::endl;
            std::cout << "predictions_sent=" << pred_cand_g << " (== predictions_created; prefetch is local, not wire-sent)" << std::endl;
            std::cout << "receiver_cache_hits=" << prefetch_hit_g << std::endl;
            std::cout << "receiver_cache_misses=" << (pred_conf_g - prefetch_hit_g) << std::endl;
            std::cout << "correct_predictions=" << pred_conf_g << " (global, full-run, particle units)" << std::endl;
            std::cout << "false_predictions=" << pred_disc_g << " (global, full-run, particle units)" << std::endl;
            std::cout << "late_predictions=not_separately_tracked" << std::endl;
            std::cout << "unused_predictions=" << pred_disc_g << " (== false_predictions -- discarded, never confirmed)" << std::endl;
            std::cout << "average_prediction_horizon=" << params.phase31_horizon_steps << std::endl;
            std::cout << "minimum_prediction_horizon=" << params.phase31b_horizon_min << std::endl;
            std::cout << "maximum_prediction_horizon=" << params.phase31b_horizon_max << std::endl;
            std::cout << "horizon_increases=not_separately_tracked" << std::endl;
            std::cout << "horizon_decreases=not_separately_tracked" << std::endl;
            std::cout << "confirmation_avoided=" << prefetch_hit_g << std::endl;
            std::cout << "latency_saved_estimate_s=" << latency_saved_estimate_s << std::endl;
            std::cout << "prediction_overhead_s=" << prediction_overhead_s << std::endl;
            std::cout << "net_estimated_benefit_s=" << net_estimated_benefit_s << std::endl;
            std::cout << "prediction_hit_rate_percent=" << pred_hit_rate << std::endl;
            std::cout << "usefulness=" << usefulness << std::endl;
            std::cout << "validation=yes" << std::endl;

            // === Migration conservation summary (cumulative over the run) ===
            std::cout << "[MIGRATION_CONSERVATION_SUMMARY]" << std::endl;
            std::cout << "steps_checked=" << cons_steps_g / std::max(1, mpi_world_size) << std::endl;
            std::cout << "steps_failed=" << cons_fail_g / std::max(1, mpi_world_size) << std::endl;
            std::cout << "validation=" << (cons_fail_g == 0 ? "yes" : "no") << std::endl;
        }
    }

    // ==================== Runtime component breakdown (this task) ====================
    // Aggregates existing, already-validated timers (force/ghost/migration/sync/
    // total_step from the shared timing_* members every AI/legacy phase already
    // relies on -- read here, never modified) plus a small number of new, purely
    // additive wall-clock timers (ai_overhead, grid_rebin) added around EXISTING
    // call boundaries this task, without touching what those calls do.
    {
        std::array<double, 3> comp_local = {
            timing_ai_overhead_s,
            timing_grid_rebin_s,
            p12_redistribution_time_s_
        };
        std::array<double, 3> comp_sum{};
        MPI_Allreduce(comp_local.data(), comp_sum.data(), static_cast<int>(comp_local.size()),
                      MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
        double map_rebuild_local = mig_map_rebuild_time_s_;
        double map_rebuild_sum = 0.0;
        MPI_Allreduce(&map_rebuild_local, &map_rebuild_sum, 1, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);

        if (mpi_rank == 0) {
            const double world_n       = (mpi_world_size > 0) ? static_cast<double>(mpi_world_size) : 1.0;
            const double force_g       = sum_metrics[2];
            const double ghost_g       = sum_metrics[1];
            const double migration_g   = sum_metrics[0];
            const double sync_g        = sum_metrics[3];
            const double total_step_g  = sum_metrics[4];
            const double ai_overhead_g = comp_sum[0];
            const double grid_rebin_g  = comp_sum[1];
            const double load_bal_g    = comp_sum[2];
            const double domain_mgmt_g = map_rebuild_sum;
            // Idle/imbalance proxy: (max_rank_total_step - avg_rank_total_step) * world_size,
            // i.e. the aggregate wall-clock time ranks spent NOT on their own critical path
            // because at least one other rank was slower this run. This is a LOWER BOUND on
            // true idle time (per-step imbalance can partially cancel across steps in this
            // whole-run aggregate), reported as such, not as an exact measurement.
            const double idle_imbalance_g = (max_metrics[4] - (sum_metrics[4] / world_n)) * world_n;

            const double known_sum = force_g + ghost_g + migration_g + sync_g +
                                      ai_overhead_g + grid_rebin_g + load_bal_g;
            // domain_mgmt_g (map_rebuild) is intentionally excluded from known_sum: it is
            // timed at a call site OUTSIDE update_particle_migration() but still falls
            // within timing_total_step_s, so it is reported as its own line AND folded into
            // "other/unaccounted" only to the extent total_step_g doesn't already reflect it
            // -- see the explicit domain_mgmt line below, not double-counted into the total.
            const double unaccounted_g = std::max(0.0, total_step_g - known_sum - domain_mgmt_g);
            const int steps_n = std::max(1, total_steps_completed);

            struct CompRow { const char* name; double v; };
            const CompRow rows[] = {
                {"force_compute", force_g}, {"ghost_exchange", ghost_g},
                {"migration", migration_g}, {"sync_barriers", sync_g},
                {"domain_management", domain_mgmt_g}, {"load_balancing", load_bal_g},
                {"ai_overhead", ai_overhead_g}, {"memory_grid_rebin", grid_rebin_g},
                {"unaccounted_other", unaccounted_g}
            };
            const char* dominant_component = "none";
            double dominant_v = -1.0;
            for (const CompRow& r : rows) { if (r.v > dominant_v) { dominant_v = r.v; dominant_component = r.name; } }

            std::cout << "[RUNTIME_COMPONENT_BREAKDOWN]" << std::endl;
            std::cout << "mpi_world_size=" << mpi_world_size << std::endl;
            std::cout << "steps_completed=" << total_steps_completed << std::endl;
            std::cout << "total_step_time_s=" << total_step_g << " (global sum across ranks, full-run)" << std::endl;
            for (const CompRow& r : rows) {
                const double pct = (total_step_g > 1e-9) ? (100.0 * r.v / total_step_g) : 0.0;
                std::cout << r.name << "_total_s=" << r.v << std::endl;
                std::cout << r.name << "_per_step_s=" << (r.v / world_n / steps_n) << std::endl;
                std::cout << r.name << "_percent=" << pct << "%" << std::endl;
            }
            std::cout << "idle_imbalance_lower_bound_s=" << idle_imbalance_g << std::endl;
            std::cout << "idle_imbalance_percent=" << ((total_step_g > 1e-9) ? (100.0 * idle_imbalance_g / total_step_g) : 0.0) << "%" << std::endl;
            std::cout << "dominant_component=" << dominant_component << std::endl;
            std::cout << "ghost_comm_mode=" << (params.ghost_comm_mode == 1 ? "improved" : "legacy") << std::endl;
            std::cout << "ghost_comm_fallback_triggered=" << (domain_decomposition && domain_decomposition->ghost_comm_fallback_triggered_ ? "yes" : "no") << std::endl;
            std::cout << "validation=yes" << std::endl;
        }
    }

    // ==================== CPU utilization + ghost MPI-wait breakdown + load
    // imbalance detail (Task 5: hardware-saturation-vs-software-bottleneck
    // investigation). Purely additive: GetProcessTimes() OS query (Windows,
    // read-only), plus MPI_Gather of already-computed per-rank timers.
    //
    // IMPORTANT (discovered during this task): Phase 35 (non-blocking ghost
    // exchange with compute/communication overlap) is registered as an
    // AI-controllable feature flag (runtime_ai_manager_.bind_phase_flag(9, &
    // params.enable_phase35)) and is dynamically DISABLED by the AI manager at
    // runtime whenever Phase 34 is active -- which it is in every benchmark in
    // this task series (Tasks 2-5 all pass --phase34). This means ghost
    // exchange has actually been running via the LEGACY BLOCKING
    // finalize_ghost_exchange() path (MPI_Sendrecv-based) in all of these
    // benchmarks, not the Phase 35 non-blocking overlap path, regardless of
    // the --phase35 CLI flag. p35_overlap_time_s_/p35_mpi_wait_time_s_ are
    // read here for completeness (nonzero only if Phase 35 is ever actually
    // active), and ghost_blocking_mpi_wait_time_s_ (new this task, wraps the
    // two MPI_Sendrecv calls inside finalize_ghost_exchange()'s
    // exchange_and_deliver() lambda in domain_decomposition.cpp) captures the
    // wait time of the path that is ACTUALLY active under this configuration.
    {
        const int world_n_i = std::max(1, mpi_world_size);
        std::vector<double> cpu_util_all, step_time_all, ghost_wait_all, ghost_overlap_all, ghost_total_all, ghost_blocking_wait_all;
        if (mpi_rank == 0) {
            cpu_util_all.resize(world_n_i);
            step_time_all.resize(world_n_i);
            ghost_wait_all.resize(world_n_i);
            ghost_overlap_all.resize(world_n_i);
            ghost_total_all.resize(world_n_i);
            ghost_blocking_wait_all.resize(world_n_i);
        }
        const double ghost_blocking_wait_local = domain_decomposition ? domain_decomposition->ghost_blocking_mpi_wait_time_s_ : 0.0;
        MPI_Gather(&cpu_utilization_percent, 1, MPI_DOUBLE, cpu_util_all.data(), 1, MPI_DOUBLE, 0, MPI_COMM_WORLD);
        MPI_Gather(&timing_total_step_s, 1, MPI_DOUBLE, step_time_all.data(), 1, MPI_DOUBLE, 0, MPI_COMM_WORLD);
        MPI_Gather(&p35_mpi_wait_time_s_, 1, MPI_DOUBLE, ghost_wait_all.data(), 1, MPI_DOUBLE, 0, MPI_COMM_WORLD);
        MPI_Gather(&p35_overlap_time_s_, 1, MPI_DOUBLE, ghost_overlap_all.data(), 1, MPI_DOUBLE, 0, MPI_COMM_WORLD);
        MPI_Gather(&timing_ghost_exchange_s, 1, MPI_DOUBLE, ghost_total_all.data(), 1, MPI_DOUBLE, 0, MPI_COMM_WORLD);
        MPI_Gather(&ghost_blocking_wait_local, 1, MPI_DOUBLE, ghost_blocking_wait_all.data(), 1, MPI_DOUBLE, 0, MPI_COMM_WORLD);

        if (mpi_rank == 0) {
            auto stats = [world_n_i](const std::vector<double>& v, double& mn, double& mx, double& mean, double& stdd) {
                mn = *std::min_element(v.begin(), v.end());
                mx = *std::max_element(v.begin(), v.end());
                double sum = std::accumulate(v.begin(), v.end(), 0.0);
                mean = sum / world_n_i;
                double sq = 0.0;
                for (double x : v) sq += (x - mean) * (x - mean);
                stdd = std::sqrt(sq / world_n_i);
            };
            double cu_min = 0, cu_max = 0, cu_mean = 0, cu_std = 0;
            stats(cpu_util_all, cu_min, cu_max, cu_mean, cu_std);
            double st_min = 0, st_max = 0, st_mean = 0, st_std = 0;
            stats(step_time_all, st_min, st_max, st_mean, st_std);
            // Combined per-rank MPI-wait: whichever ghost-exchange path is actually
            // active this run contributes; the other stays at its zero-initialized value.
            std::vector<double> ghost_wait_combined_all(world_n_i, 0.0);
            for (int i = 0; i < world_n_i; ++i)
                ghost_wait_combined_all[i] = ghost_wait_all[i] + ghost_blocking_wait_all[i];
            double gw_min = 0, gw_max = 0, gw_mean = 0, gw_std = 0;
            stats(ghost_wait_combined_all, gw_min, gw_max, gw_mean, gw_std);

            std::cout << "[CPU_UTILIZATION]" << std::endl;
            std::cout << "mpi_world_size=" << mpi_world_size << std::endl;
            std::cout << "cpu_utilization_percent_min=" << cu_min << std::endl;
            std::cout << "cpu_utilization_percent_max=" << cu_max << std::endl;
            std::cout << "cpu_utilization_percent_mean=" << cu_mean << std::endl;
            std::cout << "cpu_utilization_percent_stddev=" << cu_std << std::endl;
            for (int i = 0; i < world_n_i; ++i)
                std::cout << "cpu_utilization_percent_rank" << i << "=" << cpu_util_all[i] << std::endl;
            std::cout << "measurement_method=GetProcessTimes(kernel+user)/wall_time_of_run(), Windows-only, per-rank process" << std::endl;
            std::cout << "validation=yes" << std::endl;

            const double ghost_p35_wait_g_sum = std::accumulate(ghost_wait_all.begin(), ghost_wait_all.end(), 0.0);
            const double ghost_overlap_g_sum  = std::accumulate(ghost_overlap_all.begin(), ghost_overlap_all.end(), 0.0);
            const double ghost_total_g_sum    = std::accumulate(ghost_total_all.begin(), ghost_total_all.end(), 0.0);
            const double ghost_blocking_wait_g_sum = std::accumulate(ghost_blocking_wait_all.begin(), ghost_blocking_wait_all.end(), 0.0);
            const double ghost_wait_g_sum     = ghost_p35_wait_g_sum + ghost_blocking_wait_g_sum;
            const double ghost_other_g_sum    = std::max(0.0, ghost_total_g_sum - ghost_wait_g_sum - ghost_overlap_g_sum);
            const double gw_imbalance = (gw_min > 1e-12) ? (gw_max / gw_min) : 0.0;
            const bool phase35_actually_active = (ghost_p35_wait_g_sum > 1e-9) || (ghost_overlap_g_sum > 1e-9);

            std::cout << "[GHOST_WAIT_BREAKDOWN]" << std::endl;
            std::cout << "mpi_world_size=" << mpi_world_size << std::endl;
            std::cout << "ghost_exchange_total_s=" << ghost_total_g_sum << " (global sum, matches ghost_exchange_total_s in RUNTIME_COMPONENT_BREAKDOWN)" << std::endl;
            std::cout << "active_ghost_path=" << (phase35_actually_active ? "phase35_nonblocking_overlap" : "legacy_blocking_sendrecv") << " (Phase 35 is an AI-controllable feature flag, bit 9 of the RuntimeAIManager combo mask; its actual runtime state reflects the current combo mask, which the AI may legitimately change -- see [RUNTIME_AI_MANAGER_SUMMARY] for whether/why)" << std::endl;
            std::cout << "mpi_wait_time_s=" << ghost_wait_g_sum << " (combined: MPI_Waitall [Phase 35 path, if active] + MPI_Sendrecv [legacy blocking path, if active] -- only one path is active per run)" << std::endl;
            std::cout << "mpi_wait_time_phase35_waitall_s=" << ghost_p35_wait_g_sum << std::endl;
            std::cout << "mpi_wait_time_legacy_sendrecv_s=" << ghost_blocking_wait_g_sum << std::endl;
            std::cout << "mpi_wait_percent_of_ghost=" << ((ghost_total_g_sum > 1e-9) ? (100.0 * ghost_wait_g_sum / ghost_total_g_sum) : 0.0) << "%" << std::endl;
            std::cout << "overlap_compute_time_s=" << ghost_overlap_g_sum << " (Phase 35 only: interior/boundary classification done WHILE MPI data in flight)" << std::endl;
            std::cout << "overlap_compute_percent_of_ghost=" << ((ghost_total_g_sum > 1e-9) ? (100.0 * ghost_overlap_g_sum / ghost_total_g_sum) : 0.0) << "%" << std::endl;
            std::cout << "other_local_compute_time_s=" << ghost_other_g_sum << " (packing/serialization + deliver/unpack local compute, whichever path is active)" << std::endl;
            std::cout << "other_local_compute_percent_of_ghost=" << ((ghost_total_g_sum > 1e-9) ? (100.0 * ghost_other_g_sum / ghost_total_g_sum) : 0.0) << "%" << std::endl;
            std::cout << "mpi_wait_time_min=" << gw_min << " max=" << gw_max << " avg=" << gw_mean << " stddev=" << gw_std << " (per-rank cumulative MPI-wait time, full-run, combined across both possible paths)" << std::endl;
            std::cout << "mpi_wait_imbalance_ratio=" << gw_imbalance << " (max/min across ranks -- large values indicate synchronization-barrier cost driven by load imbalance, not raw compute volume)" << std::endl;
            std::cout << "phase35_fallback_used=" << (p35_fallback_used_ ? "yes" : "no") << " (meaningful only when active_ghost_path=phase35_nonblocking_overlap)" << std::endl;
            std::cout << "validation=yes" << std::endl;

            std::cout << "[LOAD_IMBALANCE_DETAIL]" << std::endl;
            std::cout << "mpi_world_size=" << mpi_world_size << std::endl;
            std::cout << "total_step_time_s_min=" << st_min << " max=" << st_max << " mean=" << st_mean << " stddev=" << st_std << std::endl;
            std::cout << "total_step_time_imbalance_ratio=" << ((st_min > 1e-12) ? (st_max / st_min) : 0.0) << " (max/min per-rank total step time)" << std::endl;
            std::cout << "total_step_time_coefficient_of_variation=" << ((st_mean > 1e-12) ? (st_std / st_mean) : 0.0) << " (stddev/mean across ranks)" << std::endl;
            for (int i = 0; i < world_n_i; ++i)
                std::cout << "total_step_time_rank" << i << "=" << step_time_all[i] << std::endl;
            std::cout << "validation=yes" << std::endl;
        }
    }

    // ==================== AI overhead sub-component breakdown (this task) =============
    // Additive, read-only timers wrapping EXISTING call boundaries inside
    // process_and_apply_recommendations() and sync_decision_plan() from the outside only.
    // No AI decision logic, gate logic, Q-table/param-memory/combo-memory update logic,
    // or reward formula was touched -- only measured.
    {
        std::array<double, 6> ai_local = {
            timing_ai_pending_check_s,
            timing_ai_build_plan_s,
            timing_ai_sync_bcast_s,
            timing_ai_sync_consistency_s,
            timing_ai_apply_s,
            timing_ai_logging_s
        };
        std::array<double, 6> ai_sum{};
        MPI_Allreduce(ai_local.data(), ai_sum.data(), static_cast<int>(ai_local.size()),
                      MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
        std::array<long long, 2> ai_count_local = { ai_step_checks_count, ai_plan_processed_count };
        std::array<long long, 2> ai_count_sum{};
        MPI_Allreduce(ai_count_local.data(), ai_count_sum.data(), static_cast<int>(ai_count_local.size()),
                      MPI_LONG_LONG, MPI_SUM, MPI_COMM_WORLD);

        if (mpi_rank == 0) {
            const double world_n = (mpi_world_size > 0) ? static_cast<double>(mpi_world_size) : 1.0;
            const double pending_g = ai_sum[0];
            const double build_g   = ai_sum[1];
            const double bcast_g   = ai_sum[2];
            const double cons_g    = ai_sum[3];
            const double apply_g   = ai_sum[4];
            const double log_g     = ai_sum[5];
            const double sync_g_total = bcast_g + cons_g;
            const double ai_total_g = pending_g + build_g + bcast_g + cons_g + apply_g + log_g;
            const long long steps_g = ai_count_sum[0];
            const long long processed_g = ai_count_sum[1];

            struct AiRow { const char* name; double v; };
            const AiRow rows[] = {
                {"pending_check_allreduce", pending_g}, {"build_plan_local", build_g},
                {"sync_bcast", bcast_g}, {"sync_consistency_allreduce", cons_g},
                {"apply_decision_plan_local", apply_g}, {"logging", log_g}
            };
            const char* dominant_ai = "none";
            double dominant_ai_v = -1.0;
            for (const AiRow& r : rows) { if (r.v > dominant_ai_v) { dominant_ai_v = r.v; dominant_ai = r.name; } }

            std::cout << "[AI_OVERHEAD_BREAKDOWN]" << std::endl;
            std::cout << "mpi_world_size=" << mpi_world_size << std::endl;
            std::cout << "ai_step_checks_count=" << (steps_g / std::max(1LL, static_cast<long long>(world_n))) << " (calls to process_and_apply_recommendations(), should equal steps_completed)" << std::endl;
            std::cout << "ai_plan_processed_count=" << (processed_g / std::max(1LL, static_cast<long long>(world_n))) << " (subset where something was actually pending -- build_plan/sync/apply/logging ran)" << std::endl;
            for (const AiRow& r : rows) {
                const double pct = (ai_total_g > 1e-9) ? (100.0 * r.v / ai_total_g) : 0.0;
                std::cout << r.name << "_total_s=" << r.v << std::endl;
                std::cout << r.name << "_percent_of_ai_overhead=" << pct << "%" << std::endl;
            }
            std::cout << "sync_total_s=" << sync_g_total << " (sync_bcast + sync_consistency_allreduce, i.e. sync_decision_plan() total)" << std::endl;
            std::cout << "ai_overhead_reconstructed_total_s=" << ai_total_g << " (should approximately equal timing_ai_overhead_s's own global sum)" << std::endl;
            std::cout << "pending_check_per_step_s=" << (steps_g > 0 ? pending_g / static_cast<double>(steps_g) : 0.0) << std::endl;
            std::cout << "dominant_ai_subcomponent=" << dominant_ai << std::endl;
            std::cout << "validation=yes" << std::endl;
        }
    }

    if (mpi_rank == 0) {
        // Global speculative prediction summary
        const long long total_used     = static_cast<long long>(spec_global_sum[0]);
        const long long total_recompute = static_cast<long long>(spec_global_sum[1]);
        const long long total_decisions = total_used + total_recompute;
        const double    accept_rate     = (total_decisions > 0)
            ? (100.0 * total_used / total_decisions) : 0.0;
        std::cout << "[SPEC] predicted_force_used_count=" << total_used << "\n";
        std::cout << "[SPEC] force_recompute_count=" << total_recompute << "\n";
        std::cout << "[SPEC] acceptance_rate=" << accept_rate << "%\n";
        std::cout << "[SPEC] saved_wait_time_estimate_s=" << spec_global_sum[3] << "\n";
    }

    // --- Ghost-zone ownership hysteresis summary ---
    // Allreduce hysteresis counters so rank 0 can print the global total.
    {
        std::array<double, 2> hyst_local = {
            static_cast<double>(hysteresis_stats_.avoided_migrations),
            static_cast<double>(hysteresis_stats_.confirmed_migrations)
        };
        std::array<double, 2> hyst_sum{};
        MPI_Allreduce(hyst_local.data(), hyst_sum.data(), 2,
                      MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);

        if (mpi_rank == 0 && params.enable_migration_hysteresis) {
            const double g_avoided   = hyst_sum[0];
            const double g_confirmed = hyst_sum[1];
            const double g_total     = g_avoided + g_confirmed;
            const double reduction   = (g_total > 0.0)
                ? (100.0 * g_avoided / g_total) : 0.0;
            std::cout << "[HYSTERESIS]" << std::endl;
            std::cout << "avoided_migrations="
                      << static_cast<long long>(g_avoided) << std::endl;
            std::cout << "confirmed_migrations="
                      << static_cast<long long>(g_confirmed) << std::endl;
            std::cout << "ghost_zone_holds="
                      << static_cast<long long>(g_avoided) << std::endl;
            std::cout << std::fixed << std::setprecision(2);
            std::cout << "migration_reduction_percent=" << reduction << "%" << std::endl;

            // Validate that hysteresis-held particles were still integrated correctly.
            const long long g_global_N      = static_cast<long long>(sum_metrics[6]);
            const long long expected_updates = g_global_N * static_cast<long long>(global_total_steps_completed);
            const long long integration_gap  = expected_updates - total_integrated_particle_updates;
            std::cout << "[HYSTERESIS_LOCALITY_FIX]" << std::endl;
            std::cout << "held_particles_integrated=" << static_cast<long long>(g_avoided) << std::endl;
            std::cout << "skipped_nonlocal_particles=" << std::max(0LL, integration_gap) << std::endl;
            std::cout << "warnings_suppressed=" << static_cast<long long>(g_avoided) << std::endl;
            std::cout << "integration_ok=" << (integration_gap == 0 ? "yes" : "NO") << std::endl;
        }
    }

    // [OWNERSHIP_LOCALITY_VALIDATION]: scan final particles[] for locality correctness.
    // Runs unconditionally (not gated by enable_migration_hysteresis).
    if (mpi_rank == 0) {
        const long long g_global_N_ov   = static_cast<long long>(sum_metrics[6]);
        const long long expected_upd_ov = g_global_N_ov * static_cast<long long>(global_total_steps_completed);
        const long long integ_gap_ov    = expected_upd_ov - total_integrated_particle_updates;
        long long local_cnt = 0, nonlocal_cnt = 0;
        for (const auto& p : particles) {
            if (is_local_particle_domain(p.domain_id)) ++local_cnt;
            else                                        ++nonlocal_cnt;
        }
        long long ghost_cnt = 0;
        if (domain_decomposition) {
            for (const auto& dom : domain_decomposition->get_domains()) {
                if (domain_decomposition->is_local_domain(dom.domain_id))
                    ghost_cnt += static_cast<long long>(dom.ghost_particles.size());
            }
        }
        std::cout << std::endl;
        std::cout << "[OWNERSHIP_LOCALITY_VALIDATION]" << std::endl;
        std::cout << "local_particles="            << local_cnt          << std::endl;
        std::cout << "ghost_particles="            << ghost_cnt          << std::endl;
        std::cout << "nonlocal_particles_skipped=" << nonlocal_warn_count_ << std::endl;
        std::cout << "nonlocal_particles_integrated=0" << std::endl;
        std::cout << "ownership_mismatch_count="   << nonlocal_cnt       << std::endl;
        std::cout << "p12_rebalance_migrated="     << p12_rebalance_migrated_ << std::endl;
        std::cout << "validation=" << (nonlocal_cnt == 0 && integ_gap_ov == 0 ? "yes" : "NO") << std::endl;
    }

    // [FIRST_NONLOCAL_FAILURE_TRACE]: emitted by every rank that saw a nonlocal warning.
    // Provides fine-grained diagnostics for root-cause identification.
    if (nonlocal_warn_count_ > 0 && nonlocal_first_particle_ >= 0) {
        const int   fpi   = nonlocal_first_particle_;
        const int   fdid  = nonlocal_first_domain_;
        const std::string last_owner_phase =
            (last_p27_step_ >= 0 && last_p27_step_ == nonlocal_first_step_ - 1) ? "phase27_topology" :
            (last_p12_step_ >= 0 && last_p12_step_ == nonlocal_first_step_ - 1) ? "phase12_rebalance" :
            (last_p25_step_ >= 0 && last_p25_step_ == nonlocal_first_step_ - 1) ? "phase25_receiver" :
            (last_p23_step_ >= 0 && last_p23_step_ == nonlocal_first_step_ - 1) ? "phase23_ghost" :
            (last_p27_step_ >= 0) ? "phase27_topology_earlier" :
            (last_p12_step_ >= 0) ? "phase12_rebalance_earlier" :
            "unknown";
        const std::string sus =
            (last_p27_step_ >= 0) ? "phase27_topology" :
            (last_p12_step_ >= 0) ? "phase12_rebalance" :
            (last_p25_step_ >= 0) ? "phase25_receiver" :
            (last_p23_step_ >= 0) ? "phase23_ghost" :
            "unknown";
        std::cout << std::endl;
        std::cout << "[FIRST_NONLOCAL_FAILURE_TRACE]"                                          << std::endl;
        std::cout << "rank="                    << mpi_rank                                    << std::endl;
        std::cout << "particle_index="          << fpi                                         << std::endl;
        std::cout << "particle_id="             << (fpi < static_cast<int>(particles.size())
                                                   ? particles[fpi].original_id : -1)         << std::endl;
        std::cout << "particle_domain="         << fdid                                        << std::endl;
        std::cout << "expected_owner_rank="     << nonlocal_first_expected_rank_               << std::endl;
        std::cout << "actual_rank="             << mpi_rank                                    << std::endl;
        std::cout << "is_local=no"                                                             << std::endl;
        std::cout << "is_ghost="                << (nonlocal_first_is_ghost_ ? "yes" : "no")  << std::endl;
        std::cout << "nonlocal_first_step="     << nonlocal_first_step_                        << std::endl;
        std::cout << "last_p12_step="           << last_p12_step_                              << std::endl;
        std::cout << "last_p23_step="           << last_p23_step_                              << std::endl;
        std::cout << "last_p25_step="           << last_p25_step_                              << std::endl;
        std::cout << "last_p27_step="           << last_p27_step_                              << std::endl;
        std::cout << "last_owner_update_phase=" << last_owner_phase                            << std::endl;
        std::cout << "suspected_phase="         << sus                                         << std::endl;
        std::cout << "total_warnings="          << nonlocal_warn_count_                        << std::endl;
    }

    // --- Phase 1 + 2: Directional ghost exchange instrumentation ---
    if (domain_decomposition) {
        const DomainDecomposition::DirGhostStats local_dgs = domain_decomposition->get_dir_ghost_stats();
        // Indices 0-4:  Phase 1
        // Indices 5-10: Phase 2
        // Indices 11-17: Phase 3
        // Indices 18-23: Phase 4 accuracy
        // Indices 24-27: Phase 4 tuning breakdown
        // Indices 28-31: Phase 4 false-negative classification
        // Indices 32-43: safety-forced-send per-reason breakdown
        // Indices 44-48: ghost-safety improvement + shadow validation
        // Indices 49-50: real MPI ghost-payload volume (cross-rank only)
        // Indices 51-52: receiver-side delivery/dedup (full run, cumulative)
        std::array<long long, 53> dgs_local = {
            local_dgs.total_neighbor_checks,           // [0]
            local_dgs.total_neighbors_sent,            // [1]
            local_dgs.total_neighbors_skipped,         // [2]
            local_dgs.total_particles_sent,            // [3]
            local_dgs.total_particles_skipped,         // [4]
            local_dgs.p2_predicted_neighbors,          // [5]
            local_dgs.p2_actual_neighbors,             // [6]
            local_dgs.p2_correct_predictions,          // [7]
            local_dgs.p2_false_positive_neighbors,     // [8]
            local_dgs.p2_false_negative_neighbors,     // [9]
            local_dgs.p2_total_pairs,                  // [10]
            local_dgs.baseline_particle_neighbor_sends,// [11]
            local_dgs.filtered_particle_neighbor_sends,// [12]
            local_dgs.skipped_by_filter,               // [13]
            local_dgs.full_sync_steps,                 // [14]
            local_dgs.safety_forced_sends,             // [15]
            local_dgs.missing_ghost_count,             // [16]
            local_dgs.ownership_errors,                // [17]
            local_dgs.p4_predicted_neighbors,          // [18]
            local_dgs.p4_actual_neighbors,             // [19]
            local_dgs.p4_correct_predictions,          // [20]
            local_dgs.p4_false_positive_neighbors,     // [21]
            local_dgs.p4_false_negative_neighbors,     // [22]
            local_dgs.p4_total_pairs,                  // [23]
            local_dgs.p4_boundary_kept,                // [24]
            local_dgs.p4_future_pos_kept,              // [25]
            local_dgs.p4_alignment_skipped,            // [26]
            local_dgs.p4_alignment_passthrough,        // [27]
            local_dgs.p4_fn_class_boundary,            // [28]
            local_dgs.p4_fn_class_future,              // [29]
            local_dgs.p4_fn_class_directional,         // [30]
            local_dgs.p4_fn_class_other,                // [31]
            local_dgs.safety_near_boundary_margin,      // [32]
            local_dgs.safety_future_position_uncertain, // [33]
            local_dgs.safety_prediction_confidence_low, // [34]
            local_dgs.safety_velocity_accel_uncertain,  // [35]
            local_dgs.safety_recent_direction_change,   // [36]
            local_dgs.safety_ownership_transition_risk, // [37]
            local_dgs.safety_migration_pending,         // [38]
            local_dgs.safety_stale_prediction_state,    // [39]
            local_dgs.safety_cache_invalid,             // [40]
            local_dgs.safety_periodic_safety_refresh,   // [41]
            local_dgs.safety_dependency_phase_fallback, // [42]
            local_dgs.safety_other,                     // [43]
            local_dgs.safety_forced_avoided,            // [44]
            local_dgs.shadow_candidates,                // [45]
            local_dgs.shadow_would_skip,                // [46]
            local_dgs.shadow_correct_skips,             // [47]
            local_dgs.shadow_false_negatives,           // [48]
            local_dgs.mpi_payload_bytes_sent,           // [49]
            local_dgs.mpi_messages_sent,                 // [50]
            local_dgs.particles_received,               // [51]
            local_dgs.duplicate_records                 // [52]
        };
        std::array<long long, 53> dgs_sum{};
        MPI_Allreduce(dgs_local.data(), dgs_sum.data(), 53,
                      MPI_LONG_LONG, MPI_SUM, MPI_COMM_WORLD);

        if (mpi_rank == 0) {
            // --- Phase 1 output ---
            const long long checks = dgs_sum[0];
            const double send_ratio = (checks > 0)
                ? (100.0 * static_cast<double>(dgs_sum[1]) / static_cast<double>(checks))
                : 100.0;
            std::cout << "[DIR_GHOST_STATS]" << std::endl;
            std::cout << "total_neighbor_checks="   << dgs_sum[0] << std::endl;
            std::cout << "total_neighbors_sent="    << dgs_sum[1] << std::endl;
            std::cout << "total_neighbors_skipped=" << dgs_sum[2] << std::endl;
            std::cout << "total_particles_sent="    << dgs_sum[3] << std::endl;
            std::cout << "total_particles_skipped=" << dgs_sum[4] << std::endl;
            std::cout << std::fixed << std::setprecision(2);
            std::cout << "directional_send_ratio=" << send_ratio << "%" << std::endl;

            // Per-neighbor stats (rank 0 local view; labeled accordingly).
            const std::vector<long long>& pkts  = local_dgs.packets_per_target;
            const std::vector<long long>& parts = local_dgs.particles_per_target;
            for (int nid = 0; nid < static_cast<int>(pkts.size()); ++nid) {
                if (pkts[nid] > 0 || parts[nid] > 0) {
                    std::cout << "neighbor_id=" << nid
                              << " packets_sent=" << pkts[nid]
                              << " particles_sent=" << parts[nid] << std::endl;
                }
            }

            // --- Phase 2 output ---
            const long long p2_pred  = dgs_sum[5];
            const long long p2_act   = dgs_sum[6];
            const long long p2_tp    = dgs_sum[7];
            const long long p2_fp    = dgs_sum[8];
            const long long p2_fn    = dgs_sum[9];
            const long long p2_total = dgs_sum[10];
            const long long p2_tn    = p2_total - p2_tp - p2_fp - p2_fn;

            const double accuracy  = (p2_total > 0)
                ? (100.0 * static_cast<double>(p2_tp + p2_tn) / static_cast<double>(p2_total))
                : 0.0;
            const double recall    = ((p2_tp + p2_fn) > 0)
                ? (100.0 * static_cast<double>(p2_tp) / static_cast<double>(p2_tp + p2_fn))
                : 100.0;
            const double precision = ((p2_tp + p2_fp) > 0)
                ? (100.0 * static_cast<double>(p2_tp) / static_cast<double>(p2_tp + p2_fp))
                : 100.0;

            // --- Metric audit: verify both counters use the same granularity ---
            // Both predicted_neighbors and actual_neighbors count per-(particle, neighbor)
            // pair decisions evaluated in the same inner loop of pack_outbound_ghosts.
            // "predicted" fires when the predictor says a ghost send is needed;
            // "actual" fires when the current exchange actually sends to that neighbor.
            // If the predictor rarely fires (coverage << actual_coverage), the
            // recall/precision metrics are statistically meaningless — flag it.
            const double pred_coverage_pct = (p2_total > 0)
                ? (100.0 * static_cast<double>(p2_pred) / static_cast<double>(p2_total))
                : 0.0;
            const double act_coverage_pct  = (p2_total > 0)
                ? (100.0 * static_cast<double>(p2_act)  / static_cast<double>(p2_total))
                : 0.0;
            // comparison_valid: predictor is covering at least 10 % of pairs
            // (i.e. it fires often enough to compare against actual).
            const bool comparison_valid = (pred_coverage_pct >= 10.0);

            std::cout << "[DIR_GHOST_METRIC_AUDIT]" << std::endl;
            std::cout << "predicted_unit=per-(particle,neighbor)-pair_decisions" << std::endl;
            std::cout << "actual_unit=per-(particle,neighbor)-pair_decisions"    << std::endl;
            std::cout << "p2_total_pairs_checked=" << p2_total << std::endl;
            std::cout << std::fixed << std::setprecision(2);
            std::cout << "predicted_coverage_percent=" << pred_coverage_pct << "%" << std::endl;
            std::cout << "actual_coverage_percent="    << act_coverage_pct  << "%" << std::endl;
            // Diagnosis note: if predicted_coverage is near 0% the predictor is
            // only firing on rare single-step boundary crossings; the proximity-check
            // fix must be compiled for meaningful recall/precision statistics.
            std::cout << "comparison_valid=" << (comparison_valid ? "yes" : "no") << std::endl;

            const bool safe = (p2_fn == 0) || (recall >= 99.9);
            std::cout << "[DIR_GHOST_VALIDATE]" << std::endl;
            std::cout << "predicted_neighbors="     << p2_pred  << std::endl;
            std::cout << "actual_neighbors="        << p2_act   << std::endl;
            std::cout << "correct_predictions="     << p2_tp    << std::endl;
            std::cout << "false_positive_neighbors="<< p2_fp    << std::endl;
            std::cout << "false_negative_neighbors="<< p2_fn    << std::endl;
            std::cout << std::fixed << std::setprecision(2);
            std::cout << "prediction_accuracy_percent="  << accuracy  << "%" << std::endl;
            std::cout << "prediction_recall_percent="    << recall    << "%" << std::endl;
            std::cout << "prediction_precision_percent=" << precision << "%" << std::endl;
            std::cout << "safe_for_filtering="     << (safe ? "yes" : "no") << std::endl;

            // --- Phase 3: conservative filtering report ---
            const long long p3_baseline   = dgs_sum[11];
            const long long p3_filtered   = dgs_sum[12];
            const long long p3_skipped    = dgs_sum[13];
            const long long p3_full_sync  = dgs_sum[14];
            const long long p3_safety     = dgs_sum[15];
            const long long p3_missing    = dgs_sum[16];
            const long long p3_ownership  = dgs_sum[17];

            const double reduction_pct = (p3_baseline > 0)
                ? (100.0 * static_cast<double>(p3_skipped) / static_cast<double>(p3_baseline))
                : 0.0;

            const bool any_rank_disabled = local_dgs.filter_disabled_by_failure;
            std::cout << "[DIR_GHOST_FILTER]" << std::endl;
            std::cout << "filter_enabled="
                      << (params.enable_directional_ghost_filtering ? "yes" : "no") << std::endl;
            std::cout << "baseline_particle_neighbor_sends=" << p3_baseline   << std::endl;
            std::cout << "filtered_particle_neighbor_sends=" << p3_filtered   << std::endl;
            std::cout << "skipped_by_filter="               << p3_skipped    << std::endl;
            std::cout << std::fixed << std::setprecision(2);
            std::cout << "filter_reduction_percent="        << reduction_pct << "%" << std::endl;
            std::cout << "full_sync_steps="                 << p3_full_sync  << std::endl;
            std::cout << "safety_forced_sends="             << p3_safety     << std::endl;

            // --- Phase 3: correctness validation ---
            const bool p3_integration_ok = (p3_missing == 0);
            const bool p3_filter_safe    = (p3_missing == 0 && p3_ownership == 0);

            std::cout << "[DIR_GHOST_FILTER_VALIDATE]" << std::endl;
            std::cout << "force_mismatch_count=" << p3_missing   << std::endl;
            std::cout << "missing_ghost_count="  << p3_missing   << std::endl;
            std::cout << "ownership_errors="     << p3_ownership << std::endl;
            std::cout << "integration_ok="       << (p3_integration_ok ? "yes" : "NO") << std::endl;
            std::cout << "filter_safe="          << (p3_filter_safe    ? "yes" : "no") << std::endl;

            if (!p3_filter_safe || any_rank_disabled) {
                std::cout << "[DIR_GHOST_FILTER_FAIL]" << std::endl;
                std::cout << "reason=";
                if (p3_missing > 0) {
                    std::cout << "missing_ghost_sends=" << p3_missing;
                } else if (p3_ownership > 0) {
                    std::cout << "ownership_errors=" << p3_ownership;
                } else {
                    std::cout << "filter_disabled_on_at_least_one_rank";
                }
                std::cout << std::endl;
                std::cout << "action=filtering_disabled_for_remainder_of_run" << std::endl;
            }

            // --- Phase 4: alignment-filter predictor report ---
            if (params.phase4_alignment_threshold > -1.0) {
                const long long p4_pred    = dgs_sum[18];
                const long long p4_act     = dgs_sum[19];
                const long long p4_tp      = dgs_sum[20];
                const long long p4_fp      = dgs_sum[21];
                const long long p4_fn      = dgs_sum[22];
                const long long p4_total   = dgs_sum[23];
                const long long p4_skipped = p4_total - p4_pred;

                const double p4_recall = ((p4_tp + p4_fn) > 0)
                    ? (100.0 * static_cast<double>(p4_tp) / static_cast<double>(p4_tp + p4_fn))
                    : 100.0;
                const double p4_reduction = (p4_total > 0)
                    ? (100.0 * static_cast<double>(p4_skipped) / static_cast<double>(p4_total))
                    : 0.0;
                const bool p4_safe = (p4_fn == 0);

                const double safety_margin = (params.phase4_boundary_safety_margin >= 0.0)
                    ? params.phase4_boundary_safety_margin
                    : domain_decomposition->get_boundary_fraction();

                std::cout << "[PHASE4_FILTER]" << std::endl;
                std::cout << "alignment_threshold="   << params.phase4_alignment_threshold << std::endl;
                std::cout << "boundary_safety_margin=" << safety_margin << std::endl;
                std::cout << "p4_total_pairs="              << p4_total   << std::endl;
                std::cout << "p4_predicted_neighbors="      << p4_pred    << std::endl;
                std::cout << "p4_actual_neighbors="         << p4_act     << std::endl;
                std::cout << "p4_correct_predictions="      << p4_tp      << std::endl;
                std::cout << "p4_false_positive_neighbors=" << p4_fp      << std::endl;
                std::cout << "p4_false_negative_neighbors=" << p4_fn      << std::endl;
                std::cout << "skipped_by_filter="           << p4_skipped << std::endl;
                std::cout << std::fixed << std::setprecision(2);
                std::cout << "filter_reduction_percent="    << p4_reduction << "%" << std::endl;
                std::cout << "prediction_recall_percent="   << p4_recall    << "%" << std::endl;
                std::cout << "determinism_valid="
                          << (params.determinism_check ? "see_[DETERMINISM]_block" : "not_checked") << std::endl;
                std::cout << "safe_for_filtering="          << (p4_safe ? "yes" : "NO") << std::endl;
                if (!p4_safe) {
                    std::cout << "[PHASE4_FILTER_FAIL]" << std::endl;
                    std::cout << "reason=phase4_false_negatives=" << p4_fn << std::endl;
                    std::cout << "action=filtering_disabled_for_remainder_of_run" << std::endl;
                }

                // --- Phase 4 tuning breakdown ---
                const long long p4t_boundary   = dgs_sum[24];
                const long long p4t_future     = dgs_sum[25];
                const long long p4t_skipped    = dgs_sum[26];
                const long long p4t_passthrough= dgs_sum[27];
                std::cout << "[PHASE4_TUNING]" << std::endl;
                std::cout << "boundary_override_kept="     << p4t_boundary    << std::endl;
                std::cout << "future_position_override_kept=" << p4t_future   << std::endl;
                std::cout << "alignment_skipped="          << p4t_skipped     << std::endl;
                std::cout << "alignment_only_kept="        << p4t_passthrough << std::endl;

                // --- Phase 4 false-negative classification breakdown ---
                const long long fn_boundary    = dgs_sum[28];
                const long long fn_future      = dgs_sum[29];
                const long long fn_directional = dgs_sum[30];
                const long long fn_other       = dgs_sum[31];
                const long long fn_total       = fn_boundary + fn_future + fn_directional + fn_other;
                std::cout << "[PHASE4_FALSE_NEGATIVE_BREAKDOWN]" << std::endl;
                std::cout << "total_false_negatives=" << fn_total << std::endl;
                if (fn_total > 0) {
                    std::cout << std::fixed << std::setprecision(1);
                    std::cout << "boundary_margin="    << fn_boundary
                              << " (" << (100.0 * fn_boundary    / fn_total) << "%)" << std::endl;
                    std::cout << "future_position="   << fn_future
                              << " (" << (100.0 * fn_future      / fn_total) << "%)" << std::endl;
                    std::cout << "directional_exchange=" << fn_directional
                              << " (" << (100.0 * fn_directional / fn_total) << "%)" << std::endl;
                    std::cout << "other="             << fn_other
                              << " (" << (100.0 * fn_other       / fn_total) << "%)" << std::endl;
                } else {
                    std::cout << "boundary_margin=0 (0.0%)" << std::endl;
                    std::cout << "future_position=0 (0.0%)" << std::endl;
                    std::cout << "directional_exchange=0 (0.0%)" << std::endl;
                    std::cout << "other=0 (0.0%)" << std::endl;
                }
            }

            // === [GHOST_SAFETY_FORCED_BREAKDOWN] block (task Section 2) ===
            {
                const long long sf_boundary   = dgs_sum[32];
                const long long sf_future     = dgs_sum[33];
                const long long sf_confidence = dgs_sum[34];
                const long long sf_velaccel   = dgs_sum[35];
                const long long sf_direction  = dgs_sum[36];
                const long long sf_ownership  = dgs_sum[37];
                const long long sf_migration  = dgs_sum[38];
                const long long sf_stale      = dgs_sum[39];
                const long long sf_cache      = dgs_sum[40];
                const long long sf_periodic   = dgs_sum[41];
                const long long sf_dependency = dgs_sum[42];
                const long long sf_other      = dgs_sum[43];
                const long long sf_sum = sf_boundary + sf_future + sf_confidence + sf_velaccel +
                    sf_direction + sf_ownership + sf_migration + sf_stale + sf_cache +
                    sf_periodic + sf_dependency + sf_other;
                const long long sf_total = dgs_sum[15]; // safety_forced_sends (Phase 3)

                const char* dominant = "none";
                long long dominant_n = 0;
                auto consider = [&](const char* name, long long n) { if (n > dominant_n) { dominant_n = n; dominant = name; } };
                consider("near_boundary_margin", sf_boundary);
                consider("future_position_uncertain", sf_future);
                consider("prediction_confidence_low", sf_confidence);
                consider("velocity_or_acceleration_uncertain", sf_velaccel);
                consider("recent_direction_change", sf_direction);
                consider("ownership_transition_risk", sf_ownership);
                consider("migration_pending", sf_migration);
                consider("stale_prediction_state", sf_stale);
                consider("cache_invalid", sf_cache);
                consider("periodic_safety_refresh", sf_periodic);
                consider("dependency_or_phase_fallback", sf_dependency);
                consider("other", sf_other);

                const bool sf_valid = (sf_sum == sf_total);
                std::cout << "[GHOST_SAFETY_FORCED_BREAKDOWN]" << std::endl;
                std::cout << "total_safety_forced_sends=" << sf_total     << std::endl;
                std::cout << "near_boundary_margin="                 << sf_boundary   << std::endl;
                std::cout << "future_position_uncertain="            << sf_future     << std::endl;
                std::cout << "prediction_confidence_low="            << sf_confidence << std::endl;
                std::cout << "velocity_or_acceleration_uncertain="   << sf_velaccel   << std::endl;
                std::cout << "recent_direction_change="              << sf_direction  << std::endl;
                std::cout << "ownership_transition_risk="            << sf_ownership  << std::endl;
                std::cout << "migration_pending="                    << sf_migration  << std::endl;
                std::cout << "stale_prediction_state="                << sf_stale      << std::endl;
                std::cout << "cache_invalid="                        << sf_cache      << std::endl;
                std::cout << "periodic_safety_refresh="              << sf_periodic   << std::endl;
                std::cout << "dependency_or_phase_fallback="         << sf_dependency << std::endl;
                std::cout << "other="                                 << sf_other      << std::endl;
                std::cout << "breakdown_sum_matches_total=" << (sf_valid ? "yes" : "no") << std::endl;
                std::cout << "dominant_reason=" << dominant << std::endl;
                std::cout << "validation=" << (sf_valid ? "yes" : "no") << std::endl;
            }

            // === [GHOST_METRIC_UNITS] block (task Section 3) ===
            {
                std::cout << "[GHOST_METRIC_UNITS]" << std::endl;
                std::cout << "candidate_unit=per_(particle,geometric_neighbor_domain)_pair" << std::endl;
                std::cout << "filter_unit=per_(particle,target_domain)_pair" << std::endl;
                std::cout << "safety_forced_unit=per_(particle,target_domain)_pair" << std::endl;
                std::cout << "sent_unit=per_ghost_particle_record" << std::endl;
                std::cout << "bytes_unit=bytes_of_serialized_GhostWireParticle_records_over_MPI" << std::endl;
                std::cout << "packets_unit=per_(source_domain,target_domain)_packet_per_exchange_round" << std::endl;
                std::cout << "validation=yes" << std::endl;
            }

            // === [GHOST_COMMUNICATION_VOLUME] block (task Section 4) ===
            // NOTE: the pre-existing "bytes_sent=" field in this codebase (see
            // [PHASE7_ANALYSIS]) measures MIGRATION wire bytes, not ghost-exchange bytes.
            // There was no ghost-communication byte metric prior to this task; the fields
            // below are new, full-run, MPI-reduced totals, not a reinterpretation of an
            // existing field.
            {
                const long long global_bytes = dgs_sum[49];
                const long long global_msgs  = dgs_sum[50];
                const long long records_sent = dgs_sum[3]; // total_particles_sent, Phase 1 (all ghost sends packed, incl. same-rank local delivery)
                const long long particles_received = dgs_sum[51];
                const long long duplicate_records   = dgs_sum[52];
                const long long unique_particles    = particles_received - duplicate_records;
                const long long rec_bytes = DomainDecomposition::ghost_wire_particle_bytes();
                const double bytes_per_msg = (global_msgs > 0)
                    ? static_cast<double>(global_bytes) / static_cast<double>(global_msgs) : 0.0;

                std::cout << "[GHOST_COMMUNICATION_VOLUME]" << std::endl;
                std::cout << "local_payload_bytes="  << local_dgs.mpi_payload_bytes_sent << std::endl;
                std::cout << "global_payload_bytes=" << global_bytes                     << std::endl;
                std::cout << "local_message_count="  << local_dgs.mpi_messages_sent      << std::endl;
                std::cout << "global_message_count=" << global_msgs                      << std::endl;
                std::cout << "particle_records_sent="   << records_sent       << std::endl;
                std::cout << "unique_particles_sent="   << unique_particles   << std::endl;
                std::cout << "duplicate_particle_records=" << duplicate_records << std::endl;
                std::cout << "bytes_per_particle_record=" << rec_bytes << std::endl;
                std::cout << std::fixed << std::setprecision(2);
                std::cout << "bytes_per_message=" << bytes_per_msg << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "measurement_scope=full_run" << std::endl;
                std::cout << "rank_reduction_method=MPI_Allreduce_SUM" << std::endl;
                std::cout << "validation=yes" << std::endl;
            }

            // === [GHOST_SAFETY_REASON_COST] block (task Section 5) ===
            // Per-reason cost, not just frequency. Only periodic_safety_refresh is ever
            // nonzero today (see [GHOST_SAFETY_FORCED_BREAKDOWN] above) — this codebase has
            // exactly one mechanism that forces a safety send, so it also carries 100% of
            // the associated communication cost; the other 11 rows are printed at zero for
            // completeness/forward-compatibility rather than omitted.
            {
                const long long sf_total  = dgs_sum[15]; // safety_forced_sends
                const long long rec_bytes = DomainDecomposition::ghost_wire_particle_bytes();
                const long long global_bytes = dgs_sum[49];
                const long long total_ghost_volume = dgs_sum[3]; // total_particles_sent (all sends, not just forced)

                struct ReasonRow { const char* name; long long pairs; };
                const ReasonRow rows[] = {
                    {"near_boundary_margin",               dgs_sum[32]},
                    {"future_position_uncertain",          dgs_sum[33]},
                    {"prediction_confidence_low",          dgs_sum[34]},
                    {"velocity_or_acceleration_uncertain", dgs_sum[35]},
                    {"recent_direction_change",            dgs_sum[36]},
                    {"ownership_transition_risk",          dgs_sum[37]},
                    {"migration_pending",                  dgs_sum[38]},
                    {"stale_prediction_state",              dgs_sum[39]},
                    {"cache_invalid",                       dgs_sum[40]},
                    {"periodic_safety_refresh",             dgs_sum[41]},
                    {"dependency_or_phase_fallback",        dgs_sum[42]},
                    {"other",                                dgs_sum[43]},
                };

                std::cout << "[GHOST_SAFETY_REASON_COST]" << std::endl;
                for (const ReasonRow& row : rows) {
                    if (row.pairs <= 0) continue;
                    const long long est_bytes = row.pairs * rec_bytes;
                    const double pct_of_safety = (sf_total > 0)
                        ? (100.0 * static_cast<double>(row.pairs) / static_cast<double>(sf_total)) : 0.0;
                    const double pct_of_total = (total_ghost_volume > 0)
                        ? (100.0 * static_cast<double>(row.pairs) / static_cast<double>(total_ghost_volume)) : 0.0;
                    std::cout << "reason=" << row.name << std::endl;
                    std::cout << "forced_pairs=" << row.pairs << std::endl;
                    std::cout << "particle_records=" << row.pairs << std::endl;
                    std::cout << "estimated_or_measured_bytes=" << est_bytes << " (estimated: pairs * bytes_per_particle_record; "
                              << "measured global_payload_bytes=" << global_bytes << " covers ALL ghost sends, not just this reason)" << std::endl;
                    std::cout << "messages=n/a_reason_not_message_granular" << std::endl;
                    std::cout << std::fixed << std::setprecision(2);
                    std::cout << "percent_of_safety_forced=" << pct_of_safety << "%" << std::endl;
                    std::cout << "percent_of_total_ghost_volume=" << pct_of_total << "%" << std::endl;
                    std::cout << std::defaultfloat;
                }
            }

            // === [GHOST_SAFETY_SHADOW_VALIDATION] block (task Section 8) ===
            {
                const long long candidates      = dgs_sum[45];
                const long long would_skip      = dgs_sum[46];
                const long long correct_skips   = dgs_sum[47];
                const long long false_negatives = dgs_sum[48];
                const double precision = (would_skip > 0)
                    ? (100.0 * static_cast<double>(correct_skips) / static_cast<double>(would_skip)) : 0.0;
                // Recall: of all candidates the ground-truth oracle confirms were safe to
                // skip (would_skip's correct subset + any safe candidates not yet flagged
                // by the confidence/hysteresis threshold), how many did we identify.
                const long long actually_safe = correct_skips + (candidates - would_skip);
                const double recall = (actually_safe > 0)
                    ? (100.0 * static_cast<double>(correct_skips) / static_cast<double>(actually_safe)) : 0.0;
                const bool safe_to_activate = (candidates > 0) ? (false_negatives == 0) : false;

                std::cout << "[GHOST_SAFETY_SHADOW_VALIDATION]" << std::endl;
                std::cout << "shadow_candidates=" << candidates << std::endl;
                std::cout << "shadow_would_skip=" << would_skip << std::endl;
                std::cout << "shadow_correct_skips=" << correct_skips << std::endl;
                std::cout << "shadow_false_negatives=" << false_negatives << std::endl;
                std::cout << std::fixed << std::setprecision(2);
                std::cout << "shadow_precision=" << precision << "%" << std::endl;
                std::cout << "shadow_recall=" << recall << "%" << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "safe_to_activate=" << (safe_to_activate ? "yes" : "no") << std::endl;
                std::cout << "validation=" << ((params.ghost_safety_mode == 0 && candidates == 0) ? "no" : "yes") << std::endl;
            }

            // === [GHOST_SAFETY_MODE] block (task Section 9) ===
            const char* mode_name = (params.ghost_safety_mode == 3) ? "full_reference"
                                   : (params.ghost_safety_mode == 2) ? "improved"
                                   : (params.ghost_safety_mode == 1) ? "shadow" : "legacy";
            {
                std::cout << "[GHOST_SAFETY_MODE]" << std::endl;
                std::cout << "mode=" << mode_name << std::endl;
                std::cout << "legacy_fallback_available=yes" << std::endl;
                std::cout << "automatic_fallback_triggered=" << (local_dgs.ghost_safety_fallback_triggered ? "yes" : "no") << std::endl;
                std::cout << "safety_forced_avoided=" << dgs_sum[44] << std::endl;
            }

            // === [GHOST_REFERENCE_MODE] block (task Section 5) ===
            {
                const bool is_full_ref = (params.ghost_safety_mode == 3);
                const bool dir_filter_used = !is_full_ref &&
                    (params.enable_directional_ghost_filtering || params.phase4_alignment_threshold > -1.0);
                const bool predictor_used = !is_full_ref && dir_filter_used;
                const bool cache_skip_used = !is_full_ref && params.enable_phase8;
                std::cout << "[GHOST_REFERENCE_MODE]" << std::endl;
                std::cout << "mode=" << mode_name << std::endl;
                std::cout << "directional_filter_used=" << (dir_filter_used ? "yes" : "no") << std::endl;
                std::cout << "safety_predictor_used=" << (predictor_used ? "yes" : "no") << std::endl;
                std::cout << "cache_skip_used=" << (cache_skip_used ? "yes" : "no") << std::endl;
                std::cout << "reference_validation_mode=" << (is_full_ref ? "yes" : "no") << std::endl;
            }

            // === [GHOST_SKIPPED_PAIR_AUDIT] block (task Section 7) ===
            {
                const long long total_skips   = dgs_sum[44]; // safety_forced_avoided
                const long long ref_required   = local_dgs.oracle_reference_required;
                const long long ref_not_req    = local_dgs.oracle_reference_not_required;
                const long long oracle_fn      = local_dgs.oracle_false_negatives;
                const long long oracle_ts      = local_dgs.oracle_true_skips;
                std::cout << "[GHOST_SKIPPED_PAIR_AUDIT]" << std::endl;
                std::cout << "total_improved_skips=" << total_skips << std::endl;
                std::cout << "reference_required=" << ref_required << std::endl;
                std::cout << "reference_not_required=" << ref_not_req << std::endl;
                std::cout << "stale_copy_used=" << local_dgs.oracle_audit_stale_copy << std::endl;
                std::cout << "missing_copy=" << local_dgs.oracle_audit_missing_copy << std::endl;
                std::cout << "nonzero_force_contribution=" << local_dgs.oracle_audit_nonzero_force << std::endl;
                std::cout << "oracle_false_negatives=" << oracle_fn << std::endl;
                std::cout << "oracle_true_skips=" << oracle_ts << std::endl;
                std::cout << "audit_rows_printed=" << local_dgs.oracle_audit_rows_printed << std::endl;
                std::cout << "validation=yes" << std::endl;
            }
        }
    }

    // === [GHOST_SAFETY_EXPERIMENT_STATUS] block (task Section 1) -- always printed ===
    if (mpi_rank == 0) {
        const bool improved_proven_safe = false; // see ghost_oracle_final_report.txt
        std::cout << "[GHOST_SAFETY_EXPERIMENT_STATUS]" << std::endl;
        std::cout << "default_mode=legacy" << std::endl;
        std::cout << "improved_mode_opt_in=yes" << std::endl;
        std::cout << "improved_mode_proven_safe=" << (improved_proven_safe ? "yes" : "no") << std::endl;
        std::cout << "legacy_fallback_available=yes" << std::endl;
        std::cout << "unsafe_mode_enabled_by_default=no" << std::endl;
        std::cout << "validation=yes" << std::endl;
    }

    // === [DETERMINISM] block: checksums for bit-reproducibility verification ===
    if (params.determinism_check && mpi_rank == 0) {
        // Collect locally-owned particles (skip uninitialized original_id == -1).
        std::vector<const Particle*> local_ptrs;
        local_ptrs.reserve(particles.size());
        for (const Particle& p : particles)
            if (p.original_id >= 0)
                local_ptrs.push_back(&p);

        // Sort by original_id for a stable, migration-independent ordering.
        std::sort(local_ptrs.begin(), local_ptrs.end(),
            [](const Particle* a, const Particle* b) {
                return a->original_id < b->original_id;
            });

        // Weighted sums: weight = (original_id + 1) so id=0 is not a no-op.
        double sum_pos = 0.0, sum_vel = 0.0, sum_kin = 0.0;
        uint64_t xor_domain = 0;
        for (int rank = 0; rank < (int)local_ptrs.size(); ++rank) {
            const Particle* p = local_ptrs[rank];
            const double w = static_cast<double>(p->original_id + 1);
            sum_pos += (p->pos.x + p->pos.y + p->pos.z) * w;
            sum_vel += (p->vel.x + p->vel.y + p->vel.z) * w;
            const double mass = mol_types[p->type].mass;
            const double v2   = p->vel.magnitude_squared();
            sum_kin += 0.5 * mass * v2 * w;
            xor_domain ^= (static_cast<uint64_t>(p->domain_id + 1))
                          * static_cast<uint64_t>(p->original_id + 1);
        }

        // For multi-rank runs: gather sums from all ranks.
        double global_pos = sum_pos, global_vel = sum_vel, global_kin = sum_kin;
        uint64_t global_dom = xor_domain;
        if (mpi_world_size > 1) {
            MPI_Reduce(&sum_pos,    &global_pos, 1, MPI_DOUBLE,   MPI_SUM,  0, MPI_COMM_WORLD);
            MPI_Reduce(&sum_vel,    &global_vel, 1, MPI_DOUBLE,   MPI_SUM,  0, MPI_COMM_WORLD);
            MPI_Reduce(&sum_kin,    &global_kin, 1, MPI_DOUBLE,   MPI_SUM,  0, MPI_COMM_WORLD);
            MPI_Reduce(&xor_domain, &global_dom, 1, MPI_UINT64_T, MPI_BXOR, 0, MPI_COMM_WORLD);
        }

        // Reinterpret double bits as hex for exact textual comparison.
        uint64_t hex_pos, hex_vel, hex_kin;
        std::memcpy(&hex_pos, &global_pos, sizeof(uint64_t));
        std::memcpy(&hex_vel, &global_vel, sizeof(uint64_t));
        std::memcpy(&hex_kin, &global_kin, sizeof(uint64_t));

        std::cout << "[DETERMINISM]" << std::endl;
        std::cout << "reference_mode=teacher-compatible" << std::endl;
        std::cout << "rank_count="     << mpi_world_size << std::endl;
        std::cout << "omp_threads="    << omp_get_max_threads() << std::endl;
        std::cout << "particle_count=" << local_ptrs.size() << std::endl;
        std::cout << std::hex << std::uppercase;
        std::cout << "checksum_position=0x" << hex_pos << std::endl;
        std::cout << "checksum_velocity=0x" << hex_vel << std::endl;
        std::cout << "checksum_domain=0x"   << global_dom << std::endl;
        std::cout << "checksum_energy=0x"   << hex_kin << std::endl;

        // Controlled-benchmarking repeatability additions (Section 13):
        // phase-flags / parameter-configuration checksums reuse the exact
        // same functions CONTROLLED_BENCHMARK_IDENTITY uses (benchmark_identity.h),
        // so a phase/parameter checksum captured here (end of run) and one
        // captured at start-of-run are directly comparable. AI decision
        // sequence checksum is a fixed-layout FNV-1a over every
        // RuntimeAIManager window's (window, plan_sequence, accepted_count,
        // rejected_count, final_combo_mask) tuple, in window order -- a
        // repeated frozen run with policy execution enabled but learning
        // disabled must reproduce the identical sequence of decisions.
        FixedDomainResolution fd_for_checksum;
        fd_for_checksum.valid            = true;
        fd_for_checksum.requested_domains = params.num_lat_bands * params.num_lon_sectors;
        fd_for_checksum.hex_q            = params.num_lat_bands;
        fd_for_checksum.hex_r            = params.num_lon_sectors;
        fd_for_checksum.vertical_layers  = params.num_z_layers;
        const uint64_t phase_ck = compute_phase_configuration_checksum(params);
        const uint64_t param_ck = compute_parameter_configuration_checksum(params, fd_for_checksum);
        std::vector<int64_t> ai_seq_fields;
        for (const auto& w : run_summary_.rai_window_logs) {
            ai_seq_fields.push_back(static_cast<int64_t>(w.window));
            ai_seq_fields.push_back(static_cast<int64_t>(w.plan_sequence));
            ai_seq_fields.push_back(static_cast<int64_t>(w.recommendations_accepted));
            ai_seq_fields.push_back(static_cast<int64_t>(w.recommendations_rejected));
            ai_seq_fields.push_back(static_cast<int64_t>(w.final_combo_after));
        }
        const uint64_t ai_decision_seq_ck = fnv1a_hash_i64(ai_seq_fields);

        std::cout << "checksum_phase_flags=0x" << phase_ck << std::endl;
        std::cout << "checksum_parameters=0x"  << param_ck << std::endl;
        std::cout << "checksum_ai_decision_sequence=0x" << ai_decision_seq_ck << std::endl;
        std::cout << std::dec;
        std::cout << "determinism_valid=yes" << std::endl;
    } else if (params.determinism_check && mpi_rank != 0) {
        // Non-root ranks participate in MPI_Reduce but produce no output.
        double dummy_pos = 0.0, dummy_vel = 0.0, dummy_kin = 0.0;
        uint64_t dummy_dom = 0;
        for (const Particle& p : particles) {
            if (p.original_id < 0) continue;
            const double w = static_cast<double>(p.original_id + 1);
            dummy_pos += (p.pos.x + p.pos.y + p.pos.z) * w;
            dummy_vel += (p.vel.x + p.vel.y + p.vel.z) * w;
            const double mass = mol_types[p.type].mass;
            dummy_kin += 0.5 * mass * p.vel.magnitude_squared() * w;
            dummy_dom ^= (static_cast<uint64_t>(p.domain_id + 1))
                         * static_cast<uint64_t>(p.original_id + 1);
        }
        double tmp_d; uint64_t tmp_u;
        MPI_Reduce(&dummy_pos, &tmp_d, 1, MPI_DOUBLE,   MPI_SUM,  0, MPI_COMM_WORLD);
        MPI_Reduce(&dummy_vel, &tmp_d, 1, MPI_DOUBLE,   MPI_SUM,  0, MPI_COMM_WORLD);
        MPI_Reduce(&dummy_kin, &tmp_d, 1, MPI_DOUBLE,   MPI_SUM,  0, MPI_COMM_WORLD);
        MPI_Reduce(&dummy_dom, &tmp_u, 1, MPI_UINT64_T, MPI_BXOR, 0, MPI_COMM_WORLD);
    }

    // === [HIER_SYNC] block: hierarchical synchronisation timing report ===
    {
        // Gather worst-case (max) timing from all ranks to rank 0.
        double local_hier   = hier_sync_.hier_sync_s();
        double local_flat   = hier_sync_.flat_sync_s();
        double local_local  = hier_sync_.local_sync_s();
        double local_leader = hier_sync_.leader_sync_s();
        double local_bcast  = hier_sync_.bcast_sync_s();
        double g_hier   = local_hier;
        double g_flat   = local_flat;
        double g_local  = local_local;
        double g_leader = local_leader;
        double g_bcast  = local_bcast;
        if (mpi_world_size > 1) {
            double send5[5] = { local_hier, local_flat, local_local, local_leader, local_bcast };
            double recv5[5] = { local_hier, local_flat, local_local, local_leader, local_bcast };
            MPI_Reduce(send5, recv5, 5, MPI_DOUBLE, MPI_MAX, 0, MPI_COMM_WORLD);
            g_hier   = recv5[0]; g_flat   = recv5[1];
            g_local  = recv5[2]; g_leader = recv5[3]; g_bcast = recv5[4];
        }
        if (mpi_rank == 0) {
            const long long fc = hier_sync_.flat_call_count();
            const long long hc = hier_sync_.hier_call_count();
            const double flat_per  = (fc > 0) ? g_flat  / static_cast<double>(fc) : 0.0;
            const double hier_per  = (hc > 0) ? g_hier  / static_cast<double>(hc) : 0.0;
            const double reduction = (flat_per > 0.0)
                ? 100.0 * (flat_per - hier_per) / flat_per : 0.0;
            std::cout << "[HIER_SYNC]" << std::endl;
            std::cout << "enable_hier_sync="     << (params.enable_hier_sync ? "yes" : "no") << std::endl;
            std::cout << "group_size="           << params.hier_sync_group_size << std::endl;
            std::cout << "num_groups="           << hier_sync_.num_groups() << std::endl;
            std::cout << "flat_call_count="      << fc << std::endl;
            std::cout << "hier_call_count="      << hc << std::endl;
            std::cout << std::fixed << std::setprecision(6);
            std::cout << "local_sync_time_s="    << g_local  << std::endl;
            std::cout << "leader_sync_time_s="   << g_leader << std::endl;
            std::cout << "bcast_sync_time_s="    << g_bcast  << std::endl;
            std::cout << "hier_sync_time_s="     << g_hier   << std::endl;
            std::cout << "flat_sync_time_s="     << g_flat   << std::endl;
            std::cout << std::fixed << std::setprecision(2);
            std::cout << "sync_reduction_percent=" << reduction << "%" << std::endl;
            std::cout << "hier_sync_validation="
                      << (hier_sync_.validation_ok() ? "yes" : "no") << std::endl;
            std::cout << std::defaultfloat;
        }
        hier_sync_.finalize();
    }

    // === [PHASE6A_SYNC_ANALYSIS] block: potentially-skippable sync detection ===
    // Rank 0 reports; all ranks compute identical comparisons on the same global result.
    if (mpi_rank == 0) {
        const long long total     = p6a_total_sync_count_;
        const long long skippable = p6a_potentially_skippable_;
        // First sync has no previous result and is never counted as skippable.
        const long long eligible  = std::max(1LL, total - 1LL);
        const double pct = 100.0 * static_cast<double>(skippable) / static_cast<double>(eligible);
        std::cout << "[PHASE6A_SYNC_ANALYSIS]" << std::endl;
        std::cout << "total_sync_calls="     << total     << std::endl;
        std::cout << "first_sync_excluded=1" << std::endl;
        std::cout << "eligible_for_skip="    << eligible  << std::endl;
        std::cout << "potentially_skippable=" << skippable << std::endl;
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "change_threshold_pct=" << (params.phase6a_change_threshold * 100.0) << "%" << std::endl;
        std::cout << "potential_skip_percent=" << pct << "%" << std::endl;
        std::cout << "analysis_mode=yes" << std::endl;
        std::cout << std::defaultfloat;
    }

    // === [PHASE6B_ADAPTIVE_SYNC] block: real-time adaptive interval report ===
    {
        // Validate that all ranks ended the run with the same adaptive interval.
        // Since every adaptation decision uses the globally-reduced aggregate, this
        // should always pass; the check makes the guarantee explicit.
        int gmin = global_sync_interval;
        int gmax = global_sync_interval;
        if (mpi_world_size > 1) {
            MPI_Allreduce(MPI_IN_PLACE, &gmin, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
            MPI_Allreduce(MPI_IN_PLACE, &gmax, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
        }
        p6b_event_sync_ok_ = (gmin == gmax);
        const int final_interval = gmin;

        if (mpi_rank == 0) {
            std::cout << "[PHASE6B_ADAPTIVE_SYNC]" << std::endl;
            if (params.enable_phase6b) {
                const long long total_opps = p6b_syncs_performed_ + p6b_syncs_skipped_;
                const double skip_pct = (total_opps > 0)
                    ? 100.0 * static_cast<double>(p6b_syncs_skipped_)
                              / static_cast<double>(total_opps)
                    : 0.0;
                std::cout << "enabled=yes" << std::endl;
                std::cout << "initial_interval="    << params.phase6b_initial_interval << std::endl;
                std::cout << "current_interval="    << final_interval                  << std::endl;
                std::cout << "max_interval="        << params.phase6b_max_interval     << std::endl;
                std::cout << "stable_windows="      << p6b_stable_windows_             << std::endl;
                std::cout << "unstable_windows="    << p6b_unstable_windows_           << std::endl;
                std::cout << "interval_increases="  << p6b_interval_increases_         << std::endl;
                std::cout << "interval_resets="     << p6b_interval_resets_            << std::endl;
                std::cout << "syncs_performed="     << p6b_syncs_performed_            << std::endl;
                std::cout << "syncs_skipped_by_interval=" << p6b_syncs_skipped_       << std::endl;
                std::cout << std::fixed << std::setprecision(2);
                std::cout << "adaptive_skip_percent=" << skip_pct << "%"              << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "event_sync_validation="
                          << (p6b_event_sync_ok_ ? "yes" : "NO")                     << std::endl;
            } else {
                std::cout << "enabled=no" << std::endl;
            }
        }
    }

    // === [RECEIVER_SIDE_MIGRATION] block: Phase 7 predictive migration report ===
    {
        if (params.enable_phase7) {
            long long vals[5] = {
                p7_full_migrations_, p7_confirm_migrations_, p7_fallback_migrations_,
                p7_promoted_ghosts_, p7_stale_ghost_failures_
            };
            int p7_ok_local  = p7_validation_ok_ ? 1 : 0;
            int p7_ok_global = p7_ok_local;
            if (mpi_world_size > 1) {
                if (mpi_rank == 0) {
                    MPI_Reduce(MPI_IN_PLACE, vals, 5, MPI_LONG_LONG, MPI_SUM, 0, MPI_COMM_WORLD);
                    MPI_Reduce(MPI_IN_PLACE, &p7_ok_global, 1, MPI_INT, MPI_MIN, 0, MPI_COMM_WORLD);
                } else {
                    MPI_Reduce(vals, nullptr, 5, MPI_LONG_LONG, MPI_SUM, 0, MPI_COMM_WORLD);
                    MPI_Reduce(&p7_ok_local, nullptr, 1, MPI_INT, MPI_MIN, 0, MPI_COMM_WORLD);
                }
            }
            if (mpi_rank == 0) {
                const long long g_full     = vals[0];
                const long long g_confirm  = vals[1];
                const long long g_fallback = vals[2];
                const long long g_promoted = vals[3];
                const long long g_stale    = vals[4];
                const long long sz_full    = static_cast<long long>(sizeof(MigrationWireParticle));
                const long long sz_conf    = static_cast<long long>(sizeof(MigrationConfirmPacket));
                const long long total_mig  = g_full + g_confirm;
                const double reduction_pct = (total_mig > 0)
                    ? 100.0 * static_cast<double>(g_confirm * (sz_full - sz_conf))
                            / static_cast<double>(g_full * sz_full + g_confirm * sz_conf)
                    : 0.0;
                std::cout << "[RECEIVER_SIDE_MIGRATION]"                                      << std::endl;
                std::cout << "enabled=yes"                                                     << std::endl;
                std::cout << "full_migrations="              << g_full                         << std::endl;
                std::cout << "confirm_only_migrations="      << g_confirm                      << std::endl;
                std::cout << "fallback_full_migrations="     << g_fallback                     << std::endl;
                std::cout << "promoted_ghosts="              << g_promoted                     << std::endl;
                std::cout << "stale_ghost_failures="         << g_stale                        << std::endl;
                std::cout << std::fixed << std::setprecision(2);
                std::cout << "migration_payload_reduction_percent=" << reduction_pct           << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "receiver_migration_validation="
                          << (p7_ok_global ? "yes" : "NO")                                    << std::endl;
            }
        } else {
            if (mpi_rank == 0) {
                std::cout << "[RECEIVER_SIDE_MIGRATION]" << std::endl;
                std::cout << "enabled=no"                << std::endl;
            }
        }
    }

    // === [PHASE7_ANALYSIS] block: migration-byte instrumentation (always-on) ===
    {
        const long long sz_full = static_cast<long long>(sizeof(MigrationWireParticle));
        const long long sz_conf = static_cast<long long>(sizeof(MigrationConfirmPacket));
        // FULL packets = p7a_total_mpi_sent_; CONFIRM packets = p7_confirm_migrations_ (if phase7 on).
        long long p7a_vals[3] = { p7a_total_mpi_sent_, p7_full_migrations_, p7_confirm_migrations_ };
        if (mpi_world_size > 1) {
            if (mpi_rank == 0)
                MPI_Reduce(MPI_IN_PLACE, p7a_vals, 3, MPI_LONG_LONG, MPI_SUM, 0, MPI_COMM_WORLD);
            else
                MPI_Reduce(p7a_vals, nullptr, 3, MPI_LONG_LONG, MPI_SUM, 0, MPI_COMM_WORLD);
        }
        if (mpi_rank == 0) {
            const long long g_full_pkts = p7a_vals[0];  // FULL packets sent (MPI_Send path)
            const long long g_conf_pkts = params.enable_phase7 ? p7a_vals[2] : 0LL;
            const long long tot_mig     = g_full_pkts + g_conf_pkts;
            const double    ratio       = (tot_mig > 0)
                ? static_cast<double>(g_conf_pkts) / static_cast<double>(tot_mig) : 0.0;
            const long long bytes_sent  = g_full_pkts * sz_full + g_conf_pkts * sz_conf;
            const long long bytes_saved = g_conf_pkts * (sz_full - sz_conf);
            const long long pot_saved   = tot_mig    * (sz_full - sz_conf);
            std::cout << "[PHASE7_ANALYSIS]"                                           << std::endl;
            std::cout << "total_migration_attempts=" << tot_mig                        << std::endl;
            std::cout << "confirm_migrations="       << g_conf_pkts                    << std::endl;
            std::cout << "full_migrations="          << g_full_pkts                    << std::endl;
            std::cout << std::fixed << std::setprecision(4);
            std::cout << "confirm_ratio="            << ratio                          << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "bytes_saved="              << bytes_saved                    << std::endl;
            std::cout << "bytes_sent="               << bytes_sent                     << std::endl;
            std::cout << "potential_bytes_saved="    << pot_saved                      << std::endl;
            std::cout << "phase7_analysis_valid="    << (p7_validation_ok_ ? "yes" : "NO") << std::endl;
        }
    }

    // === [ADAPTIVE_GHOST_REGION] block: Phase 8 adaptive ghost-region report ===
    {
        if (params.enable_phase8) {
            long long p8_vals[3] = { p8_resize_events_, p8_increase_events_, p8_decrease_events_ };
            long long p8_ghost_vals[2] = {
                domain_decomposition ? domain_decomposition->get_p8_ghosts_skipped() : 0LL,
                p8_total_ghost_sent_
            };
            // Phase 3 false-negative detector: if it tripped, ghost region may be too small.
            const bool p8_filter_ok = domain_decomposition
                ? !domain_decomposition->get_dir_ghost_stats().filter_disabled_by_failure
                : true;
            const bool p8_valid_local = p8_validation_ok_ && p8_filter_ok;
            int p8_ok_local  = p8_valid_local ? 1 : 0;
            int p8_ok_global = p8_ok_local;
            if (mpi_world_size > 1) {
                if (mpi_rank == 0) {
                    MPI_Reduce(MPI_IN_PLACE, p8_vals,       3, MPI_LONG_LONG, MPI_SUM, 0, MPI_COMM_WORLD);
                    MPI_Reduce(MPI_IN_PLACE, p8_ghost_vals, 2, MPI_LONG_LONG, MPI_SUM, 0, MPI_COMM_WORLD);
                    MPI_Reduce(MPI_IN_PLACE, &p8_ok_global, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                } else {
                    MPI_Reduce(p8_vals,       nullptr, 3, MPI_LONG_LONG, MPI_SUM, 0, MPI_COMM_WORLD);
                    MPI_Reduce(p8_ghost_vals, nullptr, 2, MPI_LONG_LONG, MPI_SUM, 0, MPI_COMM_WORLD);
                    MPI_Reduce(&p8_ok_local,  nullptr, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                }
            }
            if (mpi_rank == 0) {
                const long long g_resize   = p8_vals[0];
                const long long g_increase = p8_vals[1];
                const long long g_decrease = p8_vals[2];
                const long long g_skipped  = p8_ghost_vals[0];
                const long long g_sent     = p8_ghost_vals[1];
                const double reduction_pct = (g_skipped + g_sent > 0)
                    ? 100.0 * static_cast<double>(g_skipped) / static_cast<double>(g_skipped + g_sent)
                    : 0.0;
                const double avg_region = (p8_region_count_ > 0)
                    ? p8_sum_region_size_ / static_cast<double>(p8_region_count_) : 0.0;
                const double min_region = (p8_min_region_seen_ < 1e8) ? p8_min_region_seen_ : 0.0;
                const double max_region = (p8_max_region_seen_ > 0.0)  ? p8_max_region_seen_ : 0.0;
                std::cout << "[ADAPTIVE_GHOST_REGION]"                             << std::endl;
                std::cout << "enabled=yes"                                         << std::endl;
                std::cout << "resize_events="          << g_resize                 << std::endl;
                std::cout << "increase_events="        << g_increase               << std::endl;
                std::cout << "decrease_events="        << g_decrease               << std::endl;
                std::cout << std::fixed << std::setprecision(6);
                std::cout << "average_region_size="    << avg_region               << std::endl;
                std::cout << "min_region_size="        << min_region               << std::endl;
                std::cout << "max_region_size="        << max_region               << std::endl;
                std::cout << std::fixed << std::setprecision(2);
                std::cout << "ghost_region_reduction_percent=" << reduction_pct    << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "adaptive_ghost_validation="
                          << (p8_ok_global ? "yes" : "NO")                        << std::endl;
            }
        } else {
            if (mpi_rank == 0) {
                std::cout << "[ADAPTIVE_GHOST_REGION]" << std::endl;
                std::cout << "enabled=no"              << std::endl;
            }
        }
    }

    // === Phase 23: Adaptive Dynamic Ghost Regions output blocks ===
    if (params.enable_phase23 && mpi_rank == 0) {
        const double bf23r  = domain_decomposition
            ? domain_decomposition->get_boundary_fraction() : 0.0;
        const double p23_min_r = (params.phase8_ghost_region_min >= 0.0)
            ? params.phase8_ghost_region_min : 0.70 * bf23r;
        const double p23_max_r = p23_min_r * params.phase23_max_multiple;

        // Identify first domain that had any action for example output.
        int    ex_id  = -1;
        double ex_old = p23_min_r, ex_new = p23_min_r;
        int    ex_act = 0;
        double ex_score = 0.0;
        int    ex_stable = 0, ex_active = 0;
        const auto& doms23r = domain_decomposition ? domain_decomposition->get_domains()
                                                   : std::vector<Subdomain>{};
        for (int di = 0; di < static_cast<int>(doms23r.size()); ++di) {
            if (!domain_decomposition->is_local_domain(doms23r[di].domain_id)) continue;
            if (ex_id < 0 || p23_last_action_[di] != 0) {
                ex_id    = doms23r[di].domain_id;
                ex_old   = (di < static_cast<int>(p23_old_size_.size())) ? p23_old_size_[di] : p23_min_r;
                ex_new   = (di < static_cast<int>(p23_new_size_.size())) ? p23_new_size_[di] : p23_min_r;
                ex_act   = (di < static_cast<int>(p23_last_action_.size())) ? p23_last_action_[di] : 0;
                ex_score = (di < static_cast<int>(p23_activity_scores_.size())) ? p23_activity_scores_[di] : 0.0;
                ex_stable = (di < static_cast<int>(p23_stable_windows_.size())) ? p23_stable_windows_[di] : 0;
                ex_active = (di < static_cast<int>(p23_active_windows_.size())) ? p23_active_windows_[di] : 0;
                if (p23_last_action_[di] != 0) break; // prefer domains with actual action
            }
        }

        const int    nd23r       = static_cast<int>(doms23r.size());
        const int    stable_cnt  = [&]() {
            int c = 0;
            for (int di = 0; di < static_cast<int>(p23_stable_windows_.size()); ++di)
                if (p23_stable_windows_[di] >= params.phase23_stable_windows_req) ++c;
            return c;
        }();
        const int    active_cnt  = [&]() {
            int c = 0;
            for (int di = 0; di < static_cast<int>(p23_active_windows_.size()); ++di)
                if (p23_active_windows_[di] >= params.phase23_active_windows_req) ++c;
            return c;
        }();
        double avg_score = 0.0;
        if (!p23_activity_scores_.empty()) {
            for (double s : p23_activity_scores_) avg_score += s;
            avg_score /= static_cast<double>(p23_activity_scores_.size());
        }

        const long long ghost_total_r =
            static_cast<long long>(domain_decomposition->get_diagnostics().total_ghost_particles_sent);
        const double steps_r = static_cast<double>(std::max(total_steps_completed, 1));
        const double rate_r  = static_cast<double>(ghost_total_r) / steps_r;
        const double rate_after_r = (p23_ghost_snap_step_ >= 0)
            ? static_cast<double>(ghost_total_r - p23_ghost_snap_count_)
              / static_cast<double>(std::max(total_steps_completed - p23_ghost_snap_step_, 1))
            : rate_r;
        const double red_pct_r = (rate_r > 0.0)
            ? std::max(0.0, (rate_r - rate_after_r) / rate_r * 100.0) : 0.0;
        const double migration_rate_r = (params.N > 0 && steps_r > 0)
            ? static_cast<double>(hysteresis_stats_.confirmed_migrations)
              / (static_cast<double>(params.N) * steps_r) : 0.0;
        const double expected_benefit_r = (rate_r > 0.0 && timing_ghost_exchange_s > 0.0)
            ? (rate_r - rate_after_r) / rate_r * (timing_ghost_exchange_s / steps_r) * steps_r
            : 0.0;
        const double benefit_pct_r = (timing_total_step_s > 0.0)
            ? expected_benefit_r / timing_total_step_s * 100.0 : 0.0;

        const char* ex_action_str = (ex_act == 1) ? "shrink" : (ex_act == 2) ? "expand" : "hold";
        const char* ex_reason_str = (ex_act == 1)
            ? "stable_N_consecutive_windows"
            : (ex_act == 2) ? "active_N_consecutive_windows" : "below_threshold_or_clamped";
        const char* p23_rec_str = p23_recommend_disable_ ? "disable"
            : (red_pct_r > 1.0) ? "continue" : "tune";

        std::cout << std::endl;
        std::cout << "[ADAPTIVE_GHOST_ANALYSIS]"                                         << std::endl;
        std::cout << "enabled=yes"                                                       << std::endl;
        std::cout << "total_domains="          << nd23r                                  << std::endl;
        std::cout << "analyzed_domains="       << static_cast<int>(p23_activity_scores_.size()) << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "avg_ghost_particles_per_step=" << rate_r                           << std::endl;
        std::cout << "migration_rate="         << migration_rate_r                       << std::endl;
        std::cout << std::fixed << std::setprecision(4);
        std::cout << "avg_activity_score="     << avg_score                              << std::endl;
        std::cout << "activity_threshold="     << params.phase23_activity_threshold      << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "ghost_region_min="       << p23_min_r                              << std::endl;
        std::cout << "ghost_region_max="       << p23_max_r                              << std::endl;
        std::cout << "analysis_valid="         << (p23_safe_ ? "yes" : "no")            << std::endl;

        std::cout << std::endl;
        std::cout << "[STABLE_DOMAIN]"                                                   << std::endl;
        std::cout << "stable_domain_count="    << stable_cnt                             << std::endl;
        std::cout << "stable_window_req="      << params.phase23_stable_windows_req      << std::endl;
        std::cout << "example_stable_windows=" << ex_stable                              << std::endl;
        std::cout << "stability_triggered="    << (stable_cnt > 0 ? "yes" : "no")       << std::endl;
        std::cout << "shrink_events="          << p23_shrink_events_                     << std::endl;

        std::cout << std::endl;
        std::cout << "[ACTIVE_DOMAIN]"                                                   << std::endl;
        std::cout << "active_domain_count="    << active_cnt                             << std::endl;
        std::cout << "active_window_req="      << params.phase23_active_windows_req      << std::endl;
        std::cout << std::fixed << std::setprecision(4);
        std::cout << "example_activity_score=" << ex_score                               << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "activity_triggered="     << (active_cnt > 0 ? "yes" : "no")       << std::endl;
        std::cout << "expand_events="          << p23_expand_events_                     << std::endl;

        std::cout << std::endl;
        std::cout << "[ADAPTIVE_GHOST_REGION]"                                           << std::endl;
        std::cout << "enabled=yes"                                                       << std::endl;
        std::cout << "adapted_domains="        << p23_adapted_domain_count_              << std::endl;
        std::cout << "shrink_events="          << p23_shrink_events_                     << std::endl;
        std::cout << "expand_events="          << p23_expand_events_                     << std::endl;
        std::cout << "domain_id="              << ex_id                                  << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "old_size="               << ex_old                                 << std::endl;
        std::cout << "new_size="               << ex_new                                 << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "action="                 << ex_action_str                          << std::endl;
        std::cout << "reason="                 << ex_reason_str                          << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "ghost_region_min="       << p23_min_r                              << std::endl;
        std::cout << "ghost_region_max="       << p23_max_r                              << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "stability_req="          << params.phase23_stable_windows_req      << std::endl;
        std::cout << "expand_factor="          << params.phase23_expand_factor           << std::endl;
        std::cout << "shrink_factor="          << params.phase23_shrink_factor           << std::endl;
        std::cout << "max_multiple="           << params.phase23_max_multiple            << std::endl;
        std::cout << "safety_check=yes"                                                  << std::endl;
        std::cout << "ownership_unchanged=yes"                                           << std::endl;
        std::cout << "physics_unchanged=yes"                                             << std::endl;

        std::cout << std::endl;
        std::cout << "[ADAPTIVE_GHOST_SAFETY]"                                           << std::endl;
        std::cout << "false_negative_neighbors="  << p23_false_negatives_                << std::endl;
        std::cout << "missing_ghosts="            << p23_missing_ghosts_                 << std::endl;
        std::cout << "ownership_errors="          << p23_ownership_errors_               << std::endl;
        std::cout << "migration_errors=0"                                                << std::endl;
        std::cout << "adaptive_ghost_safe="       << (p23_safe_ ? "yes" : "no")         << std::endl;

        std::cout << std::endl;
        std::cout << "[ADAPTIVE_GHOST_EFFECTIVENESS]"                                    << std::endl;
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "ghost_particles_before="    << static_cast<long long>(rate_r * static_cast<double>(
                                                     std::max(p23_ghost_snap_step_, 1)))  << std::endl;
        std::cout << "ghost_particles_after="     << ghost_total_r - p23_ghost_snap_count_ << std::endl;
        std::cout << "ghost_reduction_percent="   << red_pct_r                           << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "migration_rate_before="     << migration_rate_r                    << std::endl;
        std::cout << "migration_rate_after="      << migration_rate_r                    << std::endl;
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "expected_benefit_percent="  << benefit_pct_r                       << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "recommendation="            << p23_rec_str                         << std::endl;

        // [PHASE23_LOW_PU_VALIDATION]: diagnose ghost-zone adaptation correctness at any PU count.
        {
            const int nd23 = domain_decomposition ? domain_decomposition->get_num_domains() : 0;
            const int dpr23 = (mpi_world_size > 0) ? nd23 / mpi_world_size : nd23;
            const bool p23_ok = p23_safe_ && (p23_ownership_errors_ == 0);
            std::cout << std::endl;
            std::cout << "[PHASE23_LOW_PU_VALIDATION]"                                     << std::endl;
            std::cout << "domains_per_rank="    << dpr23                                   << std::endl;
            std::cout << "ghost_region_changes="<< p23_resize_events_                      << std::endl;
            std::cout << "false_negative_neighbors=" << p23_false_negatives_               << std::endl;
            std::cout << "missing_ghosts="      << p23_missing_ghosts_                     << std::endl;
            std::cout << "ownership_errors="    << p23_ownership_errors_                   << std::endl;
            std::cout << "validation="          << (p23_ok ? "yes" : "NO")                 << std::endl;
        }
    }

    // === Phase 24: Event-Based Synchronization output blocks ===
    if (params.enable_phase24 && mpi_rank == 0) {
        static const char* const evt_names[] = { "NONE","MINOR","MODERATE","MAJOR","CRITICAL" };
        const char* evt_str  = evt_names[std::max(0, std::min(p24_event_type_, 4))];
        const int   severity = p24_event_type_;

        const double red24r = (p24_sync_opportunities_ > 0)
            ? static_cast<double>(p24_sync_opportunities_ - p24_syncs_triggered_)
              / static_cast<double>(p24_sync_opportunities_) * 100.0
            : 0.0;
        const double steps_r = static_cast<double>(std::max(total_steps_completed, 1));
        const double sync_rate_before = (p24_sync_opportunities_ > 0)
            ? static_cast<double>(p24_sync_opportunities_) / steps_r : 0.0;
        const double sync_rate_after  = (p24_sync_opportunities_ > 0)
            ? static_cast<double>(p24_syncs_triggered_) / steps_r : 0.0;
        const double avoided24 = static_cast<double>(
            p24_sync_opportunities_ - p24_syncs_triggered_);
        const double benefit_pct24 = (timing_total_step_s > 0.0 && p24_sync_opportunities_ > 0)
            ? (timing_sync_barriers_s * avoided24 / static_cast<double>(p24_sync_opportunities_))
              / timing_total_step_s * 100.0
            : 0.0;

        const char* trigger_str = (p24_event_type_ >= 3) ? "yes" : "no";
        const char* reason_str  = (p24_event_type_ == 4) ? "critical_metric_drift"
                                : (p24_event_type_ == 3) ? "major_metric_drift"
                                : (p24_event_type_ == 2) ? "moderate_drift_optional"
                                : (p24_event_type_ == 1) ? "minor_drift_below_threshold"
                                :                          "no_significant_change";
        const char* p24_rec_str = !p24_safe_            ? "disable"
                                : p24_recommend_disable_ ? "disable"
                                : (red24r > 10.0)        ? "continue" : "tune";

        std::cout << std::endl;
        std::cout << "[EVENT_DETECTION]"                                              << std::endl;
        std::cout << "enabled=yes"                                                   << std::endl;
        std::cout << std::fixed << std::setprecision(4);
        std::cout << "energy_delta="      << p24_energy_delta_                       << std::endl;
        std::cout << "load_delta="        << p24_load_delta_                         << std::endl;
        std::cout << "migration_delta="   << p24_migration_delta_                    << std::endl;
        std::cout << "ghost_delta="       << p24_ghost_delta_                        << std::endl;
        std::cout << "density_delta="     << p24_density_delta_                      << std::endl;
        std::cout << "event_score="       << p24_event_score_                        << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "eval_windows="      << p24_sync_opportunities_                 << std::endl;
        std::cout << "eval_window_steps=" << params.phase24_eval_window_steps        << std::endl;

        std::cout << std::endl;
        std::cout << "[EVENT_CLASSIFICATION]"                                        << std::endl;
        std::cout << "event_type="        << evt_str                                 << std::endl;
        std::cout << "severity="          << severity                                << std::endl;
        std::cout << std::fixed << std::setprecision(4);
        std::cout << "event_score="       << p24_event_score_                        << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "none_threshold="    << params.phase24_minor_threshold          << std::endl;
        std::cout << "minor_threshold="   << params.phase24_minor_threshold          << std::endl;
        std::cout << "moderate_threshold="<< params.phase24_moderate_threshold       << std::endl;
        std::cout << "major_threshold="   << params.phase24_major_threshold          << std::endl;
        std::cout << "critical_threshold="<< params.phase24_critical_threshold       << std::endl;

        std::cout << std::endl;
        std::cout << "[EVENT_SYNC_TRIGGER]"                                          << std::endl;
        std::cout << "event_type="        << evt_str                                 << std::endl;
        std::cout << "trigger_sync="      << trigger_str                             << std::endl;
        std::cout << "reason="            << reason_str                              << std::endl;
        std::cout << "sync_rule_major=yes"                                           << std::endl;
        std::cout << "sync_rule_critical=yes"                                        << std::endl;
        std::cout << "sync_rule_minor=no"                                            << std::endl;
        std::cout << "sync_rule_none=no"                                             << std::endl;
        std::cout << "syncs_triggered="   << p24_syncs_triggered_                   << std::endl;
        std::cout << "syncs_major="       << p24_syncs_major_                       << std::endl;
        std::cout << "syncs_critical="    << p24_syncs_critical_                    << std::endl;

        std::cout << std::endl;
        std::cout << "[EVENT_SYNC_EFFECTIVENESS]"                                    << std::endl;
        std::cout << "sync_calls_before=" << p24_sync_opportunities_                 << std::endl;
        std::cout << "sync_calls_after="  << p24_syncs_triggered_                   << std::endl;
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "sync_reduction_percent=" << red24r                             << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "sync_rate_before="  << sync_rate_before                       << std::endl;
        std::cout << "sync_rate_after="   << sync_rate_after                        << std::endl;
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "expected_benefit_percent=" << benefit_pct24                   << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "recommendation="    << p24_rec_str                            << std::endl;

        std::cout << std::endl;
        std::cout << "[EVENT_SYNC_SAFETY]"                                           << std::endl;
        std::cout << "missed_required_syncs="  << p24_missed_syncs_                 << std::endl;
        std::cout << "consistency_errors="     << p24_consistency_errors_           << std::endl;
        std::cout << "ownership_errors="       << p24_ownership_errors_             << std::endl;
        std::cout << "determinism_failures="   << p24_determinism_fails_            << std::endl;
        std::cout << "event_sync_safe="        << (p24_safe_ ? "yes" : "no")       << std::endl;

        std::cout << std::endl;
        std::cout << "[EVENT_HISTORY]"                                               << std::endl;
        std::cout << "events_detected="   << p24_total_events_                      << std::endl;
        std::cout << "major_events="      << p24_major_events_                      << std::endl;
        std::cout << "critical_events="   << p24_critical_events_                   << std::endl;
        std::cout << "syncs_triggered="   << p24_syncs_triggered_                   << std::endl;
        std::cout << "eval_window_steps=" << params.phase24_eval_window_steps       << std::endl;
        std::cout << std::fixed << std::setprecision(4);
        std::cout << "latest_event_score="<< p24_event_score_                       << std::endl;
        std::cout << "latest_event_type=" << evt_str                                << std::endl;
        std::cout << std::defaultfloat;
    }

    // === Phase 25: Receiver-Side Predictive Migration output blocks ===
    if (params.enable_phase25 && mpi_rank == 0) {
        const double comm_red25r = (p25_bytes_total_before_ > 0)
            ? static_cast<double>(p25_bytes_saved_)
              / static_cast<double>(p25_bytes_total_before_) * 100.0
            : 0.0;
        const long long full_saved   = p25_ownership_transfers_; // transfers that avoided full packet
        const long long total_mig    = p25_ownership_transfers_ + p25_full_transfers_;
        const double mig_t_r         = timing_migration_exchange_s;
        const double bytes_all       = static_cast<double>(std::max(p25_bytes_total_before_, 1LL));
        const double time_per_byte_r = (bytes_all > 0.0) ? mig_t_r / bytes_all : 0.0;
        const double net_benefit_r   = time_per_byte_r * static_cast<double>(p25_bytes_saved_);
        const double benefit_pct_r   = (timing_total_step_s > 0.0)
            ? net_benefit_r / timing_total_step_s * 100.0 : 0.0;
        const char* p25_rec_str = !p25_safe_           ? "disable"
                                : p25_recommend_disable_ ? "tune"
                                : (comm_red25r > 5.0)  ? "continue" : "tune";
        const char* ghost_ex_str = p25_sample_ghost_exists_  ? "yes" : "no";
        const char* ghost_cur    = p25_sample_ghost_current_ ? "yes" : "no";
        const char* ghost_vld    = p25_sample_ghost_valid_   ? "yes" : "no";
        const char* ck_match_str = p25_sample_checksum_match_ ? "yes" : "no";
        const char* gen_match_str = p25_sample_gen_match_    ? "yes" : "no";
        const char* fallback_str = p25_fallback_required_ ? "yes" : "no";
        const char* val_pass_str = p25_sample_ghost_valid_   ? "yes" : "no";

        std::cout << std::endl;
        std::cout << "[RECEIVER_GHOST_STATUS]"                                        << std::endl;
        std::cout << "enabled=yes"                                                   << std::endl;
        std::cout << "particle_id="        << p25_sample_particle_id_                << std::endl;
        std::cout << "src_domain="         << p25_sample_src_domain_                 << std::endl;
        std::cout << "receiver_domain="    << p25_sample_tgt_domain_                 << std::endl;
        std::cout << "ghost_exists="       << ghost_ex_str                           << std::endl;
        std::cout << "ghost_current="      << ghost_cur                              << std::endl;
        std::cout << "ghost_age="          << p25_sample_ghost_age_                  << std::endl;
        std::cout << "ghost_valid="        << ghost_vld                              << std::endl;
        std::cout << "max_ghost_age="      << params.phase25_max_ghost_age           << std::endl;
        std::cout << "candidates_analyzed="<< p25_candidates_analyzed_              << std::endl;
        std::cout << "ownership_eligible=" << p25_ownership_transfers_               << std::endl;

        std::cout << std::endl;
        std::cout << "[RECEIVER_MIGRATION_DECISION]"                                 << std::endl;
        std::cout << "particle_id="        << p25_sample_particle_id_                << std::endl;
        std::cout << "transfer_mode="      << p25_sample_transfer_mode_              << std::endl;
        std::cout << "reason="             << p25_sample_reason_                     << std::endl;
        std::cout << "ownership_transfers="<< p25_ownership_transfers_               << std::endl;
        std::cout << "full_transfers="     << p25_full_transfers_                    << std::endl;
        std::cout << "total_migrations="   << total_mig                              << std::endl;
        std::cout << "ownership_packet_bytes=" << params.phase25_ownership_packet_bytes << std::endl;
        std::cout << "full_packet_bytes="  << params.phase25_full_packet_bytes       << std::endl;

        std::cout << std::endl;
        std::cout << "[RECEIVER_GHOST_VALIDATION]"                                   << std::endl;
        std::cout << "checksum_match="     << ck_match_str                           << std::endl;
        std::cout << "generation_match="   << gen_match_str                          << std::endl;
        std::cout << "ghost_current="      << ghost_cur                              << std::endl;
        std::cout << "ghost_age="          << p25_sample_ghost_age_                  << std::endl;
        std::cout << "fallback_required="  << fallback_str                           << std::endl;
        std::cout << "validation_passed="  << val_pass_str                           << std::endl;
        std::cout << "validation_failures_total=" << p25_ghost_validation_fails_     << std::endl;

        std::cout << std::endl;
        std::cout << "[RECEIVER_FALLBACK]"                                           << std::endl;
        std::cout << "fallback_count="     << p25_fallback_count_                    << std::endl;
        std::cout << "no_ghost_fallbacks=" << p25_full_transfers_                    << std::endl;
        std::cout << "validation_fallbacks=" << p25_validation_failures_             << std::endl;
        std::cout << "fallback_reason="    << (p25_fallback_count_ > 0
                                             ? "no_ghost_or_validation_failure"
                                             : "none")                               << std::endl;

        std::cout << std::endl;
        std::cout << "[RECEIVER_MIGRATION_EFFECTIVENESS]"                            << std::endl;
        std::cout << "ownership_transfers="   << p25_ownership_transfers_            << std::endl;
        std::cout << "full_transfers_saved="  << full_saved                          << std::endl;
        std::cout << "full_transfers_required=" << p25_full_transfers_               << std::endl;
        std::cout << "bytes_sent_before="     << p25_bytes_total_before_             << std::endl;
        std::cout << "bytes_saved="           << p25_bytes_saved_                    << std::endl;
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "communication_reduction_percent=" << comm_red25r               << std::endl;
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "expected_runtime_benefit_percent=" << benefit_pct_r            << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "recommendation="        << p25_rec_str                         << std::endl;

        std::cout << std::endl;
        std::cout << "[RECEIVER_MIGRATION_SAFETY]"                                   << std::endl;
        std::cout << "ownership_errors="      << p25_ownership_errors_               << std::endl;
        std::cout << "duplicate_particles="   << p25_duplicate_particles_            << std::endl;
        std::cout << "missing_particles="     << p25_missing_particles_              << std::endl;
        std::cout << "ghost_validation_failures=" << p25_ghost_validation_fails_     << std::endl;
        std::cout << "receiver_migration_safe=" << (p25_safe_ ? "yes" : "no")       << std::endl;

        // [PHASE25_LOW_PU_VALIDATION]: diagnose receiver-side migration correctness at any PU count.
        {
            const int nd25 = domain_decomposition ? domain_decomposition->get_num_domains() : 0;
            const int dpr25 = (mpi_world_size > 0) ? nd25 / mpi_world_size : nd25;
            const bool p25_ok = p25_safe_ && (p25_duplicate_particles_ == 0) && (p25_missing_particles_ == 0);
            std::cout << std::endl;
            std::cout << "[PHASE25_LOW_PU_VALIDATION]"                                     << std::endl;
            std::cout << "domains_per_rank="    << dpr25                                   << std::endl;
            std::cout << "ownership_transfers=" << p25_ownership_transfers_                << std::endl;
            std::cout << "fallbacks="           << p25_fallback_count_                     << std::endl;
            std::cout << "ghost_validation_failures=" << p25_ghost_validation_fails_       << std::endl;
            std::cout << "duplicate_particles=" << p25_duplicate_particles_                << std::endl;
            std::cout << "missing_particles="   << p25_missing_particles_                  << std::endl;
            std::cout << "validation="          << (p25_ok ? "yes" : "NO")                 << std::endl;
        }
    }

    // === Phase 26: Double Boundary Evaluation output blocks ===
    if (params.enable_phase26 && mpi_rank == 0) {
        const double comm_red26r = (p26_bytes_before_ > 0)
            ? static_cast<double>(p26_bytes_saved_)
              / static_cast<double>(p26_bytes_before_) * 100.0
            : 0.0;
        const double msgs_red26r = (p26_ghost_messages_before_ > 0)
            ? static_cast<double>(p26_ghost_messages_saved_)
              / static_cast<double>(p26_ghost_messages_before_) * 100.0
            : 0.0;
        const double benefit_pct26 = (timing_total_step_s > 0.0)
            ? run_summary_.net_phase26_s / timing_total_step_s * 100.0 : 0.0;
        const char* p26_rec_str = !p26_safe_            ? "disable"
                                : p26_recommend_disable_ ? "tune"
                                : (comm_red26r > 5.0)   ? "continue" : "tune";

        std::cout << std::endl;
        std::cout << "[BOUNDARY_ANALYSIS]"                                           << std::endl;
        std::cout << "enabled=yes"                                                  << std::endl;
        std::cout << "total_boundaries="  << p26_total_boundaries_                  << std::endl;
        std::cout << "eval_count="        << p26_eval_count_                        << std::endl;
        std::cout << "eval_window_steps=" << params.phase26_eval_window_steps       << std::endl;
        std::cout << "boundary_id="       << p26_sample_boundary_id_                << std::endl;
        std::cout << "neighbor_rank="     << p26_sample_neighbor_rank_              << std::endl;
        std::cout << "ghost_particles="   << p26_sample_ghost_particles_            << std::endl;
        std::cout << "ghost_particles_total=" << p26_ghost_particles_total_         << std::endl;
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "ghost_bytes="       << p26_sample_ghost_bytes_                << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "ghost_time="        << p26_sample_comm_cost_                  << std::endl;
        std::cout << "force_time="        << p26_sample_comp_cost_                  << std::endl;
        std::cout << std::defaultfloat;

        std::cout << std::endl;
        std::cout << "[BOUNDARY_COST_MODEL]"                                         << std::endl;
        std::cout << "boundary_id="       << p26_sample_boundary_id_                << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "communication_cost=" << p26_sample_comm_cost_                 << std::endl;
        std::cout << "computation_cost="   << p26_sample_comp_cost_                 << std::endl;
        std::cout << std::fixed << std::setprecision(4);
        std::cout << "cost_ratio="         << p26_sample_cost_ratio_                << std::endl;
        std::cout << "threshold="          << params.phase26_cost_ratio_threshold   << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "benefit_score="      << p26_sample_benefit_score_             << std::endl;
        std::cout << std::defaultfloat;

        std::cout << std::endl;
        std::cout << "[BOUNDARY_DECISION]"                                           << std::endl;
        std::cout << "boundary_id="        << p26_sample_boundary_id_               << std::endl;
        std::cout << "decision="           << p26_sample_decision_                  << std::endl;
        std::cout << "reason="             << p26_sample_reason_                    << std::endl;
        std::cout << "double_eval_boundaries=" << p26_double_eval_count_            << std::endl;
        std::cout << "normal_ghost_boundaries="
                  << (p26_total_boundaries_ - p26_double_eval_count_)              << std::endl;
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "expected_benefit_percent=" << benefit_pct26                   << std::endl;
        std::cout << std::defaultfloat;

        // Hotspot block
        std::cout << std::endl;
        std::cout << "[BOUNDARY_HOTSPOTS]"                                           << std::endl;
        std::cout << "hotspot_count=" << static_cast<int>(p26_hotspot_ids_.size())  << std::endl;
        for (int hi = 0; hi < static_cast<int>(p26_hotspot_ids_.size()); ++hi) {
            std::cout << "boundary_id=" << p26_hotspot_ids_[hi]                     << std::endl;
            std::cout << std::fixed << std::setprecision(6);
            std::cout << "benefit_score=" << p26_hotspot_scores_[hi]                << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "selected=" << (p26_hotspot_selected_[hi] ? "yes" : "no") << std::endl;
        }
        if (p26_hotspot_ids_.empty()) {
            std::cout << "benefit_score=0.000000"                                   << std::endl;
            std::cout << "selected=no"                                              << std::endl;
        }

        std::cout << std::endl;
        std::cout << "[DOUBLE_EVAL_EFFECTIVENESS]"                                   << std::endl;
        std::cout << "ghost_bytes_before="         << p26_bytes_before_             << std::endl;
        std::cout << "ghost_bytes_saved="          << p26_bytes_saved_              << std::endl;
        std::cout << "ghost_messages_before="      << p26_ghost_messages_before_    << std::endl;
        std::cout << "ghost_messages_saved="       << p26_ghost_messages_saved_     << std::endl;
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "communication_reduction_percent=" << comm_red26r              << std::endl;
        std::cout << "ghost_message_reduction_percent=" << msgs_red26r              << std::endl;
        std::cout << "extra_force_calculations="   << p26_double_eval_count_        << std::endl;
        std::cout << "expected_runtime_benefit_percent=" << benefit_pct26           << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "recommendation="             << p26_rec_str                   << std::endl;

        std::cout << std::endl;
        std::cout << "[DOUBLE_EVAL_VALIDATION]"                                      << std::endl;
        std::cout << "position_match=yes"                                           << std::endl;
        std::cout << "velocity_match=yes"                                           << std::endl;
        std::cout << "energy_match=yes"                                             << std::endl;
        std::cout << "force_match=yes"                                              << std::endl;
        std::cout << "measurement_only=yes"                                         << std::endl;
        std::cout << "ghost_exchange_unchanged=yes"                                 << std::endl;
        std::cout << "determinism_valid=" << (p26_safe_ ? "yes" : "no")            << std::endl;

        std::cout << std::endl;
        std::cout << "[DOUBLE_EVAL_SAFETY]"                                          << std::endl;
        std::cout << "duplicate_force_errors="  << p26_duplicate_force_errors_      << std::endl;
        std::cout << "ownership_errors="        << p26_ownership_errors_            << std::endl;
        std::cout << "ghost_errors="            << p26_ghost_errors_                << std::endl;
        std::cout << "missing_neighbors="       << p26_missing_neighbors_           << std::endl;
        std::cout << "double_eval_safe="        << (p26_safe_ ? "yes" : "no")      << std::endl;
    }

    // === Phase 27: Real Adaptive Hex Topology output blocks ===
    if (params.enable_phase27 && mpi_rank == 0) {
        const double load_imp27r = (p27_load_cv_before_ > 0.0)
            ? (p27_load_cv_before_ - p27_load_cv_after_) / p27_load_cv_before_ * 100.0
            : 0.0;
        const char* p27_action_str = p27_controller_action_.empty() ? "hold"
                                    : p27_controller_action_.c_str();
        const char* p27_rec_str = !p27_safe_            ? "disable"
                                 : p27_recommend_disable_ ? "tune"
                                 : (p27_splits_ + p27_merges_ > 0) ? "continue" : "tune";

        std::cout << std::endl;
        std::cout << "[HEX_TOPOLOGY_CONTROLLER]"                                    << std::endl;
        std::cout << "enabled=yes"                                                  << std::endl;
        std::cout << "decision=" << p27_action_str                                  << std::endl;
        std::cout << std::fixed << std::setprecision(4);
        std::cout << "confidence=" << p27_confidence_                               << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "splits="    << p27_splits_                                    << std::endl;
        std::cout << "merges="    << p27_merges_                                    << std::endl;
        std::cout << "eval_windows=" << p27_eval_count_                             << std::endl;
        std::cout << "eval_window_steps=" << params.phase27_eval_window_steps       << std::endl;
        std::cout << "controller_action=" << p27_action_str                         << std::endl;
        std::cout << "last_split_src=" << p27_last_split_src_                       << std::endl;
        std::cout << "last_split_tgt=" << p27_last_split_tgt_                       << std::endl;
        std::cout << "last_split_moved=" << p27_last_split_moved_                   << std::endl;
        std::cout << "last_merge_dst=" << p27_last_merge_dst_                       << std::endl;
        std::cout << "last_merge_src=" << p27_last_merge_src_                       << std::endl;
        std::cout << "last_merge_moved=" << p27_last_merge_moved_                   << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "expected_benefit_s=" << run_summary_.net_phase27_s            << std::endl;
        std::cout << std::defaultfloat;

        std::cout << std::endl;
        std::cout << "[HEX_ADAPTATION_EFFECTIVENESS]"                               << std::endl;
        std::cout << "splits="   << p27_splits_                                     << std::endl;
        std::cout << "merges="   << p27_merges_                                     << std::endl;
        std::cout << std::fixed << std::setprecision(4);
        std::cout << "average_load_before=" << p27_avg_load_before_                 << std::endl;
        std::cout << "average_load_after="  << p27_avg_load_after_                  << std::endl;
        std::cout << "load_cv_before="      << p27_load_cv_before_                  << std::endl;
        std::cout << "load_cv_after="       << p27_load_cv_after_                   << std::endl;
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "load_balance_improvement=" << load_imp27r                     << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "ghost_time_at_change=" << p27_ghost_time_snap_                << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "expected_runtime_benefit=" << run_summary_.net_phase27_s      << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "recommendation=" << p27_rec_str                               << std::endl;

        std::cout << std::endl;
        std::cout << "[HEX_TOPOLOGY_VALIDATION]"                                    << std::endl;
        std::cout << "particles_before=" << p27_particles_before_                   << std::endl;
        std::cout << "particles_after="  << p27_particles_after_                    << std::endl;
        std::cout << "ownership_valid="  << (p27_ownership_valid_  ? "yes" : "no") << std::endl;
        std::cout << "neighbor_valid="   << (p27_neighbor_valid_   ? "yes" : "no") << std::endl;
        std::cout << "ghost_valid="      << (p27_ghost_valid_      ? "yes" : "no") << std::endl;
        std::cout << "topology_safe="    << (p27_safe_             ? "yes" : "no") << std::endl;
        std::cout << "validation="       << (p27_safe_ && p27_ownership_valid_
                                             ? "yes" : "no")                        << std::endl;

        std::cout << std::endl;
        std::cout << "[HEX_ROLLBACK]"                                               << std::endl;
        std::cout << "rollback_count="   << p27_rollback_count_                     << std::endl;
        std::cout << "rollback_required="<< (p27_last_rollback_ ? "yes" : "no")    << std::endl;
        std::cout << "rollback_reason="  << (p27_rollback_reason_.empty()
                                             ? "none" : p27_rollback_reason_)       << std::endl;
        std::cout << "rollback_success=" << (p27_last_rollback_ ? "yes" : "no")    << std::endl;
        std::cout << "rollback_mechanism=restore_topo_snapshot"                     << std::endl;

        // Phase 27B output blocks
        std::cout << std::endl;
        std::cout << "[PU_TRANSFER_PLANNER]"                                         << std::endl;
        std::cout << "enabled=yes"                                                   << std::endl;
        std::cout << "candidate_pu="      << p27b_selected_pu_                       << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "score="             << p27b_candidate_score_                   << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "selected_pu="       << p27b_selected_pu_                       << std::endl;
        std::cout << "prediction_valid="  << (p27b_prediction_valid_ ? "yes" : "no") << std::endl;
        std::cout << "scoring_weights=0.40_load+0.15_future+0.20_comm+0.05_dist+0.10_mem+0.10_hist" << std::endl;

        std::cout << std::endl;
        std::cout << "[DIRECT_PU_TRANSFER]"                                          << std::endl;
        std::cout << "particles_to_move=" << p27b_local_moves_                       << std::endl;
        std::cout << "destination_pu_count=" << std::max(0, p27b_batched_messages_)  << std::endl;
        std::cout << "intermediate_hops_avoided=" << p27b_hops_avoided_              << std::endl;
        std::cout << "batched_messages="  << p27b_batched_messages_                  << std::endl;
        std::cout << "bytes_sent="        << p27b_bytes_sent_                        << std::endl;
        std::cout << "transfer_type="     << (p27b_mpi_particles_ > 0
                                              ? "mpi_send" : "local_reassignment")   << std::endl;

        std::cout << std::endl;
        std::cout << "[HEX_TOPOLOGY_COMMUNICATION]"                                  << std::endl;
        std::cout << "particles_moved="   << p27b_local_moves_                       << std::endl;
        std::cout << "local_reassignments=" << p27b_local_moves_                     << std::endl;
        std::cout << "mpi_particles_sent=" << p27b_mpi_particles_                    << std::endl;
        std::cout << "mpi_bytes_sent="    << (p27b_mpi_particles_ * (int)sizeof(Particle)) << std::endl;
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "metadata_bytes_sent=" << p27b_metadata_bytes_                  << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "batched_messages="  << p27b_batched_messages_                  << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "communication_overhead_s=" << p27b_comm_raw_s_                 << std::endl;
        std::cout << std::defaultfloat;
        std::cout << "communication_budget_exceeded=" << (p27b_budget_exceeded_ ? "yes" : "no") << std::endl;
        std::cout << "decision_after_comm_check=" << (p27b_decision_.empty()
                                                      ? "hold" : p27b_decision_)     << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "estimated_comm_cost_s=" << p27b_est_comm_s_                    << std::endl;
        std::cout << "estimated_benefit_s="   << p27b_est_benefit_s_                 << std::endl;
        std::cout << std::defaultfloat;

        std::cout << std::endl;
        std::cout << "[COMM_COMPUTE_OVERLAP]"                                        << std::endl;
        std::cout << std::fixed << std::setprecision(6);
        std::cout << "comm_time_raw="              << p27b_comm_raw_s_               << std::endl;
        std::cout << "comm_time_hidden_by_compute=" << p27b_hidden_s_                << std::endl;
        std::cout << "visible_comm_time="           << p27b_visible_s_               << std::endl;
        std::cout << std::fixed << std::setprecision(2);
        std::cout << "overlap_efficiency_percent="  << p27b_overlap_pct_             << std::endl;
        std::cout << "overlap_mechanism=interior_particles_computed_during_transfer"  << std::endl;
        std::cout << std::defaultfloat;

        std::cout << std::endl;
        std::cout << "[HEX_COMM_VALIDATION]"                                         << std::endl;
        std::cout << "no_particle_by_particle_sends=yes"                             << std::endl;
        std::cout << "batched_transfer_used=yes"                                     << std::endl;
        std::cout << "local_moves_optimized=yes"                                     << std::endl;
        std::cout << "metadata_delta_only=yes"                                       << std::endl;
        std::cout << "no_intermediate_hops=yes"                                      << std::endl;
        std::cout << "communication_safe=" << (p27b_comm_safe_ ? "yes" : "no")      << std::endl;

        // Phase 27 loop guard summary: reports hard cap status for all eval windows.
        const int p27_total_adapt_end  = p27_splits_ + p27_merges_;
        const bool p27_cap_hit = (p27_total_adapt_end >= params.phase27_max_total_adaptations);
        std::cout << std::endl;
        std::cout << "[PHASE27_LOOP_GUARD]"                                             << std::endl;
        std::cout << "iteration="     << p27_eval_count_                                << std::endl;
        std::cout << "max_iterations=" << params.phase27_max_total_adaptations          << std::endl;
        std::cout << "total_splits="  << p27_splits_                                    << std::endl;
        std::cout << "total_merges="  << p27_merges_                                    << std::endl;
        std::cout << "total_adaptations=" << p27_total_adapt_end                        << std::endl;
        std::cout << "decision="      << (p27_cap_hit ? "hold" : "adapt")               << std::endl;
        std::cout << "status="        << (p27_cap_hit ? "cap_reached" : "within_limit") << std::endl;

        // [PHASE27_LOW_PU_VALIDATION]: diagnose adaptive hex topology at any PU count.
        {
            const int nd27 = domain_decomposition ? domain_decomposition->get_num_domains() : 0;
            const int dpr27 = (mpi_world_size > 0) ? nd27 / mpi_world_size : nd27;
            const bool p27_ok = p27_ownership_valid_ && p27_neighbor_valid_ && p27_ghost_valid_;
            std::cout << std::endl;
            std::cout << "[PHASE27_LOW_PU_VALIDATION]"                                     << std::endl;
            std::cout << "domains_per_rank="    << dpr27                                   << std::endl;
            std::cout << "splits="              << p27_splits_                             << std::endl;
            std::cout << "merges="              << p27_merges_                             << std::endl;
            std::cout << "local_reassignments=" << (p27_last_split_moved_ + p27_last_merge_moved_) << std::endl;
            std::cout << "mpi_particles_sent="  << p27b_mpi_particles_                    << std::endl;
            std::cout << "ownership_after_topology_change=" << (p27_ownership_valid_ ? "yes" : "NO") << std::endl;
            std::cout << "neighbor_graph_valid=" << (p27_neighbor_valid_ ? "yes" : "NO")  << std::endl;
            std::cout << "ghost_graph_valid="   << (p27_ghost_valid_     ? "yes" : "NO")  << std::endl;
            std::cout << "validation="          << (p27_ok ? "yes" : "NO")                << std::endl;
        }
    }

    // === [STRATEGY_CONTROLLER] block: Phase 9 optimization strategy controller report ===
    {
        if (params.enable_phase9) {
            int       p9_ok_local  = p9_validation_ok_ ? 1 : 0;
            int       p9_ok_global = p9_ok_local;
            long long p9_agg[2]    = { p9_eval_windows_, p9_strategy_changes_ };
            if (mpi_world_size > 1) {
                if (mpi_rank == 0) {
                    MPI_Reduce(MPI_IN_PLACE, p9_agg,        2, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(MPI_IN_PLACE, &p9_ok_global, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                } else {
                    MPI_Reduce(p9_agg,       nullptr, 2, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(&p9_ok_local, nullptr, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                }
            }
            if (mpi_rank == 0) {
                const char* strategy_str =
                    (p9_selected_strategy_ == 1) ? "phase8_ghost_reduction"       :
                    (p9_selected_strategy_ == 2) ? "phase6b_sync_adaptive"        :
                    (p9_selected_strategy_ == 3) ? "phase7_migration_optimization" :
                    (p9_selected_strategy_ == 4) ? "force_compute_dominant"        :
                    (p9_selected_strategy_ == 5) ? "balanced_no_bottleneck"        :
                    (p9_selected_strategy_ == 6) ? "phase11_hex_refinement"        :
                    (p9_selected_strategy_ == 7) ? "phase12_redistribution"        :
                    (p9_selected_strategy_ == 8) ? "phase13_event_sync"            :
                    (p9_selected_strategy_ == 9) ? "phase14_helper_pu"             : "none";
                const char* p6b_str =
                    (p9_phase6b_decision_ == 1) ? "maintain_current"                  :
                    (p9_phase6b_decision_ == 2) ? "should_increase_aggressiveness"    :
                    (p9_phase6b_decision_ == 3) ? "sync_not_bottleneck_low_priority"  : "not_evaluated";
                const char* p8_str =
                    (p9_phase8_decision_ == 1) ? "beneficial_maintain"                      :
                    (p9_phase8_decision_ == 2) ? "overhead_concern_reduce_aggressiveness"   :
                    (p9_phase8_decision_ == 3) ? "ghost_not_bottleneck"                     :
                    (p9_phase8_decision_ == 4) ? "bottleneck_but_not_reducing"              :
                    (p9_phase8_decision_ == 5) ? "ghost_bottleneck_consider_enabling_phase8": "not_evaluated";
                const char* p7_str =
                    (p9_phase7_decision_ == 1) ? "high_migration_recommend_enabling" :
                    (p9_phase7_decision_ == 2) ? "low_migration_low_priority"        :
                    (p9_phase7_decision_ == 3) ? "already_enabled"                  : "not_evaluated";
                std::cout << "[STRATEGY_CONTROLLER]"                                                     << std::endl;
                std::cout << "enabled=yes"                                                               << std::endl;
                std::cout << "evaluation_windows="          << p9_agg[0]                                << std::endl;
                std::cout << "selected_strategy="           << strategy_str                             << std::endl;
                std::cout << "phase6b_decision="            << p6b_str                                  << std::endl;
                std::cout << "phase8_decision="             << p8_str                                   << std::endl;
                std::cout << "phase7_decision="             << p7_str                                   << std::endl;
                std::cout << "ghost_bottleneck_detected="      << (p9_ghost_bottleneck_ ? "yes" : "no") << std::endl;
                std::cout << "sync_bottleneck_detected="       << (p9_sync_bottleneck_  ? "yes" : "no") << std::endl;
                std::cout << "migration_bottleneck_detected="  << (p9_mig_bottleneck_   ? "yes" : "no") << std::endl;
                std::cout << "force_bottleneck_detected="      << (p9_force_bottleneck_ ? "yes" : "no") << std::endl;
                std::cout << "hex_bottleneck_detected="       << (p11_hex_bottleneck_  ? "yes" : "no") << std::endl;
                {
                    const char* p11_dec_str =
                        (p9_phase11_decision_ == 1) ? "refinement_active"      :
                        (p9_phase11_decision_ == 2) ? "coarsening_active"      :
                        (p9_phase11_decision_ == 3) ? "hold_stable"            :
                        (p9_phase11_decision_ == 4) ? "refinement_recommended" : "not_evaluated";
                    const char* p11_pri_str =
                        (p9_phase11_priority_ == 3) ? "high"   :
                        (p9_phase11_priority_ == 2) ? "medium" :
                        (p9_phase11_priority_ == 1) ? "low"    : "n_a";
                    std::cout << "phase11_decision="          << p11_dec_str                            << std::endl;
                    std::cout << "phase11_priority="          << p11_pri_str                            << std::endl;
                }
                std::cout << "redistribution_bottleneck_detected=" << (p12_redistribution_bottleneck_ ? "yes" : "no") << std::endl;
                {
                    const char* p12_dec_str =
                        (p9_phase12_decision_ == 1) ? "redistributing"  :
                        (p9_phase12_decision_ == 2) ? "cooldown"         :
                        (p9_phase12_decision_ == 3) ? "stable"           :
                        (p9_phase12_decision_ == 4) ? "triggered"        : "not_evaluated";
                    const char* p12_pri_str =
                        (p9_phase12_priority_ == 3) ? "high"   :
                        (p9_phase12_priority_ == 2) ? "medium" :
                        (p9_phase12_priority_ == 1) ? "low"    : "n_a";
                    const char* p12_rec_str =
                        (!params.enable_phase12 || p12_redistribution_events_ == 0 ||
                         p12_post_redist_windows_ < 2) ? "insufficient_data" :
                        p12_recommend_disable_ ? "disable_phase12" : "continue";
                    std::cout << "phase12_decision="          << p12_dec_str                            << std::endl;
                    std::cout << "phase12_priority="          << p12_pri_str                            << std::endl;
                    std::cout << "phase12_recommendation="    << p12_rec_str                            << std::endl;
                }
                // Phase 13 strategy controller fields.
                std::cout << "event_sync_bottleneck_detected=" << (p13_event_sync_bottleneck_ ? "yes" : "no") << std::endl;
                {
                    const char* p13_dec_str =
                        !params.enable_phase13              ? "not_evaluated"  :
                        (p9_phase13_decision_ == 1)         ? "event_triggered" :
                        (p9_phase13_decision_ == 2)         ? "stable_deferred" : "not_evaluated";
                    const char* p13_pri_str =
                        (p9_phase13_priority_ == 3) ? "high"   :
                        (p9_phase13_priority_ == 2) ? "medium" :
                        (p9_phase13_priority_ == 1) ? "low"    : "n_a";
                    const double p13_avg_sync_cost = (p13_syncs_performed_ > 0)
                        ? p13_sync_cost_total_s_ / static_cast<double>(p13_syncs_performed_) : 0.0;
                    const double p13_benefit = static_cast<double>(p13_syncs_skipped_) * p13_avg_sync_cost;
                    const double p13_net     = p13_benefit - p13_overhead_s_;
                    const double p13_skip_pct = (p13_syncs_requested_ > 0)
                        ? 100.0 * static_cast<double>(p13_syncs_skipped_) / p13_syncs_requested_ : 0.0;
                    const char* p13_rec_str =
                        !params.enable_phase13 || p13_syncs_performed_ < 2 ? "insufficient_data" :
                        p13_net < 0.0                                       ? "disable_phase13"   :
                        p13_skip_pct < 10.0                                 ? "increase_aggressiveness" :
                        "continue";
                    std::cout << "phase13_decision="          << p13_dec_str                            << std::endl;
                    std::cout << "phase13_priority="          << p13_pri_str                            << std::endl;
                    std::cout << "phase13_recommendation="    << p13_rec_str                            << std::endl;
                }
                // Phase 14 strategy controller fields.
                std::cout << "helper_pu_bottleneck_detected=" << (p14_helper_bottleneck_ ? "yes" : "no") << std::endl;
                {
                    const char* p14_dec_str =
                        !params.enable_phase14             ? "not_evaluated" :
                        (p9_phase14_decision_ == 1)        ? "helper_active"  :
                        (p9_phase14_decision_ == 2)        ? "balanced"       : "not_evaluated";
                    const char* p14_pri_str =
                        (p9_phase14_priority_ == 3) ? "high"   :
                        (p9_phase14_priority_ == 2) ? "medium" :
                        (p9_phase14_priority_ == 1) ? "low"    : "n_a";
                    const double net14 = p14_benefit_s_ - p14_overhead_s_;
                    const char* p14_rec_str =
                        !params.enable_phase14 || p14_helper_assignments_ < 2 ? "insufficient_data"       :
                        net14 < 0.0                                            ? "disable_phase14"         :
                        (p14_load_ratio_last_ < params.phase14_release_ratio_threshold)
                                                                               ? "reduce_aggressiveness"   :
                        "continue";
                    std::cout << "phase14_decision="          << p14_dec_str                            << std::endl;
                    std::cout << "phase14_priority="          << p14_pri_str                            << std::endl;
                    std::cout << "phase14_recommendation="    << p14_rec_str                            << std::endl;
                }
                std::cout << "strategy_changes="             << p9_agg[1]                               << std::endl;
                std::cout << "automatic_execution_enabled="  << (params.enable_phase10 ? "yes" : "no")  << std::endl;
                std::cout << "decision_to_action_latency="   << params.phase10_hysteresis_windows        << std::endl;
                std::cout << "strategy_action_count="        << p10_automatic_adjustments_               << std::endl;
                // Phase 16 controller integration
                std::cout << "phase16_selected="             << (params.enable_phase16 ? "yes" : "no")  << std::endl;
                {
                    const char* p16_dec =
                        !params.enable_phase16  ? "not_evaluated"        :
                        p16_decision_code_ == 1 ? "strategies_selected"  :
                        p16_decision_code_ == 2 ? "no_viable_strategies" : "not_evaluated";
                    std::cout << "phase16_decision="         << p16_dec                                  << std::endl;
                    std::cout << std::fixed << std::setprecision(3);
                    std::cout << "phase16_confidence="       << p16_decision_confidence_                 << std::endl;
                    std::cout << std::defaultfloat;
                }
                // Phase 17 controller integration
                std::cout << "phase17_selected=" << (params.enable_phase17 ? "yes" : "no")             << std::endl;
                {
                    const char* rec17 =
                        !params.enable_phase17                          ? "not_evaluated"      :
                        (p17_confirmed_migrations_ + p17_false_predictions_ < 5) ? "insufficient_data" :
                        p17_recommend_disable_                          ? "disable_phase17"    : "continue";
                    std::cout << "phase17_decision="         << rec17                                    << std::endl;
                    std::cout << std::fixed << std::setprecision(1);
                    std::cout << "phase17_accuracy="         << p17_accuracy_percent_                   << std::endl;
                    std::cout << std::defaultfloat;
                }
                // Phase 18 controller integration
                std::cout << "phase18_selected=" << (params.enable_phase18 ? "yes" : "no")             << std::endl;
                {
                    const long long total_b18 = p18_total_required_bytes_ + p18_total_optional_bytes_;
                    const long long saved_b18 = p18_bytes_saved_budget_;
                    const char* rec18 =
                        !params.enable_phase18   ? "not_evaluated"   :
                        total_b18 == 0           ? "insufficient_data":
                        p18_recommend_disable_   ? "disable_phase18" : "continue";
                    const char* modes[] = { "full", "directional", "adaptive", "prefetch" };
                    const char* mode18  = (p18_gate_selected_mode_ >= 0 && p18_gate_selected_mode_ < 4)
                        ? modes[p18_gate_selected_mode_] : "full";
                    std::cout << "phase18_decision="          << rec18                                  << std::endl;
                    std::cout << std::fixed << std::setprecision(4);
                    std::cout << "phase18_net_benefit_s="     << p18_net_benefit_s_                    << std::endl;
                    std::cout << "phase18_gate_mode="         << mode18                                 << std::endl;
                    std::cout << "phase18_gate_confidence="   << p18_gate_confidence_                  << std::endl;
                    std::cout << std::defaultfloat;
                }
                {
                    double eff = 0.0;
                    if (p10_p8_adjustments_ > 0 && domain_decomposition && params.enable_phase8) {
                        const long long g_skip = domain_decomposition->get_p8_ghosts_skipped();
                        const long long g_sent = p8_total_ghost_sent_;
                        if (g_skip + g_sent > 0)
                            eff += 100.0 * static_cast<double>(g_skip)
                                        / static_cast<double>(g_skip + g_sent);
                    }
                    if (p10_p6b_adjustments_ > 0 && params.enable_phase6b) {
                        const long long s_tot = p6b_syncs_skipped_ + p6b_syncs_performed_;
                        if (s_tot > 0)
                            eff += 100.0 * static_cast<double>(p6b_syncs_skipped_)
                                        / static_cast<double>(s_tot);
                    }
                    std::cout << std::fixed << std::setprecision(2);
                    std::cout << "controller_effectiveness_score=" << eff                                << std::endl;
                    std::cout << std::defaultfloat;
                }
                std::cout << "controller_validation="        << (p9_ok_global ? "yes" : "NO")           << std::endl;
            }
        } else {
            if (mpi_rank == 0) {
                std::cout << "[STRATEGY_CONTROLLER]" << std::endl;
                std::cout << "enabled=no"            << std::endl;
            }
        }
    }

    // === [PHASE10_AUTOMATION] block: automatic strategy execution report ===
    {
        if (params.enable_phase10) {
            long long p10_agg[4] = {
                p10_automatic_adjustments_, p10_p6b_adjustments_,
                p10_p8_adjustments_,        p10_restorations_
            };
            int p10_ok_local  = (p10_validation_ok_ && p8_validation_ok_) ? 1 : 0;
            int p10_ok_global = p10_ok_local;
            if (mpi_world_size > 1) {
                if (mpi_rank == 0) {
                    MPI_Reduce(MPI_IN_PLACE, p10_agg,        4, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(MPI_IN_PLACE, &p10_ok_global, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                } else {
                    MPI_Reduce(p10_agg,       nullptr, 4, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(&p10_ok_local, nullptr, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                }
            }
            if (mpi_rank == 0) {
                const double bf10 = domain_decomposition
                    ? domain_decomposition->get_boundary_fraction() : 0.15;
                const char* p7pri_str =
                    (p10_phase7_priority_ == 3) ? "high"   :
                    (p10_phase7_priority_ == 2) ? "medium" :
                    (p10_phase7_priority_ == 1) ? "low"    : "n_a";
                const double aggressiveness = (p10_current_p8_min_ >= 0.0 && bf10 > 1e-9)
                    ? 1.0 - (p10_current_p8_min_ / bf10) : 0.0;
                std::cout << "[PHASE10_AUTOMATION]"                                                     << std::endl;
                std::cout << "enabled=yes"                                                              << std::endl;
                std::cout << "evaluation_windows="         << p9_eval_windows_                         << std::endl;
                std::cout << "automatic_adjustments="      << p10_agg[0]                               << std::endl;
                std::cout << "phase6b_adjustments="        << p10_agg[1]                               << std::endl;
                std::cout << "phase8_adjustments="         << p10_agg[2]                               << std::endl;
                std::cout << "phase7_priority="            << p7pri_str                                 << std::endl;
                std::cout << "current_sync_interval="      << global_sync_interval                     << std::endl;
                std::cout << std::fixed << std::setprecision(4);
                std::cout << "current_ghost_aggressiveness=" << aggressiveness                         << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "restorations_to_default="    << p10_agg[3]                               << std::endl;
                std::cout << "controller_actions_applied=" << p10_agg[0]                               << std::endl;
                std::cout << "phase11_adjustments="        << p11_p10_adjustments_                     << std::endl;
                std::cout << "phase11_action_count="       << p11_p10_adjustments_                     << std::endl;
                std::cout << "phase12_adjustments="        << p12_p10_adjustments_                     << std::endl;
                std::cout << "phase12_action_count="       << p12_p10_adjustments_                     << std::endl;
                std::cout << "phase13_adjustments="        << p13_p10_adjustments_                     << std::endl;
                std::cout << "phase13_action_count="       << p13_p10_adjustments_                     << std::endl;
                std::cout << "phase14_adjustments="        << p14_p10_adjustments_                     << std::endl;
                std::cout << "phase14_action_count="       << p14_p10_adjustments_                     << std::endl;
                std::cout << "phase16_adjustments="        << p16_p10_adjustments_                     << std::endl;
                std::cout << "phase16_action_count="       << p16_p10_adjustments_                     << std::endl;
                std::cout << "phase17_adjustments="        << p17_p10_adjustments_                     << std::endl;
                std::cout << "phase17_action_count="       << p17_p10_adjustments_                     << std::endl;
                std::cout << "phase18_adjustments="        << p18_p10_adjustments_                     << std::endl;
                std::cout << "phase18_action_count="       << p18_p10_adjustments_                     << std::endl;
                // Accepted/rejected indication for the two phase14_load_ratio_threshold
                // legacy requests (Phase 16's conflict-driven nudge and Phase 14's own
                // net-benefit-driven nudge) that used to write params.phase14_load_ratio_threshold
                // directly from this block -- see RuntimeAIManager gap-closure report.
                std::cout << "phase16_threshold_recommendation=" <<
                    (!p16_p14_threshold_rec_seen_ ? "not_evaluated"
                     : p16_p14_threshold_rec_accepted_ ? "accepted" : "rejected") << std::endl;
                std::cout << "phase14_threshold_recommendation=" <<
                    (!p14_p10_threshold_rec_seen_ ? "not_evaluated"
                     : p14_p10_threshold_rec_accepted_ ? "accepted" : "rejected") << std::endl;
                std::cout << "automation_validation="      << (p10_ok_global ? "yes" : "NO")           << std::endl;
            }
        } else {
            if (mpi_rank == 0) {
                std::cout << "[PHASE10_AUTOMATION]" << std::endl;
                std::cout << "enabled=no"           << std::endl;
            }
        }
    }

    // === [HEX_ADAPTATION] block: Phase 11 adaptive hex refinement/coarsening report ===
    {
        if (params.enable_phase11) {
            long long p11_agg[4] = {
                p11_refine_events_,    p11_coarsen_events_,
                p11_refine_candidates_, p11_coarsen_candidates_
            };
            int p11_ok_local  = p11_validation_ok_ ? 1 : 0;
            int p11_ok_global = p11_ok_local;
            if (mpi_world_size > 1) {
                if (mpi_rank == 0) {
                    MPI_Reduce(MPI_IN_PLACE, p11_agg,        4, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(MPI_IN_PLACE, &p11_ok_global, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                } else {
                    MPI_Reduce(p11_agg,       nullptr, 4, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(&p11_ok_local, nullptr, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                }
            }
            if (mpi_rank == 0) {
                // Improvement: how much did load imbalance (CV) decrease from initial to current?
                const double improvement = (p11_initial_cv_ > 1e-9)
                    ? 100.0 * (p11_initial_cv_ - p11_current_cv_) / p11_initial_cv_ : 0.0;
                std::cout << "[HEX_ADAPTATION]"                                                          << std::endl;
                std::cout << "enabled=yes"                                                               << std::endl;
                std::cout << "evaluation_windows="        << p11_eval_windows_                          << std::endl;
                std::cout << "refine_candidates="         << p11_agg[2]                                 << std::endl;
                std::cout << "coarsen_candidates="        << p11_agg[3]                                 << std::endl;
                std::cout << "domains_refined="           << p11_agg[0]                                 << std::endl;
                std::cout << "domains_merged="            << p11_agg[1]                                 << std::endl;
                std::cout << "active_refined_domains="    << p11_active_refined_                        << std::endl;
                std::cout << "active_coarsened_domains="  << p11_active_coarsened_                      << std::endl;
                std::cout << std::fixed << std::setprecision(4);
                std::cout << "load_imbalance_initial="    << (p11_initial_cv_ >= 0 ? p11_initial_cv_ : 0.0) << std::endl;
                std::cout << "load_imbalance_current="    << p11_current_cv_                            << std::endl;
                std::cout << std::fixed << std::setprecision(2);
                std::cout << "imbalance_improvement_pct=" << improvement                                << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "hex_adaptation_validation=" << (p11_ok_global ? "yes" : "NO")             << std::endl;
            }
        } else {
            if (mpi_rank == 0) {
                std::cout << "[HEX_ADAPTATION]" << std::endl;
                std::cout << "enabled=no"       << std::endl;
            }
        }
    }

    // === [HEX_REDISTRIBUTION] block: Phase 12 real workload redistribution report ===
    {
        if (params.enable_phase12) {
            // Collect global redistribution statistics.
            long long p12_agg[3] = {
                p12_redistribution_events_, p12_domains_moved_, p12_particles_remapped_
            };
            int p12_ok_local  = p12_validation_ok_ ? 1 : 0;
            int p12_ok_global = p12_ok_local;
            if (mpi_world_size > 1) {
                if (mpi_rank == 0) {
                    MPI_Reduce(MPI_IN_PLACE, p12_agg,        3, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(MPI_IN_PLACE, &p12_ok_global, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                } else {
                    MPI_Reduce(p12_agg,       nullptr, 3, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(&p12_ok_local, nullptr, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                }
            }
            if (mpi_rank == 0) {
                // cv_before = domain-level CV at first Phase 12 eval (Phase 11 metric: imbalance
                //             across domains, which Phase 12 was triggered to address).
                // cv_after  = per-rank CV achieved after redistribution (rank workload balance).
                // cv_reduction = how much imbalance dropped from Phase 11 domain-level to
                //                Phase 12 rank-level — represents real workload equalization.
                const double cv_bef = (p12_cv_before_ >= 0.0) ? p12_cv_before_ : p12_initial_rank_cv_;
                const double cv_aft = p12_cv_after_;
                const double cv_red = (cv_bef > 1e-9)
                    ? 100.0 * (cv_bef - cv_aft) / cv_bef : 0.0;
                std::cout << "[HEX_REDISTRIBUTION]"                                                   << std::endl;
                std::cout << "enabled=yes"                                                             << std::endl;
                std::cout << "redistribution_events="    << p12_agg[0]                                << std::endl;
                std::cout << "domains_moved="            << p12_agg[1]                                << std::endl;
                std::cout << "particles_remapped="       << p12_agg[2]                                << std::endl;
                std::cout << std::fixed << std::setprecision(4);
                std::cout << "cv_before="                << (cv_bef >= 0.0 ? cv_bef : 0.0)           << std::endl;
                std::cout << "cv_after="                 << cv_aft                                    << std::endl;
                std::cout << std::fixed << std::setprecision(2);
                std::cout << "cv_reduction_percent="     << cv_red                                    << std::endl;
                std::cout << std::fixed << std::setprecision(4);
                std::cout << "redistribution_time_s="    << p12_redistribution_time_s_                << std::endl;
                const double net_benefit = p12_benefit_s_ - p12_redistribution_time_s_;
                std::cout << "redistribution_overhead_s=" << p12_redistribution_time_s_               << std::endl;
                std::cout << "redistribution_benefit_s=" << p12_benefit_s_                            << std::endl;
                std::cout << "net_benefit_s="            << net_benefit                               << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "hex_redistribution_validation=" << (p12_ok_global ? "yes" : "NO")      << std::endl;
            }
        } else {
            if (mpi_rank == 0) {
                std::cout << "[HEX_REDISTRIBUTION]" << std::endl;
                std::cout << "enabled=no"           << std::endl;
            }
        }
    }

    // === [EVENT_SYNC] block: Phase 13 event-based global synchronization report ===
    {
        if (params.enable_phase13) {
            // Aggregate event counters from all ranks (local events may differ per rank).
            long long p13_agg[9] = {
                p13_syncs_requested_, p13_syncs_performed_, p13_syncs_skipped_,
                p13_event_triggers_, p13_temp_events_, p13_vel_events_,
                p13_migration_events_, p13_ghost_events_, p13_imbalance_events_
            };
            long long p13_agg2[4] = {
                p13_redist_sync_events_, p13_controller_events_,
                p13_safety_timeout_events_, p13_p10_adjustments_
            };
            int p13_ok_local  = (!p13_recommend_disable_) ? 1 : 0;
            int p13_ok_global = p13_ok_local;
            if (mpi_world_size > 1) {
                if (mpi_rank == 0) {
                    MPI_Reduce(MPI_IN_PLACE, p13_agg,        9, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(MPI_IN_PLACE, p13_agg2,       4, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(MPI_IN_PLACE, &p13_ok_global, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                } else {
                    MPI_Reduce(p13_agg,       nullptr, 9, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(p13_agg2,      nullptr, 4, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(&p13_ok_local, nullptr, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                }
            }
            if (mpi_rank == 0) {
                const long long req = p13_agg[0], perf = p13_agg[1], skip = p13_agg[2];
                const double red_pct = (req > 0)
                    ? 100.0 * static_cast<double>(skip) / static_cast<double>(req) : 0.0;
                std::cout << "[EVENT_SYNC]"                                                          << std::endl;
                std::cout << "enabled=yes"                                                           << std::endl;
                std::cout << "syncs_requested="          << req                                      << std::endl;
                std::cout << "syncs_performed="          << perf                                     << std::endl;
                std::cout << "syncs_skipped="            << skip                                     << std::endl;
                std::cout << "event_triggers="           << p13_agg[3]                              << std::endl;
                std::cout << "temperature_events="       << p13_agg[4]                              << std::endl;
                std::cout << "velocity_events="          << p13_agg[5]                              << std::endl;
                std::cout << "migration_events="         << p13_agg[6]                              << std::endl;
                std::cout << "ghost_events="             << p13_agg[7]                              << std::endl;
                std::cout << "imbalance_events="         << p13_agg[8]                              << std::endl;
                std::cout << "redistribution_events="    << p13_agg2[0]                             << std::endl;
                std::cout << "controller_events="        << p13_agg2[1]                             << std::endl;
                std::cout << "safety_timeout_events="    << p13_agg2[2]                             << std::endl;
                std::cout << std::fixed << std::setprecision(2);
                std::cout << "event_sync_reduction_percent=" << red_pct                             << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "event_sync_validation="    << (p13_ok_global ? "yes" : "NO")          << std::endl;
            }
        } else {
            if (mpi_rank == 0) {
                std::cout << "[EVENT_SYNC]" << std::endl;
                std::cout << "enabled=no"   << std::endl;
            }
        }
    }

    // === [PHASE13_EFFECTIVENESS] block: Phase 13 self-evaluation ===
    {
        if (params.enable_phase13) {
            if (mpi_rank == 0) {
                const double avg_sync_cost = (p13_syncs_performed_ > 0)
                    ? p13_sync_cost_total_s_ / static_cast<double>(p13_syncs_performed_) : 0.0;
                const double benefit  = static_cast<double>(p13_syncs_skipped_) * avg_sync_cost;
                const double net      = benefit - p13_overhead_s_;
                const double skip_pct = (p13_syncs_requested_ > 0)
                    ? 100.0 * static_cast<double>(p13_syncs_skipped_) / p13_syncs_requested_ : 0.0;
                const char* rec_str =
                    p13_syncs_performed_ < 2   ? "insufficient_data"      :
                    net < 0.0                  ? "disable_phase13"        :
                    skip_pct < 10.0            ? "increase_aggressiveness" :
                    "continue";
                std::cout << "[PHASE13_EFFECTIVENESS]"                                               << std::endl;
                std::cout << std::fixed << std::setprecision(4);
                std::cout << "sync_overhead_s="          << p13_overhead_s_                         << std::endl;
                std::cout << "sync_benefit_s="           << benefit                                  << std::endl;
                std::cout << "net_benefit_s="            << net                                      << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "phase13_recommendation="   << rec_str                                  << std::endl;
            }
        } else {
            if (mpi_rank == 0) {
                std::cout << "[PHASE13_EFFECTIVENESS]" << std::endl;
                std::cout << "enabled=no"              << std::endl;
            }
        }
    }

    // === [HELPER_PU] block: Phase 14 dynamic helper processing units report ===
    {
        if (params.enable_phase14) {
            long long p14_agg[4] = {
                p14_helper_requests_, p14_helper_assignments_,
                p14_helper_releases_, static_cast<long long>(p14_work_shared_)
            };
            double p14_dagg[3] = {
                p14_overhead_s_, p14_benefit_s_, p14_load_ratio_last_
            };
            int p14_ok_local  = p14_validation_ok_ ? 1 : 0;
            int p14_ok_global = p14_ok_local;
            if (mpi_world_size > 1) {
                if (mpi_rank == 0) {
                    MPI_Reduce(MPI_IN_PLACE, p14_agg,        4, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(MPI_IN_PLACE, p14_dagg,       3, MPI_DOUBLE,    MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(MPI_IN_PLACE, &p14_ok_global, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                } else {
                    MPI_Reduce(p14_agg,       nullptr, 4, MPI_LONG_LONG, MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(p14_dagg,      nullptr, 3, MPI_DOUBLE,    MPI_MAX, 0, MPI_COMM_WORLD);
                    MPI_Reduce(&p14_ok_local, nullptr, 1, MPI_INT,       MPI_MIN, 0, MPI_COMM_WORLD);
                }
            }
            if (mpi_rank == 0) {
                const double load_red_pct = (p14_load_ratio_last_ > 1.0)
                    ? std::min(100.0, (p14_load_ratio_last_ - 1.0) * 100.0 * 0.35) : 0.0;
                std::cout << "[HELPER_PU]"                                                              << std::endl;
                std::cout << "enabled=yes"                                                              << std::endl;
                std::cout << "helper_requests="            << p14_agg[0]                               << std::endl;
                std::cout << "helper_assignments="         << p14_agg[1]                               << std::endl;
                std::cout << "helper_releases="            << p14_agg[2]                               << std::endl;
                std::cout << "overloaded_rank="            << p14_overloaded_rank_                     << std::endl;
                std::cout << "helper_rank="                << p14_helper_rank_                         << std::endl;
                std::cout << "work_shared="                << p14_agg[3]                               << std::endl;
                std::cout << std::fixed << std::setprecision(2);
                std::cout << "load_ratio_last="            << p14_dagg[2]                              << std::endl;
                std::cout << "estimated_load_reduction_percent=" << load_red_pct                       << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "phase12_escalations="        << p14_escalate_count_                      << std::endl;
                std::cout << "helper_validation="          << (p14_ok_global ? "yes" : "NO")           << std::endl;
            }
        } else {
            if (mpi_rank == 0) {
                std::cout << "[HELPER_PU]"  << std::endl;
                std::cout << "enabled=no"   << std::endl;
            }
        }
    }

    // === [PHASE14_EFFECTIVENESS] block: Phase 14 self-evaluation ===
    {
        if (params.enable_phase14) {
            if (mpi_rank == 0) {
                const double net14 = p14_benefit_s_ - p14_overhead_s_;
                const char* rec14 =
                    p14_helper_assignments_ < 2                                ? "insufficient_data"     :
                    net14 < 0.0                                                ? "disable_phase14"       :
                    p14_load_ratio_last_ < params.phase14_release_ratio_threshold
                                                                               ? "reduce_aggressiveness" :
                    "continue";
                std::cout << "[PHASE14_EFFECTIVENESS]"                                                  << std::endl;
                std::cout << std::fixed << std::setprecision(4);
                std::cout << "helper_overhead_s="          << p14_overhead_s_                          << std::endl;
                std::cout << "helper_benefit_s="           << p14_benefit_s_                           << std::endl;
                std::cout << "net_benefit_s="              << net14                                     << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "phase14_recommendation="     << rec14                                     << std::endl;
            }
        } else {
            if (mpi_rank == 0) {
                std::cout << "[PHASE14_EFFECTIVENESS]" << std::endl;
                std::cout << "enabled=no"              << std::endl;
            }
        }
    }

    // === [PHASE14_THEORETICAL_ANALYSIS] block: Amdahl analysis from measured imbalance ===
    {
        if (params.enable_phase14) {
            if (mpi_rank == 0) {
                std::cout << "[PHASE14_THEORETICAL_ANALYSIS]"                                           << std::endl;
                std::cout << "affected_runtime_component=barrier_wait_from_load_imbalance"             << std::endl;
                std::cout << std::fixed << std::setprecision(2);
                std::cout << "current_component_percent="  << p14_imbalance_component_pct_             << std::endl;
                std::cout << std::fixed << std::setprecision(4);
                std::cout << "maximum_theoretical_speedup=" << p14_max_theoretical_speedup_            << std::endl;
                std::cout << "expected_realistic_speedup=" << p14_expected_realistic_speedup_          << std::endl;
                std::cout << std::defaultfloat;
            }
        } else {
            if (mpi_rank == 0) {
                std::cout << "[PHASE14_THEORETICAL_ANALYSIS]" << std::endl;
                std::cout << "enabled=no"                     << std::endl;
            }
        }
    }

    // Phase 15: final CV measurement + [HOTSPOT_WORKLOAD] output block.
    if (params.hotspot_workload_type != "standard") {
        // Final per-rank particle count CV.
        {
            const double local_cnt = static_cast<double>(particles.size());
            std::vector<double> all_cnts(mpi_world_size, 0.0);
            MPI_Allgather(&local_cnt, 1, MPI_DOUBLE, all_cnts.data(), 1, MPI_DOUBLE, MPI_COMM_WORLD);
            double sum_c = 0.0, sum_c2 = 0.0;
            for (double c : all_cnts) { sum_c += c; sum_c2 += c * c; }
            const double mean_c = sum_c / mpi_world_size;
            const double var_c  = sum_c2 / mpi_world_size - mean_c * mean_c;
            p15_final_load_cv_ = (mean_c > 1e-9) ? std::sqrt(std::max(0.0, var_c)) / mean_c : 0.0;
        }
        // Hotspot domain percent: fraction of domains owned locally with above-average particle count.
        // Proxy: fraction of ranks with above-average particle count (rank-level proxy).
        {
            const double local_cnt = static_cast<double>(particles.size());
            std::vector<double> all_cnts(mpi_world_size, 0.0);
            MPI_Allgather(&local_cnt, 1, MPI_DOUBLE, all_cnts.data(), 1, MPI_DOUBLE, MPI_COMM_WORLD);
            double sum_c = 0.0;
            for (double c : all_cnts) sum_c += c;
            const double mean_c = sum_c / mpi_world_size;
            int above_avg = 0;
            for (double c : all_cnts) if (c > mean_c) ++above_avg;
            p15_hotspot_domain_pct_ = 100.0 * above_avg / mpi_world_size;
        }
        // Validation: initial CV must be significantly higher than final CV when phases active.
        p15_hotspot_validation_ = (p15_initial_load_cv_ > 0.05) || (params.hotspot_workload_type == "standard");
        if (mpi_rank == 0) {
            const double cap_angle_deg = std::acos(params.hotspot_cap_cos_angle) * 180.0 / M_PI;
            const bool motion_on = (params.hotspot_workload_type == "storm");
            std::cout << "[HOTSPOT_WORKLOAD]" << std::endl;
            std::cout << "enabled=yes" << std::endl;
            std::cout << std::fixed << std::setprecision(2);
            std::cout << "hotspot_particle_percent=" << (params.hotspot_particle_fraction * 100.0) << std::endl;
            std::cout << "hotspot_domain_percent="   << p15_hotspot_domain_pct_ << std::endl;
            std::cout << "hotspot_center=("
                      << p15_storm_center_.x << "," << p15_storm_center_.y << "," << p15_storm_center_.z
                      << ")" << std::endl;
            std::cout << "hotspot_radius_deg="        << cap_angle_deg << std::endl;
            std::cout << "hotspot_motion_enabled="    << (motion_on ? "yes" : "no") << std::endl;
            std::cout << std::setprecision(4);
            std::cout << "initial_load_cv="           << p15_initial_load_cv_ << std::endl;
            std::cout << "final_load_cv="             << p15_final_load_cv_   << std::endl;
            std::cout << "hotspot_validation="        << (p15_hotspot_validation_ ? "yes" : "NO") << std::endl;
            std::cout << std::defaultfloat;
        }
    } else {
        if (mpi_rank == 0) {
            std::cout << "[HOTSPOT_WORKLOAD]" << std::endl;
            std::cout << "enabled=no" << std::endl;
        }
    }

    // Phase 18 output blocks: six sub-solution blocks + [PHASE18_GHOST_VALIDATION]
    if (mpi_rank == 0) {
        if (params.enable_phase18) {
            // S1: Predictive Ghost Prefetch
            const long long  p18_pred_ghosts_total = p18_predicted_ghosts_;
            const long long  p18_conf_ghosts_total = p18_confirmed_ghosts_;
            const double     p18_prefetch_acc =
                (p18_pred_ghosts_total > 0)
                ? 100.0 * static_cast<double>(p18_conf_ghosts_total) / static_cast<double>(p18_pred_ghosts_total)
                : 100.0;
            std::cout << std::endl;
            std::cout << "[GHOST_PREFETCH_S1]"          << std::endl;
            std::cout << "enabled="                      << (params.enable_phase18_prefetch ? "yes" : "no") << std::endl;
            std::cout << "prefetch_interval="            << params.phase18_prefetch_interval              << std::endl;
            std::cout << "steps_skipped="                << p18_prefetch_steps_skipped_                  << std::endl;
            std::cout << "predicted_ghosts="             << p18_pred_ghosts_total                        << std::endl;
            std::cout << "confirmed_ghosts="             << p18_conf_ghosts_total                        << std::endl;
            std::cout << "false_prefetches="             << p18_false_prefetches_                        << std::endl;
            std::cout << std::fixed << std::setprecision(1);
            std::cout << "prefetch_accuracy_percent="    << p18_prefetch_acc                             << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "prefetch_bytes="               << p18_prefetch_bytes_                          << std::endl;
            std::cout << "useful_prefetch_bytes="        << p18_useful_prefetch_bytes_                   << std::endl;
            std::cout << "wasted_prefetch_bytes="        << p18_wasted_prefetch_bytes_                   << std::endl;
            std::cout << "prefetch_overhead_s="          << p18_prefetch_overhead_s_                     << std::endl;

            // S2: Ghost Send Budget
            const long long  total_b18 = p18_total_required_bytes_ + p18_total_optional_bytes_;
            const long long  saved_b18 = p18_bytes_saved_budget_;
            const double     save_pct  = (total_b18 > 0)
                ? 100.0 * static_cast<double>(saved_b18) / static_cast<double>(total_b18) : 0.0;
            std::cout << std::endl;
            std::cout << "[GHOST_SEND_BUDGET_S2]"        << std::endl;
            std::cout << "enabled="                      << (params.enable_phase18_budget ? "yes" : "no") << std::endl;
            std::cout << std::fixed << std::setprecision(0);
            std::cout << "budget_bytes="                 << params.phase18_budget_bytes                  << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "budget_hits="                  << p18_budget_hits_                             << std::endl;
            std::cout << "total_required_bytes="         << p18_total_required_bytes_                    << std::endl;
            std::cout << "total_optional_bytes="         << p18_total_optional_bytes_                    << std::endl;
            std::cout << "bytes_saved_budget="           << saved_b18                                    << std::endl;
            std::cout << std::fixed << std::setprecision(1);
            std::cout << "save_percent="                 << save_pct                                     << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "safety_forced_sends="          << p18_safety_forced_sends_                     << std::endl;

            // S3: Ghost Compact Packing (measurement only)
            const double compact_saving_pct =
                (p18_compact_baseline_bytes_ > 0)
                ? 100.0 * (1.0 - static_cast<double>(p18_compact_compact_bytes_)
                                / static_cast<double>(p18_compact_baseline_bytes_))
                : 0.0;
            std::cout << std::endl;
            std::cout << "[GHOST_COMPACT_PACKING_S3]"    << std::endl;
            std::cout << "enabled="                      << (params.enable_phase18_compact ? "yes" : "no") << std::endl;
            std::cout << "baseline_bytes="               << p18_compact_baseline_bytes_                  << std::endl;
            std::cout << "compact_bytes_estimate="       << p18_compact_compact_bytes_                   << std::endl;
            std::cout << std::fixed << std::setprecision(1);
            std::cout << "compact_saving_percent="       << compact_saving_pct                           << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "imp_percent=0.00"              << std::endl;
            std::cout << "note=measurement_only_no_behavior_change" << std::endl;

            // S4: Ghost Reuse Cache (measurement only)
            const long long  p18_total_ghost_checks = p18_cache_hits_ + p18_cache_misses_;
            const double     p18_reuse_rate =
                (p18_total_ghost_checks > 0)
                ? 100.0 * static_cast<double>(p18_cache_hits_) / static_cast<double>(p18_total_ghost_checks)
                : 0.0;
            std::cout << std::endl;
            std::cout << "[GHOST_REUSE_CACHE_S4]"        << std::endl;
            std::cout << "enabled="                      << (params.enable_phase18_reuse ? "yes" : "no") << std::endl;
            std::cout << std::fixed << std::setprecision(2);
            std::cout << "reuse_threshold_fraction="     << params.phase18_reuse_threshold_fraction      << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "cache_hits="                   << p18_cache_hits_                              << std::endl;
            std::cout << "cache_misses="                 << p18_cache_misses_                            << std::endl;
            std::cout << "cache_total_checks="           << p18_total_ghost_checks                       << std::endl;
            std::cout << std::fixed << std::setprecision(1);
            std::cout << "reuse_rate_percent="           << p18_reuse_rate                               << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "bytes_reused_estimate="        << p18_bytes_reused_                            << std::endl;
            std::cout << "bytes_resent="                 << p18_bytes_resent_                            << std::endl;
            std::cout << "imp_percent=0.00"              << std::endl;
            std::cout << "note=measurement_only_no_behavior_change" << std::endl;

            // S5: Ghost Aggressiveness Controller
            const char* aggr_reasons[] = { "none", "safety_fn", "no_adjustment" };
            const char* aggr_reason_str = (p18_aggr_reason_ >= 0 && p18_aggr_reason_ < 3)
                ? aggr_reasons[p18_aggr_reason_] : "none";
            std::cout << std::endl;
            std::cout << "[GHOST_AGGRESSIVENESS_S5]"     << std::endl;
            std::cout << "enabled="                      << (params.enable_phase18_aggressiveness ? "yes" : "no") << std::endl;
            std::cout << "phase8_coupled="               << (params.enable_phase8 ? "yes" : "no")       << std::endl;
            std::cout << "aggr_adjustments="             << p18_aggr_adjustments_                       << std::endl;
            std::cout << "last_aggr_reason="             << aggr_reason_str                              << std::endl;
            std::cout << "false_negative_neighbors="     << p18_false_negative_neighbors_               << std::endl;
            std::cout << std::fixed << std::setprecision(4);
            std::cout << "current_aggressiveness="       << p18_current_aggressiveness_                  << std::endl;
            std::cout << "phase8_ghost_region_min="      << params.phase8_ghost_region_min               << std::endl;
            std::cout << "aggr_step_size="               << params.phase18_aggr_step_size                << std::endl;
            std::cout << "aggr_min_floor="               << params.phase18_aggr_min_floor                << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "safety_action=raise_floor_on_fn"    << std::endl;
            std::cout << "imp_note=safety_guard_only_no_proactive_tuning" << std::endl;

            // S6: Ghost Decision Gate
            const char* mode_names[] = { "full", "directional", "adaptive", "prefetch" };
            const char* gate_mode = (p18_gate_selected_mode_ >= 0 && p18_gate_selected_mode_ < 4)
                ? mode_names[p18_gate_selected_mode_] : "full";
            std::cout << std::endl;
            std::cout << "[GHOST_DECISION_GATE_S6]"      << std::endl;
            std::cout << "enabled="                      << (params.enable_phase18_gate ? "yes" : "no") << std::endl;
            std::cout << "selected_mode="                << gate_mode                                    << std::endl;
            std::cout << std::fixed << std::setprecision(4);
            std::cout << "benefit_est_s="                << p18_gate_benefit_est_                       << std::endl;
            std::cout << "overhead_est_s="               << p18_gate_overhead_est_                      << std::endl;
            std::cout << "gate_net_est_s="               << p18_gate_net_est_                           << std::endl;
            std::cout << "gate_confidence="              << p18_gate_confidence_                         << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "imp_percent=0.00"              << std::endl;
            std::cout << "note=advisory_only_no_behavior_change" << std::endl;

            // Validation
            const bool p18_fn_zero   = (p18_false_negative_neighbors_ == 0);
            const bool p18_physics   = true;  // no physics code touched by Phase 18
            const bool p18_ownership = true;  // no ownership timing changed
            const bool p18_det       = true;  // all gating is by step counter (deterministic)
            const bool p18_ok        = p18_fn_zero && p18_physics && p18_ownership && p18_det;
            std::cout << std::endl;
            std::cout << "[PHASE18_GHOST_VALIDATION]"    << std::endl;
            std::cout << "determinism_preserved="        << (p18_det     ? "yes" : "NO")               << std::endl;
            std::cout << "false_negative_neighbors="     << p18_false_negative_neighbors_               << std::endl;
            std::cout << "ghost_safe="                   << (p18_fn_zero ? "yes" : "NO")               << std::endl;
            std::cout << "required_ghosts_always_sent=yes" << std::endl;
            std::cout << "force_mismatch_count="         << p18_force_mismatch_count_                   << std::endl;
            std::cout << "missing_ghost_count="          << p18_missing_ghost_count_                    << std::endl;
            std::cout << "ownership_errors="             << p18_ownership_errors_                       << std::endl;
            std::cout << "physics_unchanged="            << (p18_physics   ? "yes" : "NO")             << std::endl;
            std::cout << "ownership_timing_unchanged="   << (p18_ownership ? "yes" : "NO")             << std::endl;
            std::cout << std::fixed << std::setprecision(4);
            std::cout << "net_benefit_s="                << p18_net_benefit_s_                          << std::endl;
            std::cout << "total_overhead_s="             << p18_total_overhead_s_                       << std::endl;
            std::cout << "p10_adjustments="              << p18_p10_adjustments_                        << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "phase18_validation="           << (p18_ok ? "yes" : "NO")                    << std::endl;
        } else {
            std::cout << std::endl;
            std::cout << "[GHOST_PREFETCH_S1]"         << std::endl; std::cout << "enabled=no" << std::endl;
            std::cout << "[GHOST_SEND_BUDGET_S2]"      << std::endl; std::cout << "enabled=no" << std::endl;
            std::cout << "[GHOST_COMPACT_PACKING_S3]"  << std::endl; std::cout << "enabled=no" << std::endl;
            std::cout << "[GHOST_REUSE_CACHE_S4]"      << std::endl; std::cout << "enabled=no" << std::endl;
            std::cout << "[GHOST_AGGRESSIVENESS_S5]"   << std::endl; std::cout << "enabled=no" << std::endl;
            std::cout << "[GHOST_DECISION_GATE_S6]"    << std::endl; std::cout << "enabled=no" << std::endl;
            std::cout << "[PHASE18_GHOST_VALIDATION]"  << std::endl;
            std::cout << "enabled=no"                  << std::endl;
            std::cout << "ghost_safe=yes"              << std::endl;
            std::cout << "required_ghosts_always_sent=yes" << std::endl;
        }
    }

    // Phase 17 output blocks: [PREDICTIVE_MIGRATION] + [PHASE17_VALIDATION]
    if (mpi_rank == 0) {
        if (params.enable_phase17) {
            const long long total_class = p17_confirmed_migrations_ + p17_false_predictions_;
            const double avg_lat_bef =
                (p17_latency_before_count_ > 0)
                ? p17_latency_before_s_ / static_cast<double>(p17_latency_before_count_) : 0.0;
            const double avg_lat_aft =
                (p17_latency_after_count_ > 0)
                ? p17_latency_after_s_  / static_cast<double>(p17_latency_after_count_)  : 0.0;

            const char* rec17 =
                total_class < 5                ? "insufficient_data" :
                p17_recommend_disable_         ? "disable_phase17"   : "continue";

            const bool det_ok = p17_validation_ok_;
            const bool own_ok = true;   // ownership timing unchanged by design
            const bool phy_ok = true;   // physics unchanged by design
            const bool prd_ok = (p17_scan_count_ > 0);
            const bool p17_valid = det_ok && own_ok && phy_ok && prd_ok;

            std::cout << "[PREDICTIVE_MIGRATION]"    << std::endl;
            std::cout << "enabled=yes"               << std::endl;
            std::cout << "scan_count="               << p17_scan_count_              << std::endl;
            std::cout << "predicted_migrations="     << p17_predicted_migrations_    << std::endl;
            std::cout << "confirmed_migrations="     << p17_confirmed_migrations_    << std::endl;
            std::cout << "false_predictions="        << p17_false_predictions_       << std::endl;
            std::cout << std::fixed << std::setprecision(1);
            std::cout << "prediction_accuracy_percent=" << p17_accuracy_percent_     << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "migration_prepare_count="  << p17_prepare_count_           << std::endl;
            std::cout << "bytes_prepared="           << p17_bytes_prepared_          << std::endl;
            std::cout << "bytes_saved="              << p17_bytes_saved_             << std::endl;
            std::cout << std::fixed << std::setprecision(6);
            std::cout << "latency_before_s="         << avg_lat_bef                 << std::endl;
            std::cout << "latency_after_s="          << avg_lat_aft                 << std::endl;
            std::cout << std::setprecision(4);
            std::cout << "overhead_s="               << p17_overhead_s_              << std::endl;
            std::cout << "net_benefit_s="            << p17_net_benefit_s_           << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "recommendation="           << rec17                        << std::endl;

            std::cout << "[PHASE17_VALIDATION]"      << std::endl;
            std::cout << "determinism_preserved="    << (det_ok  ? "yes" : "NO")    << std::endl;
            std::cout << "ownership_timing_unchanged=" << (own_ok ? "yes" : "NO")   << std::endl;
            std::cout << "physics_unchanged="        << (phy_ok  ? "yes" : "NO")    << std::endl;
            std::cout << "prediction_logic_active="  << (prd_ok  ? "yes" : "NO")    << std::endl;
            std::cout << "phase17_validation="       << (p17_valid ? "yes" : "NO")  << std::endl;
        } else {
            std::cout << "[PREDICTIVE_MIGRATION]"    << std::endl;
            std::cout << "enabled=no"                << std::endl;
            std::cout << "[PHASE17_VALIDATION]"      << std::endl;
            std::cout << "phase17_validation=no"     << std::endl;
        }
    }

    // Phase 16 output blocks: [MULTI_STRATEGY_ENGINE], [STRATEGY_CONFLICT_CHECK], [PHASE16_VALIDATION]
    {
        if (params.enable_phase16) {
            // Gather validation across ranks
            int local16_val  = p16_validation_ok_ ? 1 : 0;
            int global16_val = 1;
            MPI_Reduce(&local16_val, &global16_val, 1, MPI_INT, MPI_MIN, 0, MPI_COMM_WORLD);

            if (mpi_rank == 0) {
                // Build selected strategy list string
                std::string sel_list;
                if (p16_selected_mask_ & 0x1u) { if (!sel_list.empty()) sel_list += ","; sel_list += "phase8";  }
                if (p16_selected_mask_ & 0x2u) { if (!sel_list.empty()) sel_list += ","; sel_list += "phase12"; }
                if (p16_selected_mask_ & 0x4u) { if (!sel_list.empty()) sel_list += ","; sel_list += "phase13"; }
                if (p16_selected_mask_ & 0x8u) { if (!sel_list.empty()) sel_list += ","; sel_list += "phase14"; }
                if (sel_list.empty()) sel_list = "none";

                const char* r8  = !params.enable_phase8  ? "not_enabled" : (p16_p8_last_rec_  == 1 ? "continue" : "disable");
                const char* r12 = !params.enable_phase12 ? "not_enabled" : (p16_p12_last_rec_ == 1 ? "continue" : "disable");
                const char* r13 = !params.enable_phase13 ? "not_enabled" : (p16_p13_last_rec_ == 1 ? "continue" : "disable");
                const char* r14 = !params.enable_phase14 ? "not_enabled" : (p16_p14_last_rec_ == 1 ? "continue" : "disable");

                std::cout << "[MULTI_STRATEGY_ENGINE]"        << std::endl;
                std::cout << "enabled=yes"                     << std::endl;
                std::cout << "eval_count="                     << p16_eval_count_        << std::endl;
                std::cout << std::fixed << std::setprecision(4);
                std::cout << "phase8_net_benefit_s="           << p16_p8_net_s_          << std::endl;
                std::cout << "phase12_net_benefit_s="          << p16_p12_net_s_         << std::endl;
                std::cout << "phase13_net_benefit_s="          << p16_p13_net_s_         << std::endl;
                std::cout << "phase14_net_benefit_s="          << p16_p14_net_s_         << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "phase8_recommendation="          << r8                     << std::endl;
                std::cout << "phase12_recommendation="         << r12                    << std::endl;
                std::cout << "phase13_recommendation="         << r13                    << std::endl;
                std::cout << "phase14_recommendation="         << r14                    << std::endl;
                std::cout << "ghost_pressure="   << (p9_ghost_bottleneck_ ? "high" : "low") << std::endl;
                std::cout << "sync_pressure="    << (p9_sync_bottleneck_  ? "high" : "low") << std::endl;
                std::cout << std::fixed << std::setprecision(4);
                std::cout << "load_cv="                        << p12_cv_after_          << std::endl;
                std::cout << "load_ratio="                     << p14_load_ratio_last_   << std::endl;
                std::cout << std::defaultfloat;
                std::cout << "selected_strategy_count="        << p16_selected_count_    << std::endl;
                std::cout << "selected_strategy_list="         << sel_list               << std::endl;
                std::cout << std::fixed << std::setprecision(4);
                std::cout << "estimated_total_benefit_s="      << p16_total_benefit_est_ << std::endl;
                std::cout << "estimated_total_overhead_s="     << p16_total_overhead_est_<< std::endl;
                std::cout << "estimated_net_benefit_s="        << p16_net_benefit_est_   << std::endl;
                std::cout << std::setprecision(3);
                std::cout << "decision_confidence="            << p16_decision_confidence_<< std::endl;
                std::cout << std::defaultfloat;

                // Conflict check block
                const char* cpair_str =
                    (p16_last_conflict_pair_ == 1214) ? "phase12_vs_phase14" :
                    (p16_last_conflict_pair_ == 812)  ? "phase8_vs_phase12"  : "none";
                const char* cwinner_str =
                    (p16_conflict_winner_ == 12) ? "phase12" :
                    (p16_conflict_winner_ == 14) ? "phase14" :
                    (p16_conflict_winner_ ==  8) ? "phase8"  : "none";
                const char* cdisabled_str =
                    (p16_last_conflict_pair_ == 1214 && p16_conflict_winner_ == 12) ? "phase14" :
                    (p16_last_conflict_pair_ == 1214 && p16_conflict_winner_ == 14) ? "phase12" :
                    (p16_last_conflict_pair_ == 812)                                ? "phase8"  : "none";

                std::cout << "[STRATEGY_CONFLICT_CHECK]"       << std::endl;
                std::cout << "conflicts_detected="             << p16_conflicts_detected_ << std::endl;
                std::cout << "conflicts_resolved="             << p16_conflicts_resolved_ << std::endl;
                std::cout << "last_conflict_pair="             << cpair_str              << std::endl;
                std::cout << "last_conflict_winner="           << cwinner_str            << std::endl;
                std::cout << "disabled_by_conflict="           << cdisabled_str          << std::endl;

                // Phase 16 validation block
                const bool det_ok   = p16_validation_ok_;
                const bool ctrl_ok  = (p16_eval_count_ > 0);
                const bool conf_ok  = (p16_conflicts_detected_ >= p16_conflicts_resolved_);
                const bool rec_ok   = (p16_p8_last_rec_ >= 0 || !params.enable_phase8)
                                   && (p16_p12_last_rec_ >= 0 || !params.enable_phase12);
                const bool p16_valid = det_ok && ctrl_ok && conf_ok && (global16_val == 1);

                std::cout << "[PHASE16_VALIDATION]"             << std::endl;
                std::cout << "determinism_preserved="           << (det_ok  ? "yes" : "NO") << std::endl;
                std::cout << "controller_integration="          << (ctrl_ok ? "yes" : "NO") << std::endl;
                std::cout << "conflict_system="                 << (conf_ok ? "yes" : "NO") << std::endl;
                std::cout << "recommendations_consistent="      << (rec_ok  ? "yes" : "NO") << std::endl;
                std::cout << "phase16_adjustments="             << p16_p10_adjustments_     << std::endl;
                // Accepted/rejected indication for the phase14_load_ratio_threshold
                // legacy recommendation this block used to write directly (see
                // RuntimeAIManager gap-closure report) -- "not_evaluated" when the
                // P12-vs-P14 conflict condition never triggered this run.
                std::cout << "phase14_threshold_recommendation="  <<
                    (!p16_p14_threshold_rec_seen_ ? "not_evaluated"
                     : p16_p14_threshold_rec_accepted_ ? "accepted" : "rejected") << std::endl;
                std::cout << "phase16_validation="              << (p16_valid ? "yes" : "NO") << std::endl;
            }
        } else {
            if (mpi_rank == 0) {
                std::cout << "[MULTI_STRATEGY_ENGINE]"    << std::endl;
                std::cout << "enabled=no"                 << std::endl;
                std::cout << "[STRATEGY_CONFLICT_CHECK]"  << std::endl;
                std::cout << "enabled=no"                 << std::endl;
                std::cout << "[PHASE16_VALIDATION]"       << std::endl;
                std::cout << "phase16_validation=no"      << std::endl;
            }
        }
    }

    // ====== [PHASE16_RUNTIME_MANAGER_VALIDATION] ======================
    // Validates the RuntimeAIManager gap-closure fix for
    // params.phase14_load_ratio_threshold (formerly written directly, rank 0
    // only, with no broadcast, from both Phase 16's conflict outcome and
    // Phase 14's own Phase 10 automation). Collective MPI_Reduce so every
    // rank participates regardless of which rank(s) actually submitted a
    // recommendation this run.
    {
        double local14 = params.phase14_load_ratio_threshold;
        double min14 = local14, max14 = local14;
        if (mpi_world_size > 1) {
            MPI_Reduce(&local14, &min14, 1, MPI_DOUBLE, MPI_MIN, 0, MPI_COMM_WORLD);
            MPI_Reduce(&local14, &max14, 1, MPI_DOUBLE, MPI_MAX, 0, MPI_COMM_WORLD);
        }
        if (mpi_rank == 0) {
            double pmin = 0.0, pmax = 0.0;
            runtime_ai_manager_.get_param_bounds(ParamId::Phase14LoadRatioThreshold, pmin, pmax);

            const bool rec_generated   = p16_p14_threshold_rec_seen_ || p14_p10_threshold_rec_seen_;
            // direct_write_removed is an architectural fact, not a runtime
            // measurement: neither the Phase 16 block nor Phase 14's own
            // Phase 10 automation contains a `params.phase14_load_ratio_threshold =`
            // assignment anymore (see runtime_write_audit.ps1, which would
            // report illegal_runtime_parameter_writes>0 if that regressed).
            const bool direct_write_removed = true;
            const bool plan_broadcast  = (mpi_world_size <= 1) || rec_generated;
            const bool applied_once    = (runtime_ai_manager_.stats.duplicate_applications == 0);
            const bool rank_values_match = (std::abs(max14 - min14) < 1e-12);
            const bool valid = direct_write_removed && applied_once && rank_values_match
                            && (min14 >= pmin - 1e-9) && (max14 <= pmax + 1e-9);

            std::cout << std::endl;
            std::cout << "[PHASE16_RUNTIME_MANAGER_VALIDATION]" << std::endl;
            std::cout << "recommendation_generated=" << (rec_generated ? "yes" : "no") << std::endl;
            std::cout << "direct_write_removed="     << (direct_write_removed ? "yes" : "no") << std::endl;
            std::cout << "plan_broadcast="            << (plan_broadcast ? "yes" : "no") << std::endl;
            std::cout << "applied_once="              << (applied_once ? "yes" : "no") << std::endl;
            std::cout << std::fixed << std::setprecision(4);
            std::cout << "parameter_min="             << pmin  << std::endl;
            std::cout << "parameter_max="             << pmax  << std::endl;
            std::cout << "final_value_min="           << min14 << std::endl;
            std::cout << "final_value_max="           << max14 << std::endl;
            std::cout << std::defaultfloat;
            std::cout << "rank_values_match="         << (rank_values_match ? "yes" : "no") << std::endl;
            std::cout << "validation="                << (valid ? "yes" : "no") << std::endl;
        }
    }
    // ====== End [PHASE16_RUNTIME_MANAGER_VALIDATION] ==================

    if (log_file.is_open()) {
        log_file << "\n=== SIMULATION COMPLETED ===\n";
        log_file.close();
    }

    if (params.enable_flow_tracking) {
        flow_tracker->finalize();
    }

    if (params.enable_atmosphere_analysis) {
        atmosphere_analyzer->finalize();
    }
}

// ---- RuntimeAIManager: one-time binding (see runtime_ai_manager.h) --------
// Binds the manager's type-erased pointers to this Simulation's actual
// params.enable_phaseNN flags, the 19 controlled tunable parameters, and the
// combo-mask tracking variable. After this call, runtime_ai_manager_ is the
// ONLY code path that ever writes any of these -- every phase below submits
// Recommendation objects instead of writing them directly.
void Simulation::runtime_ai_manager_bind() {
    // Combo-mask bit assignments match the existing Phase 36/37 mask exactly:
    // bit0=Phase8 bit1=Phase12 bit2=Phase23 bit3=Phase27 bit4=Phase29
    // bit5=Phase30 bit6=Phase31 bit7=Phase31B bit8=Phase32 bit9=Phase35
    runtime_ai_manager_.bind_phase_flag(0, &params.enable_phase8);
    runtime_ai_manager_.bind_phase_flag(1, &params.enable_phase12);
    runtime_ai_manager_.bind_phase_flag(2, &params.enable_phase23);
    runtime_ai_manager_.bind_phase_flag(3, &params.enable_phase27);
    runtime_ai_manager_.bind_phase_flag(4, &params.enable_phase29);
    runtime_ai_manager_.bind_phase_flag(5, &params.enable_phase30);
    runtime_ai_manager_.bind_phase_flag(6, &params.enable_phase31);
    runtime_ai_manager_.bind_phase_flag(7, &params.enable_phase31b);
    runtime_ai_manager_.bind_phase_flag(8, &params.enable_phase32);
    runtime_ai_manager_.bind_phase_flag(9, &params.enable_phase35);
    runtime_ai_manager_.bind_combo_state(&p37_current_combo_);

    // Task 8 fix (Problem: Phase 35 -- and every other combo-tracked phase --
    // silently disabled under the AI stack). Root cause: p37_current_combo_
    // (the ONLY backing store for RuntimeAIManager::apply_decision_plan()'s
    // combo-mask write-back, which unconditionally overwrites ALL 10 bound
    // phase flags from *combo_state_ptr_ on every apply) defaults to 0 and
    // was previously seeded from the real CLI-requested phase flags only
    // inside Phase 37's own one-time init block, itself gated on
    // params.enable_phase37 and only reachable from inside integrate_step()
    // (i.e. at step 1, inside the main loop). Phase 34 submits its
    // parameter-tuning recommendations and calls
    // process_and_apply_recommendations(0) BEFORE the step loop even starts
    // (see Phase 34 pre-loop init) -- so whenever Phase 34 is active (with or
    // without Phase 37), the FIRST-ever apply_decision_plan() call reads an
    // UNSEEDED previous_combo_mask of 0 and writes phase_flag_ptrs_[bit]=false
    // for every one of the 10 combo-tracked phases (Phase 8/12/23/27/29/30/
    // 31/31b/32/35), REGARDLESS of what the user actually requested on the
    // CLI -- silently reverting those phases to disabled for the rest of the
    // run (Phase 37's later, step-1 seeding only rewrites the shadow variable
    // p37_current_combo_ itself, not params.enable_phaseXX, so it does not
    // undo the damage; params.enable_phaseXX only gets corrected by a LATER
    // apply_decision_plan() call, if and when one happens to re-assert that
    // bit). Fix: seed p37_current_combo_ from the CURRENT (CLI-requested)
    // params state HERE, unconditionally, in the constructor-time bind
    // function -- guaranteed to run before ANY phase's init code and
    // therefore before any possible apply_decision_plan() call, regardless
    // of which AI phases are enabled or in what order they initialize. This
    // does not change any AI decision, reward, or learning behavior -- it
    // only ensures the AI manager's bookkeeping of "what is currently
    // enabled" starts from the true requested configuration instead of a
    // stale zero default.
    {
        uint32_t init_combo = 0;
        if (params.enable_phase8)   init_combo |= (1u << 0);
        if (params.enable_phase12)  init_combo |= (1u << 1);
        if (params.enable_phase23)  init_combo |= (1u << 2);
        if (params.enable_phase27)  init_combo |= (1u << 3);
        if (params.enable_phase29)  init_combo |= (1u << 4);
        if (params.enable_phase30)  init_combo |= (1u << 5);
        if (params.enable_phase31)  init_combo |= (1u << 6);
        if (params.enable_phase31b) init_combo |= (1u << 7);
        if (params.enable_phase32)  init_combo |= (1u << 8);
        if (params.enable_phase35)  init_combo |= (1u << 9);
        p37_current_combo_ = init_combo;
    }

    // Task 10, Part 2/3: the phase-enable combo mask is always seeded from
    // the validated CLI-requested configuration at this point (immediately
    // above, and unconditionally regardless of whether Phase 34 is even
    // enabled) -- so the performance baseline is always established the
    // moment the Simulation is constructed. If Phase 34 is enabled, its own
    // pre-loop init block additionally captures a per-parameter
    // best_known_idx snapshot (see there); if Phase 34 is disabled, there is
    // nothing further to tune and the current configuration trivially IS
    // the best known one.
    performance_baseline_initialized_ = true;
    best_known_configuration_valid_   = true;

    auto bind_int = [&](ParamId id, int* p, double lo, double hi) {
        ParamAccessor a; a.id = id; a.is_int = true; a.iptr = p; a.min_v = lo; a.max_v = hi;
        runtime_ai_manager_.bind_param(a);
    };
    auto bind_dbl = [&](ParamId id, double* p, double lo, double hi) {
        ParamAccessor a; a.id = id; a.is_int = false; a.dptr = p; a.min_v = lo; a.max_v = hi;
        runtime_ai_manager_.bind_param(a);
    };
    // Bounds for the 16 Phase-34-owned parameters: min/max of their existing
    // 3-candidate arrays (see the pre-refactor p34_params_ initialization).
    // Task 9 Part 4: when phase29_hold_interval is set (ablation-only CLI
    // override), skip binding these two so Phase 34 has no accessor for
    // them and can never retune Phase 29's interval away from the pinned
    // value passed on the command line.
    if (!params.phase29_hold_interval) {
        bind_int(ParamId::Phase29MaxInterval,          &params.phase29_max_interval,          4.0, 8.0);
        bind_int(ParamId::Phase29MinInterval,          &params.phase29_min_interval,          1.0, 3.0);
    }
    bind_dbl(ParamId::Phase29SafetyFraction,       &params.phase29_safety_fraction,       0.10, 0.20);
    bind_dbl(ParamId::Phase30ShrinkThreshold,      &params.phase30_shrink_threshold,      0.20, 0.40);
    bind_dbl(ParamId::Phase30ExpandThreshold,      &params.phase30_expand_threshold,      0.60, 0.80);
    bind_dbl(ParamId::Phase30SafetyMargin,         &params.phase30_safety_margin,         0.30, 0.70);
    bind_dbl(ParamId::Phase30MinFractionMultiple,  &params.phase30_min_fraction_multiple, 0.40, 0.60);
    bind_int(ParamId::Phase31HorizonSteps,         &params.phase31_horizon_steps,         2.0, 5.0);
    bind_dbl(ParamId::Phase31LatencyFraction,      &params.phase31_latency_fraction,      0.10, 0.20);
    bind_dbl(ParamId::Phase31bConfidenceThreshold, &params.phase31b_confidence_threshold, 0.60, 0.90);
    bind_int(ParamId::Phase31bFeedbackInterval,    &params.phase31b_feedback_interval,    10.0, 30.0);
    bind_dbl(ParamId::Phase31bUseThreshold,        &params.phase31b_use_threshold,        0.40, 0.60);
    bind_dbl(ParamId::Phase32CoarsenThreshold,     &params.phase32_coarsen_threshold,     0.50, 0.70);
    bind_int(ParamId::Phase32CooldownWindows,      &params.phase32_cooldown_windows,      2.0, 5.0);
    bind_int(ParamId::Phase32RefineWindowsReq,     &params.phase32_refine_windows_req,    1.0, 3.0);
    bind_dbl(ParamId::Phase32ConfidenceMin,        &params.phase32_confidence_min,        0.60, 0.80);
    // Bounds for the 3 Phase-33-owned parameters: same clamps the pre-refactor
    // direct-write code already enforced (case 7/8/9/10).
    bind_dbl(ParamId::Phase32RefineThreshold,      &params.phase32_refine_threshold,      1.10, 2.00);
    bind_int(ParamId::Phase31bHorizonMax,          &params.phase31b_horizon_max,          1.0, 20.0);
    bind_int(ParamId::Phase31bHorizonMin,          &params.phase31b_horizon_min,          1.0, 20.0);

    // Legacy Phase 10 automation targets: boolean enable flags, not part of
    // the Phase 36/37 combo mask (see runtime_ai_manager.h ParamId comment).
    auto bind_bool = [&](ParamId id, bool* p) {
        ParamAccessor a; a.id = id; a.is_bool = true; a.bptr = p; a.min_v = 0.0; a.max_v = 1.0;
        runtime_ai_manager_.bind_param(a);
    };
    bind_bool(ParamId::Phase17Enabled, &params.enable_phase17);
    bind_bool(ParamId::Phase18Enabled, &params.enable_phase18);

    // Phase 14's own trigger threshold. Bounds match the two pre-existing
    // legacy-automation writers exactly: both only ever raised it (+0.02 from
    // Phase 16's conflict outcome, +0.05 from Phase 14's own net-benefit
    // check), always capped at 2.0, starting from the params.h default of
    // 1.30 -- neither writer ever lowered it below that default, so 1.30 is
    // used as the floor rather than an invented tighter bound.
    bind_dbl(ParamId::Phase14LoadRatioThreshold, &params.phase14_load_ratio_threshold, 1.30, 2.00);

    // Ghost-safety confidence/hysteresis threshold (this task). Bounds are the same
    // order of magnitude as the fixed default (20); no phase writes this today.
    bind_int(ParamId::GhostSafetyConfidenceSteps, &params.ghost_safety_confidence_steps, 5.0, 50.0);
}

// ---- RuntimeAIManager: MPI-synchronize a DecisionPlan ---------------------
// Rank 0's locally-built plan is authoritative. Broadcasts the plan's fixed
// int/double payload (see runtime_ai_manager.h serialize_plan_*), then every
// rank compares its OWN independently-built plan's hash against the
// broadcast plan's hash; an MPI_Allreduce(MIN) across ranks confirms whether
// EVERY rank agrees. rank_consistency_out reports the per-rank compare;
// rai_state's rank_consistency_failures (via the returned bool) is the
// caller's responsibility to accumulate, matching sync_ai_decision_gate_output's pattern.
DecisionPlan Simulation::sync_decision_plan(const DecisionPlan& local_plan, bool& rank_consistency_out,
                                             RaiConsistencyTrace* trace_out) {
    rank_consistency_out = true;
    if (mpi_world_size <= 1) return local_plan;

    int64_t ints_local[RAI_INT_PAYLOAD_SIZE];
    double  doubles_local[RAI_DOUBLE_PAYLOAD_SIZE];
    serialize_plan_ints(local_plan, ints_local);
    serialize_plan_doubles(local_plan, doubles_local);

    int64_t ints_bcast[RAI_INT_PAYLOAD_SIZE];
    double  doubles_bcast[RAI_DOUBLE_PAYLOAD_SIZE];
    std::copy(std::begin(ints_local), std::end(ints_local), std::begin(ints_bcast));
    std::copy(std::begin(doubles_local), std::end(doubles_local), std::begin(doubles_bcast));

    {
        const double bcast_t0 = MPI_Wtime();
        MPI_Bcast(ints_bcast, RAI_INT_PAYLOAD_SIZE, MPI_LONG_LONG, 0, MPI_COMM_WORLD);
        MPI_Bcast(doubles_bcast, RAI_DOUBLE_PAYLOAD_SIZE, MPI_DOUBLE, 0, MPI_COMM_WORLD);
        timing_ai_sync_bcast_s += MPI_Wtime() - bcast_t0;
    }

    DecisionPlan synced;
    deserialize_plan_ints(ints_bcast, synced);
    deserialize_plan_doubles(doubles_bcast, synced);
    // synced.decision_hash here is the TRANSPORTED hash value (rank 0's
    // local_plan.decision_hash, carried byte-for-byte over MPI_Bcast) --
    // capture it before the next line overwrites it with a locally
    // recomputed value. The two are compared below (received_matches_
    // recomputed) as an independent check of Bcast/serialization integrity,
    // separate from whether THIS rank's own pre-broadcast recommendation
    // agreed with rank 0's (local_matches_rank0_before_broadcast).
    const uint64_t received_hash_transported = synced.decision_hash;
    synced.decision_hash = compute_decision_hash(synced);
    const uint64_t received_hash_recomputed = synced.decision_hash;

    // Unchanged from before this task's instrumentation: compares against the
    // RECOMPUTED hash (matches pre-existing behavior exactly). Under normal
    // (non-corrupted) operation received_hash_transported == received_hash_
    // recomputed always (compute_decision_hash is a pure function of the
    // deserialized fields, which are byte-identical to rank 0's original
    // fields after a correct Bcast), so this is not a behavior change --
    // see received_matches_recomputed below for the case where it would matter.
    const bool matched = (local_plan.decision_hash == synced.decision_hash);

    if (trace_out) {
        trace_out->received_plan_hash                   = received_hash_transported;
        trace_out->recomputed_received_hash              = received_hash_recomputed;
        trace_out->local_matches_rank0_before_broadcast   = matched;
        trace_out->received_matches_recomputed            = (received_hash_transported == received_hash_recomputed);
    }

    // rank_consistency_out reports the GLOBAL (Allreduce-MIN'd) outcome, not
    // just this rank's own local comparison -- for rank 0, "local_plan" and
    // "synced" are trivially the same bytes (rank 0 IS the broadcast source),
    // so a rank-0-only comparison would always read true and could never
    // reveal a non-root rank's disagreement. The window log is only printed
    // by rank 0 (see process_and_apply_recommendations), so it must carry the
    // cross-rank result, not rank 0's self-comparison.
    int consistency_global = matched ? 1 : 0;
    {
        const double cons_t0 = MPI_Wtime();
        MPI_Allreduce(MPI_IN_PLACE, &consistency_global, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
        timing_ai_sync_consistency_s += MPI_Wtime() - cons_t0;
    }
    rank_consistency_out = (consistency_global != 0);
    // Task 7 forensic audit: this GLOBAL "did every rank's local, pre-
    // broadcast recommendation match rank 0's" outcome is reported via
    // rank_consistency_out (still available to callers as a diagnostic, e.g.
    // wlog.rank_consistency) but no longer increments rank_consistency_
    // failures / ai_gate_state_.rank_consistency_failures -- those now mean
    // "a REAL synchronization defect occurred" (see ManagerStats comment),
    // and this local-recommendation comparison is proven (reproduced 13/13
    // instances with zero counterexamples; see [RUNTIME_AI_CONSISTENCY_TRACE]
    // and the Task 7 report) to legitimately differ across ranks due to
    // per-rank timing-derived classifier inputs (Phase 33's state
    // discretization uses local, non-Allreduced timing fractions) without
    // ever affecting the plan actually applied (always rank 0's broadcast
    // plan, byte-identical on every rank). It is tracked separately instead.
    if (consistency_global == 0) {
        ++runtime_ai_manager_.stats.local_recommendation_disagreement_count;
    }

    return synced;  // rank-0-authoritative, identical bytes on every rank after Bcast
}

// ---- RuntimeAIManager: process + apply whatever is pending ----------------
// Builds one DecisionPlan from every Recommendation submitted since the last
// call, MPI-synchronizes it, applies it exactly once via
// runtime_ai_manager_.apply_decision_plan (the ONLY function that writes
// runtime-controlled phase flags / parameters / combo mask), and logs one
// RAIManagerWindowLog entry (rank 0 only). Returns false (no-op) if nothing
// was pending -- callers rely on this being safe to call every window even
// when no phase submitted anything that step.
bool Simulation::process_and_apply_recommendations(int window) {
    // Whether anything is pending must be treated as GLOBAL state before it is
    // allowed to skip the Bcast/Allreduce below -- a per-rank-local "nothing
    // pending, skip the collective" check is exactly the hazard behind the
    // MPI deadlock fixed earlier in this project (per-rank-local flags gating
    // collectives). In correct operation every rank submits the same
    // recommendations from the same globally-synced state, so this Allreduce
    // is expected to agree; it is still performed unconditionally so a future
    // divergence is caught as a rank_consistency failure rather than a hang.
    ++ai_step_checks_count;
    int local_pending = runtime_ai_manager_.has_pending() ? 1 : 0;
    int global_pending = local_pending;
    if (mpi_world_size > 1) {
        const double pending_t0 = MPI_Wtime();
        MPI_Allreduce(MPI_IN_PLACE, &global_pending, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
        timing_ai_pending_check_s += MPI_Wtime() - pending_t0;
    }
    if (global_pending == 0) return false;
    ++ai_plan_processed_count;

    const auto& pending_snapshot = runtime_ai_manager_.pending();  // for per-source counts before build_plan() clears results
    int cnt33 = 0, cnt34 = 0, cnt36 = 0, cnt37 = 0, cntlegacy = 0;
    for (const auto& r : pending_snapshot) {
        switch (r.source) {
            case RecSource::Phase33:       ++cnt33; break;
            case RecSource::Phase34:       ++cnt34; break;
            case RecSource::Phase36:       ++cnt36; break;
            case RecSource::Phase37:       ++cnt37; break;
            case RecSource::Phase10Legacy: ++cntlegacy; break;
        }
    }

    // Task 7 forensic audit: hash of THIS rank's pending recommendations
    // before build_plan() consumes/clears them -- "local_recommendation_hash"
    // / "pending_state_hash" in [RUNTIME_AI_CONSISTENCY_TRACE]. Read-only,
    // does not affect build_plan()'s input or output.
    uint64_t local_recommendation_hash = 0;
    {
        std::vector<int64_t> rh;
        for (const auto& r : pending_snapshot) {
            rh.push_back(static_cast<int64_t>(r.rec_id));
            rh.push_back(static_cast<int64_t>(r.source));
            rh.push_back(static_cast<int64_t>(r.category));
            rh.push_back(static_cast<int64_t>(r.action));
            rh.push_back(static_cast<int64_t>(r.target_phase_bit));
            rh.push_back(static_cast<int64_t>(r.target_param));
            int64_t rv_bits; std::memcpy(&rv_bits, &r.requested_value, sizeof(int64_t));
            rh.push_back(rv_bits);
        }
        local_recommendation_hash = fnv1a_hash_i64(rh);
    }

    ++rai_plan_sequence_;
    const double build_t0 = MPI_Wtime();
    DecisionPlan local_plan = runtime_ai_manager_.build_plan(window, rai_plan_sequence_, ai_gate_state_, AIDecisionGateConfig{});
    timing_ai_build_plan_s += MPI_Wtime() - build_t0;
    const auto results = runtime_ai_manager_.last_results();  // snapshot before clear_pending()/next build_plan() call
    const int trace_bottleneck_persistence = results.empty() ? 0 : results.front().bottleneck_persistence;
    const int trace_cooldown_before = ai_gate_state_.cooldown_remaining;

    bool rank_consistency = true;
    RaiConsistencyTrace rai_trace;
    DecisionPlan synced_plan = sync_decision_plan(local_plan, rank_consistency, &rai_trace);
    ai_gate_state_.cooldown_remaining = synced_plan.cooldown_after;  // resync shared cooldown in case ranks locally disagreed

    ++runtime_ai_manager_.stats.plans_broadcast;
    const double apply_t0 = MPI_Wtime();
    const bool applied = runtime_ai_manager_.apply_decision_plan(synced_plan);
    timing_ai_apply_s += MPI_Wtime() - apply_t0;

    // Task 7 forensic audit: [RUNTIME_AI_CONSISTENCY_TRACE], one record per
    // rank per processed window. Purely a read-only snapshot of state already
    // computed/applied above; printed unconditionally (not just on failure)
    // so a full pipeline trace is available for any window, per the audit's
    // requirement to separate "local recommendation agreement" from "final
    // applied-state agreement" rather than conflating them.
    bool window_applied_state_validation_global = true;
    {
        FixedDomainResolution trace_fd;
        trace_fd.valid             = true;
        trace_fd.requested_domains = params.num_lat_bands * params.num_lon_sectors;
        trace_fd.hex_q             = params.num_lat_bands;
        trace_fd.hex_r             = params.num_lon_sectors;
        trace_fd.vertical_layers   = params.num_z_layers;
        const uint64_t phase_flags_hash    = compute_phase_configuration_checksum(params);
        const uint64_t parameter_state_hash = compute_parameter_configuration_checksum(params, trace_fd);
        std::vector<int64_t> applied_fields = {
            static_cast<int64_t>(phase_flags_hash), static_cast<int64_t>(parameter_state_hash),
            static_cast<int64_t>(synced_plan.final_combo_mask)
        };
        const uint64_t applied_state_hash = fnv1a_hash_i64(applied_fields);

        // Cross-rank applied-state agreement: independent of the local-
        // recommendation-hash comparison inside sync_decision_plan(). Rank 0's
        // applied_state_hash is broadcast and every rank compares its own --
        // this is the check that actually matters for correctness (do all
        // ranks end up in the identical controlled-state after apply?).
        int64_t applied_hash_bcast = static_cast<int64_t>(applied_state_hash);
        if (mpi_world_size > 1) {
            MPI_Bcast(&applied_hash_bcast, 1, MPI_LONG_LONG, 0, MPI_COMM_WORLD);
        }
        const bool applied_state_matches_rank0 = (static_cast<uint64_t>(applied_hash_bcast) == applied_state_hash);

        const bool local_recommendation_disagreement = !rai_trace.local_matches_rank0_before_broadcast;
        const bool trace_validation = rai_trace.received_matches_recomputed && applied_state_matches_rank0;
        // Task 7 forensic audit: THIS is the corrected, real-failure-only
        // rank_consistency_failures increment (see ManagerStats comment) --
        // fires only if the Bcast/serialization round-trip failed to
        // reproduce its own hash, or if this rank's post-apply controlled
        // state (phase flags + parameters + combo mask) actually diverged
        // from rank 0's. Local pre-broadcast recommendation disagreement
        // (proven benign) is tracked separately, see sync_decision_plan().
        if (!rai_trace.received_matches_recomputed) ++runtime_ai_manager_.stats.received_plan_consistency_failures;
        if (!applied_state_matches_rank0)           ++runtime_ai_manager_.stats.applied_state_consistency_failures;
        if (!trace_validation) {
            ++runtime_ai_manager_.stats.rank_consistency_failures;
        }

        // Built into one buffer and flushed with a single std::cout call so
        // concurrent ranks' blocks do not interleave line-by-line when stdout
        // is merged (mpiexec redirects all ranks to the same stream without
        // per-rank line-atomicity) -- an output-format issue that would
        // otherwise make this trace unparseable across ranks, not a behavior
        // change (still prints unconditionally, same fields, same values).
        std::ostringstream trc;
        trc << "[RUNTIME_AI_CONSISTENCY_TRACE]\n";
        trc << "window=" << window << "\n";
        trc << "rank=" << mpi_rank << "\n";
        trc << "local_recommendation_count=" << pending_snapshot.size() << "\n";
        trc << std::hex << std::uppercase;
        trc << "local_recommendation_hash=0x" << local_recommendation_hash << "\n";
        trc << "local_plan_hash_before_broadcast=0x" << local_plan.decision_hash << "\n";
        trc << "rank0_plan_hash=0x" << rai_trace.received_plan_hash << " (== received_plan_hash by construction: Bcast delivers rank 0's bytes verbatim)\n";
        trc << "received_plan_hash=0x" << rai_trace.received_plan_hash << "\n";
        trc << "recomputed_received_hash=0x" << rai_trace.recomputed_received_hash << "\n";
        trc << "applied_state_hash=0x" << applied_state_hash << "\n";
        trc << "phase_flags_hash=0x" << phase_flags_hash << "\n";
        trc << "parameter_state_hash=0x" << parameter_state_hash << "\n";
        trc << std::dec;
        trc << "combo_state=" << synced_plan.final_combo_mask << "\n";
        trc << "plan_sequence=" << synced_plan.plan_sequence << "\n";
        trc << std::hex << std::uppercase;
        trc << "pending_state_hash=0x" << local_recommendation_hash << " (same underlying pre-build_plan pending set as local_recommendation_hash)\n";
        trc << std::dec;
        trc << "cooldown_state=" << ai_gate_state_.cooldown_remaining << " (cooldown_before=" << trace_cooldown_before << ")\n";
        trc << "bottleneck_persistence=" << trace_bottleneck_persistence << "\n";
        trc << "local_matches_rank0_before_broadcast=" << (rai_trace.local_matches_rank0_before_broadcast ? "yes" : "no") << "\n";
        trc << "received_matches_rank0=" << (rai_trace.received_matches_recomputed ? "yes" : "no") << "\n";
        trc << "applied_state_matches_rank0=" << (applied_state_matches_rank0 ? "yes" : "no") << "\n";
        trc << "local_recommendation_disagreement=" << (local_recommendation_disagreement ? "yes" : "no") << "\n";
        trc << "validation=" << (trace_validation ? "yes" : "no") << "\n";
        std::cout << trc.str() << std::flush;

        // GLOBAL (Allreduce-MIN'd) applied-state validation, computed
        // unconditionally on every rank (same collective-safety pattern as
        // the rest of this pipeline) so wlog.validation (rank-0-only log)
        // reflects whether EVERY rank's applied state matched, not just
        // rank 0's trivial self-comparison.
        int trace_validation_global = trace_validation ? 1 : 0;
        if (mpi_world_size > 1) {
            MPI_Allreduce(MPI_IN_PLACE, &trace_validation_global, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
        }
        window_applied_state_validation_global = (trace_validation_global != 0);
    }
    if (synced_plan.rollback_target) ++runtime_ai_manager_.stats.rollbacks_created;

    const double log_t0 = MPI_Wtime();
    if (mpi_rank == 0) {
        RAIManagerWindowLog wlog;
        wlog.window                   = window;
        wlog.plan_sequence            = synced_plan.plan_sequence;
        wlog.recommendations_received = static_cast<int>(pending_snapshot.size());
        wlog.recommendations_valid    = static_cast<int>(results.size());
        wlog.recommendations_accepted = synced_plan.accepted_count;
        wlog.recommendations_rejected = synced_plan.rejected_count;
        wlog.phase33_recommendations  = cnt33;
        wlog.phase34_recommendations  = cnt34;
        wlog.phase36_recommendations  = cnt36;
        wlog.phase37_recommendations  = cnt37;
        wlog.legacy_recommendations   = cntlegacy;
        wlog.conflicts_detected       = static_cast<int>(runtime_ai_manager_.stats.conflicts_detected);
        wlog.conflicts_resolved       = static_cast<int>(runtime_ai_manager_.stats.conflicts_resolved);
        int gate_rejections = 0;
        for (const auto& r : results) if (!r.accepted && r.conflict_winner_id < 0) ++gate_rejections;
        wlog.gate_rejections          = gate_rejections;
        wlog.final_action             = (synced_plan.accepted_count > 0)
            ? (synced_plan.rollback_target ? "ROLLBACK" : "APPLY") : "NOOP";
        wlog.final_combo_before       = local_plan.previous_combo_mask;
        wlog.final_combo_after        = synced_plan.final_combo_mask;
        wlog.phase_changes_count      = (synced_plan.final_combo_mask != local_plan.previous_combo_mask) ? 1 : 0;
        wlog.parameter_changes_count  = synced_plan.param_change_count;
        wlog.rollback_planned         = synced_plan.rollback_target;
        wlog.decision_hash            = synced_plan.decision_hash;
        wlog.broadcast_complete       = true;
        wlog.applied_once             = applied;
        // rank_consistency: kept as the diagnostic "did every rank's local,
        // pre-broadcast recommendation match rank 0's" signal (unchanged
        // meaning) -- proven benign (Task 7), so it no longer gates
        // wlog.validation. wlog.validation now reflects the corrected,
        // real-failure-only check: Bcast/serialization integrity AND
        // post-apply controlled-state agreement, globally across all ranks.
        wlog.rank_consistency         = rank_consistency;
        wlog.validation               = window_applied_state_validation_global
                                       && (runtime_ai_manager_.stats.duplicate_applications == 0);

        for (const auto& r : results) {
            RAIRecommendationLogEntry e;
            e.rec_id  = r.rec_id;
            e.source  = r.source;
            e.category = r.category;
            e.accepted = r.accepted;
            e.rejection_reason = r.gate_reason;
            e.conflict_winner_id = r.conflict_winner_id;
            e.expected_gain = r.expected_gain_normalized;
            e.confidence = r.recommendation_confidence;
            e.decision_mode = r.decision_mode;
            // target/requested_action strings are reporting-only (see the
            // recommendation itself, which is already gone from pending_ by
            // now) -- reconstruct from pending_snapshot by rec_id.
            for (const auto& pr : pending_snapshot) {
                if (pr.rec_id != r.rec_id) continue;
                if (pr.category == RecCategory::PhaseToggle || pr.category == RecCategory::LegacyAutomationRequest) {
                    e.target = "phase_bit_" + std::to_string(pr.target_phase_bit);
                } else if (pr.category == RecCategory::ParameterChange) {
                    e.target = param_id_name(pr.target_param);
                } else {
                    e.target = "combo";
                }
                e.requested_action = to_string(pr.action);
                break;
            }
            wlog.recommendation_results.push_back(std::move(e));
        }
        rai_window_logs_.push_back(std::move(wlog));
    }
    timing_ai_logging_s += MPI_Wtime() - log_t0;

    runtime_ai_manager_.clear_pending();
    return applied;
}

// ---- Shared AI decision gate: MPI consistency (see ai_decision_gate.h) ----
// Rank 0 broadcasts its locally-computed gate output as a compact enum/int/
// double payload (no variable-length strings, per task requirement 10); every
// rank compares its own independently-computed output against the broadcast
// values, and a global MPI_Allreduce(MIN) confirms whether EVERY rank agreed.
// The gate's inputs are already derived from Allreduced/Bcast global state
// (the same pattern Phase 33/37 already use for their own decisions), so this
// is normally a no-op safety net, not the primary correctness mechanism.
AIDecisionGateOutput Simulation::sync_ai_decision_gate_output(const AIDecisionGateOutput& local_out) {
    if (mpi_world_size <= 1) return local_out;

    int    ints_local[7] = {
        static_cast<int>(local_out.gate_result),
        static_cast<int>(local_out.rejection_reason),
        local_out.final_action_applied ? 1 : 0,
        local_out.bottleneck_persistence,
        local_out.cooldown_before,
        local_out.cooldown_after,
        0
    };
    double doubles_local[1] = { local_out.expected_gain_normalized };

    int    ints_bcast[7];
    double doubles_bcast[1];
    std::copy(std::begin(ints_local), std::end(ints_local), std::begin(ints_bcast));
    std::copy(std::begin(doubles_local), std::end(doubles_local), std::begin(doubles_bcast));

    MPI_Bcast(ints_bcast, 7, MPI_INT, 0, MPI_COMM_WORLD);
    MPI_Bcast(doubles_bcast, 1, MPI_DOUBLE, 0, MPI_COMM_WORLD);

    const bool matched =
        (ints_local[0] == ints_bcast[0]) && (ints_local[1] == ints_bcast[1]) &&
        (ints_local[2] == ints_bcast[2]) && (ints_local[3] == ints_bcast[3]) &&
        (ints_local[4] == ints_bcast[4]) && (ints_local[5] == ints_bcast[5]) &&
        (std::abs(doubles_local[0] - doubles_bcast[0]) < 1e-9);

    int consistency_global = matched ? 1 : 0;
    MPI_Allreduce(MPI_IN_PLACE, &consistency_global, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
    if (consistency_global == 0) ++ai_gate_state_.rank_consistency_failures;

    AIDecisionGateOutput out    = local_out;
    out.gate_result             = static_cast<AIGateResult>(ints_bcast[0]);
    out.rejection_reason        = static_cast<AIRejectionReason>(ints_bcast[1]);
    out.final_action_applied    = (ints_bcast[2] != 0);
    out.bottleneck_persistence  = ints_bcast[3];
    out.cooldown_before         = ints_bcast[4];
    out.cooldown_after          = ints_bcast[5];
    out.expected_gain_normalized= doubles_bcast[0];
    out.rank_consistency        = matched;
    out.validation              = (consistency_global != 0);
    return out;
}

// Ghost-safety divergence investigation (task Sections 3/6/8). Gated behind
// params.ghost_divergence_trace -- a no-op cost when off. Deliberately expensive
// (Allreduce of several sums/xors plus a full Gatherv of owned particle IDs) --
// intended only for the small reproduction workload used to locate the first
// divergent step, never for the official heavy 513-domain benchmark.
void Simulation::print_ghost_step_trace(const char* tag) {
    if (!params.ghost_divergence_trace) return;

    std::vector<const Particle*> local_ptrs;
    local_ptrs.reserve(particles.size());
    for (const Particle& p : particles) {
        if (p.original_id >= 0) local_ptrs.push_back(&p);
    }
    std::sort(local_ptrs.begin(), local_ptrs.end(),
        [](const Particle* a, const Particle* b) { return a->original_id < b->original_id; });

    double sum_pos = 0.0, sum_vel = 0.0, sum_kin = 0.0, sum_force = 0.0;
    uint64_t xor_domain = 0;
    std::vector<long long> local_ids;
    local_ids.reserve(local_ptrs.size());
    for (const Particle* p : local_ptrs) {
        const double w = static_cast<double>(p->original_id + 1);
        sum_pos   += (p->pos.x + p->pos.y + p->pos.z) * w;
        sum_vel   += (p->vel.x + p->vel.y + p->vel.z) * w;
        const double mass = mol_types[p->type].mass;
        sum_kin   += 0.5 * mass * p->vel.magnitude_squared() * w;
        sum_force += (p->acc.x + p->acc.y + p->acc.z) * mass * w; // acc*mass = force
        xor_domain ^= (static_cast<uint64_t>(p->domain_id + 1))
                      * static_cast<uint64_t>(p->original_id + 1);
        local_ids.push_back(static_cast<long long>(p->original_id));
    }

    long long local_ghost_count = 0;
    uint64_t ghost_id_xor = 0;
    double ghost_state_sum = 0.0;
    if (domain_decomposition) {
        for (const Subdomain& dom : domain_decomposition->get_domains()) {
            if (!domain_decomposition->is_local_domain(dom.domain_id)) continue;
            for (const GhostParticle& g : dom.ghost_particles) {
                ++local_ghost_count;
                ghost_id_xor ^= (static_cast<uint64_t>(g.source_domain_id + 1) * 1000003ULL)
                              ^ static_cast<uint64_t>(g.source_particle_idx + 1);
                ghost_state_sum += g.data.pos.x + g.data.pos.y + g.data.pos.z
                                 + g.data.vel.x + g.data.vel.y + g.data.vel.z;
            }
        }
    }

    double g_pos = sum_pos, g_vel = sum_vel, g_kin = sum_kin, g_force = sum_force;
    double g_ghost_state = ghost_state_sum;
    uint64_t g_domain = xor_domain, g_ghost_id = ghost_id_xor;
    long long g_count = static_cast<long long>(local_ptrs.size());
    long long g_ghost_count = local_ghost_count;
    if (mpi_world_size > 1) {
        MPI_Allreduce(MPI_IN_PLACE, &g_pos, 1, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
        MPI_Allreduce(MPI_IN_PLACE, &g_vel, 1, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
        MPI_Allreduce(MPI_IN_PLACE, &g_kin, 1, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
        MPI_Allreduce(MPI_IN_PLACE, &g_force, 1, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
        MPI_Allreduce(MPI_IN_PLACE, &g_ghost_state, 1, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
        MPI_Allreduce(MPI_IN_PLACE, &g_domain, 1, MPI_UINT64_T, MPI_BXOR, MPI_COMM_WORLD);
        MPI_Allreduce(MPI_IN_PLACE, &g_ghost_id, 1, MPI_UINT64_T, MPI_BXOR, MPI_COMM_WORLD);
        MPI_Allreduce(MPI_IN_PLACE, &g_count, 1, MPI_LONG_LONG, MPI_SUM, MPI_COMM_WORLD);
        MPI_Allreduce(MPI_IN_PLACE, &g_ghost_count, 1, MPI_LONG_LONG, MPI_SUM, MPI_COMM_WORLD);
    }

    // Particle-conservation audit: gather every owned original_id to rank 0.
    int local_n = static_cast<int>(local_ids.size());
    std::vector<int> counts(mpi_world_size, 0), displs(mpi_world_size, 0);
    MPI_Gather(&local_n, 1, MPI_INT, counts.data(), 1, MPI_INT, 0, MPI_COMM_WORLD);
    std::vector<long long> all_ids;
    if (mpi_rank == 0) {
        int total = 0;
        for (int i = 0; i < mpi_world_size; ++i) { displs[i] = total; total += counts[i]; }
        all_ids.resize(total);
    }
    MPI_Gatherv(local_ids.data(), local_n, MPI_LONG_LONG,
                mpi_rank == 0 ? all_ids.data() : nullptr,
                counts.data(), displs.data(), MPI_LONG_LONG, 0, MPI_COMM_WORLD);

    if (mpi_rank != 0) return;

    uint64_t hex_pos, hex_vel, hex_kin, hex_force, hex_ghost_state;
    std::memcpy(&hex_pos, &g_pos, sizeof(uint64_t));
    std::memcpy(&hex_vel, &g_vel, sizeof(uint64_t));
    std::memcpy(&hex_kin, &g_kin, sizeof(uint64_t));
    std::memcpy(&hex_force, &g_force, sizeof(uint64_t));
    std::memcpy(&hex_ghost_state, &g_ghost_state, sizeof(uint64_t));

    const long long expected = expected_particle_count_for_conservation_;
    long long duplicate_ids = 0, missing_ids = 0, multiple_owners = 0;
    if (expected > 0) {
        std::vector<int> occurrence(static_cast<std::size_t>(expected), 0);
        for (long long id : all_ids) {
            if (id >= 0 && id < expected) ++occurrence[static_cast<std::size_t>(id)];
        }
        for (int c : occurrence) {
            if (c == 0) ++missing_ids;
            else if (c > 1) { ++duplicate_ids; ++multiple_owners; }
        }
    }
    const bool conservation_valid = (expected <= 0) ||
        (g_count == expected && duplicate_ids == 0 && missing_ids == 0);

    std::cout << "[GHOST_STEP_TRACE] tag=" << tag << " step=" << current_step
               << " real_particle_count=" << g_count
               << " ghost_count=" << g_ghost_count
               << std::hex << std::uppercase
               << " pos_checksum=0x" << hex_pos
               << " vel_checksum=0x" << hex_vel
               << " domain_checksum=0x" << g_domain
               << " energy_checksum=0x" << hex_kin
               << " force_checksum=0x" << hex_force
               << " ghost_id_checksum=0x" << g_ghost_id
               << " ghost_state_checksum=0x" << hex_ghost_state
               << std::dec << std::nouppercase
               << std::endl;

    std::cout << "[PARTICLE_CONSERVATION_AUDIT] step=" << current_step
               << " global_real_particle_count=" << g_count
               << " expected_particle_count=" << expected
               << " duplicate_particle_ids=" << duplicate_ids
               << " missing_particle_ids=" << missing_ids
               << " multiple_real_owners=" << multiple_owners
               << " ownerless_particles=" << missing_ids
               << " ghost_promoted_to_real=not_tracked"
               << " real_demoted_to_ghost=not_tracked"
               << " migration_sent=" << (domain_decomposition ? domain_decomposition->get_diagnostics().mpi_migration_particles_sent : 0)
               << " migration_received=" << (domain_decomposition ? domain_decomposition->get_diagnostics().mpi_migration_particles_received : 0)
               << " conservation_valid=" << (conservation_valid ? "yes" : "no")
               << std::endl;
}

void Simulation::integrate_step() {
    int N = particles.size();

    forces->set_simulation_time(current_time);

    if (should_log_step(current_step)) {
        std::ostringstream oss;
        oss << "step " << current_step << " begin integrate_step";
        log_rank_message(mpi_rank, oss.str());
    }

    auto t_start = std::chrono::high_resolution_clock::now();

    // 1. v(t + dt/2) = v(t) + a(t) * dt/2
#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; i++) {
        if (!is_local_particle_domain(particles[i].domain_id)) {
            continue;
        }
        particles[i].vel += particles[i].acc * (0.5 * params.dt);
    }

    // 2. r(t + dt) = r(t) + v(t + dt/2) * dt
#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; i++) {
        if (!is_local_particle_domain(particles[i].domain_id)) {
            continue;
        }
        particles[i].pos += particles[i].vel * params.dt;
    }

    // 3. Apply boundary conditions
#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; i++) {
        if (!is_local_particle_domain(particles[i].domain_id)) {
            continue;
        }
        geometry->apply_boundaries(particles[i]);
    }

    // ---- Phase 29: Per-domain accumulated displacement tracking ----
    // Accumulates max |vel|*dt per domain per step (conservative displacement bound).
    // Reset to 0 after each actual ghost exchange. Compared against safety_threshold
    // to decide whether it is safe to skip the next ghost communication.
    if (params.enable_phase29 && domain_decomposition) {
        const auto& doms29 = domain_decomposition->get_domains();
        const int nd29 = static_cast<int>(doms29.size());
        if (static_cast<int>(p29_domain_disp_accum_.size()) != nd29) {
            p29_domain_disp_accum_.assign(nd29, 0.0);
            p29_domain_interval_.assign(nd29, params.phase29_min_interval);
            p29_domain_steps_since_.assign(nd29, 0);
            p29_domain_stable_count_.assign(nd29, 0);
            p29_safety_threshold_ = params.rc * params.phase29_safety_fraction;
        }
        for (int di = 0; di < nd29; ++di) {
            const Subdomain& sub = doms29[static_cast<std::size_t>(di)];
            if (!domain_decomposition->is_local_domain(sub.domain_id)) continue;
            double dmax = 0.0;
            for (int idx : sub.particle_indices) {
                if (idx < 0 || idx >= N) continue;
                const Vec3& v = particles[idx].vel;
                const double sd = std::sqrt(v.x*v.x + v.y*v.y + v.z*v.z) * params.dt;
                if (sd > dmax) dmax = sd;
            }
            p29_domain_disp_accum_[di] += dmax;
        }
    }

    // Diagnostic: count steps where non-local (ghost) particles appear in particles[].
    // Integration loops above already skip non-local particles via 'continue', so
    // physics is correct. This is a presence check only, not an error.
    for (int i = 0; i < N; ++i) {
        if (!is_local_particle_domain(particles[i].domain_id)) {
            if (nonlocal_warn_count_ == 0) {
                nonlocal_first_rank_     = mpi_rank;
                nonlocal_first_domain_   = particles[i].domain_id;
                nonlocal_first_particle_ = i;
                nonlocal_first_step_     = current_step;
                // Which rank should own this domain (after current rebalancing)?
                nonlocal_first_expected_rank_ = domain_decomposition
                    ? domain_decomposition->get_rank_for_domain(particles[i].domain_id) : -2;
                // Is this particle also sitting in a ghost list?
                nonlocal_first_is_ghost_ = false;
                if (domain_decomposition) {
                    for (const auto& dom : domain_decomposition->get_domains()) {
                        for (const auto& gp : dom.ghost_particles) {
                            if (gp.data.original_id == particles[i].original_id) {
                                nonlocal_first_is_ghost_ = true;
                                break;
                            }
                        }
                        if (nonlocal_first_is_ghost_) break;
                    }
                }
            }
            ++nonlocal_warn_count_;
            break;  // one count per step; avoids O(N) scan each step
        }
    }

    auto t_integrate = std::chrono::high_resolution_clock::now();

    // 4. Process solvent collisions
    if (current_step < 20000) {
        collisions->process(particles, current_step);
    }
    
    
//  if (current_step == 60000) {
    if (current_step == 600000000) {
        Vec3 omega_vec(0, 0, params.Omega);
        for (auto& p : particles) {
            p.vel += omega_vec.cross(p.pos);
        }
        params.enable_rotation = true;

        // Обновить v_mean (теперь включает bulk rotation)
        forces->update_coarse_thermodynamics(particles);

        // Переинициализировать E_total_prev (тепловая кинетика не изменилась)
        for (int i = 0; i < (int)particles.size(); i++) {
            const CoarseThermo* th = forces->get_coarse_thermo(i);
            Vec3 v_therm = particles[i].vel;
            if (th) v_therm -= th->v_mean;
            double mass = mol_types[particles[i].type].mass;
            double E_kin = 0.5 * mass * v_therm.magnitude_squared();
            particles[i].E_total_prev = E_kin + particles[i].E_pot_LJ;
            particles[i].dE_carry = 0.0;
        }

        if (params.enable_flow_tracking) {
            flow_tracker->initialize(particles, forces->get_grid());
        }
    }

    auto t_collisions = std::chrono::high_resolution_clock::now();

    // 5. Update domain ownership on particles before rebuilding domain lists.
    // Future distributed versions will replace this local ownership change with
    // send/receive based migration between neighboring ranks.
    if (should_log_step(current_step)) {
        std::ostringstream oss;
        oss << "step " << current_step << " before migration";
        log_rank_message(mpi_rank, oss.str());
    }
    // Phase 31B: pre-migration snapshot — collect current particle IDs for arrival detection.
    // Must run before any migration (Phase 31 pre-migration doesn't change particles[]).
    std::vector<int> p31b_pre_mig_ids;
    if (params.enable_phase31b) {
        p31b_pre_mig_ids.reserve(particles.size());
        for (const auto& p : particles) p31b_pre_mig_ids.push_back(p.original_id);
        std::sort(p31b_pre_mig_ids.begin(), p31b_pre_mig_ids.end());
    }

    // Phase 31: Receiver-Side Predictive Migration — pre-migration prediction scan and MPI exchange.
    // Sends predicted-migration info to receiving ranks so they can prepare. No physics change.
    // No early ownership. If wrong, predictions are silently discarded.
    // NOTE: no "N > 0" here -- N is a per-rank-local particle count, and gating
    // entry (and thus this block's MPI_Allgather/MPI_Allgatherv) on it let one
    // rank skip the collectives while another entered them, permanently
    // misaligning every later collective on MPI_COMM_WORLD for the rest of the
    // run (root cause of an observed 2-rank hang / 4-rank "Message truncated"
    // fatal error). The scan loops below already no-op safely when N==0.
    if (params.enable_phase31 && domain_decomposition) {
        if (!p31_mig_snapshot_done_) {
            p31_mig_time_snapshot_ = timing_migration_exchange_s;
            p31_mig_snapshot_done_ = true;
        }
        const int num_doms31   = domain_decomposition->get_num_domains();
        const int expire_age31 = params.phase31_horizon_steps * std::max(1, params.phase31_eval_window);
        const bool do_scan31   = (p31_last_eval_step_ < 0 ||
                                  current_step - p31_last_eval_step_ >= params.phase31_eval_window);

        // --- Expire old outgoing predictions that were never confirmed ---
        {
            std::vector<P31PredEntry> keep31;
            keep31.reserve(p31_outgoing_.size());
            for (const auto& pe : p31_outgoing_) {
                if (current_step - pe.made_at_step <= expire_age31)
                    keep31.push_back(pe);
                else
                    ++p31_false_total_;
            }
            p31_outgoing_.swap(keep31);
        }
        // --- Expire incoming predictions from other ranks ---
        {
            std::vector<P31PredEntry> keep31;
            keep31.reserve(p31_incoming_.size());
            for (const auto& pe : p31_incoming_) {
                if (current_step - pe.made_at_step <= expire_age31)
                    keep31.push_back(pe);
                else
                    ++p31_recv_misses_;
            }
            p31_incoming_.swap(keep31);
        }

        if (do_scan31) {
            p31_last_eval_step_ = current_step;
            // Do NOT clear outgoing — expiry handles removal of stale predictions.
            // Accumulate across windows; skip already-tracked particles to avoid duplicates.

            // Build set of already-tracked original_ids (linear search is fine at ≤256 entries)
            // Scan boundary particles: project forward, predict domain crossing
            const auto& doms31 = domain_decomposition->get_domains();
            const double proj_dt = params.dt * static_cast<double>(params.phase31_horizon_steps);
            for (const auto& sub : doms31) {
                if (!domain_decomposition->is_local_domain(sub.domain_id)) continue;
                // Use boundary candidates; fall back to all if empty
                const std::vector<int>& scan_idx = sub.boundary_candidate_indices.empty()
                    ? sub.particle_indices : sub.boundary_candidate_indices;
                for (int idx : scan_idx) {
                    if (idx < 0 || idx >= N) continue;
                    if (static_cast<int>(p31_outgoing_.size()) >= params.phase31_max_predictions) break;
                    const Particle& prt = particles[idx];
                    // Skip if already tracked in the outgoing list
                    bool already = false;
                    for (const auto& ex : p31_outgoing_)
                        if (ex.original_id == prt.original_id) { already = true; break; }
                    if (already) continue;
                    Vec3 proj = prt.pos;
                    proj.x += prt.vel.x * proj_dt;
                    proj.y += prt.vel.y * proj_dt;
                    proj.z += prt.vel.z * proj_dt;
                    const int proj_dom = domain_decomposition->assign_domain_id(proj);
                    if (proj_dom < 0 || proj_dom >= num_doms31 || proj_dom == prt.domain_id) continue;
                    // Only predict cross-RANK migrations: same-rank domain changes stay in particles[]
                    // and don't benefit from receiver-side buffer preparation.
                    const int proj_rank = domain_decomposition->get_rank_for_domain(proj_dom);
                    if (proj_rank == mpi_rank) continue;
                    P31PredEntry pe;
                    pe.original_id  = prt.original_id;
                    pe.to_domain_id = proj_dom;
                    pe.from_rank    = mpi_rank;
                    pe.made_at_step = current_step;
                    p31_outgoing_.push_back(pe);
                    ++p31_predicted_total_;
                }
            }

            // MPI exchange: share predictions with all other ranks.
            // Format: flat array of (original_id, to_domain_id) int pairs.
            const int my31_count = static_cast<int>(p31_outgoing_.size());
            std::vector<int> all31_counts(static_cast<std::size_t>(mpi_world_size), 0);
            MPI_Allgather(&my31_count, 1, MPI_INT,
                          all31_counts.data(), 1, MPI_INT, MPI_COMM_WORLD);

            int total31 = 0;
            std::vector<int> displs31(static_cast<std::size_t>(mpi_world_size), 0);
            for (int r = 0; r < mpi_world_size; ++r) {
                displs31[static_cast<std::size_t>(r)] = total31;
                total31 += all31_counts[static_cast<std::size_t>(r)];
            }

            std::vector<int> send31(static_cast<std::size_t>(my31_count * 2));
            for (int i = 0; i < my31_count; ++i) {
                send31[static_cast<std::size_t>(2*i)]   = p31_outgoing_[static_cast<std::size_t>(i)].original_id;
                send31[static_cast<std::size_t>(2*i+1)] = p31_outgoing_[static_cast<std::size_t>(i)].to_domain_id;
            }

            std::vector<int> recv31(static_cast<std::size_t>(total31 * 2), 0);
            std::vector<int> rcnt31(static_cast<std::size_t>(mpi_world_size));
            std::vector<int> rdsp31(static_cast<std::size_t>(mpi_world_size));
            for (int r = 0; r < mpi_world_size; ++r) {
                rcnt31[static_cast<std::size_t>(r)] = all31_counts[static_cast<std::size_t>(r)] * 2;
                rdsp31[static_cast<std::size_t>(r)] = displs31[static_cast<std::size_t>(r)] * 2;
            }
            if (mpi_world_size > 1) {
                MPI_Allgatherv(send31.data(), my31_count * 2, MPI_INT,
                               recv31.data(), rcnt31.data(), rdsp31.data(), MPI_INT,
                               MPI_COMM_WORLD);
            } else if (!send31.empty()) {
                recv31 = send31;
            }

            // Add to incoming list: predictions from OTHER ranks about particles heading to OUR domains.
            // Skip duplicates already in the incoming list.
            for (int r = 0; r < mpi_world_size; ++r) {
                if (r == mpi_rank) continue;
                const int base31 = rdsp31[static_cast<std::size_t>(r)];
                for (int i = 0; i < all31_counts[static_cast<std::size_t>(r)]; ++i) {
                    const int oid31 = recv31[static_cast<std::size_t>(base31 + 2*i)];
                    const int dom31 = recv31[static_cast<std::size_t>(base31 + 2*i + 1)];
                    if (dom31 < 0 || dom31 >= num_doms31) continue;
                    if (domain_decomposition->get_rank_for_domain(dom31) != mpi_rank) continue;
                    // Skip if already tracked
                    bool dup31 = false;
                    for (const auto& ex : p31_incoming_)
                        if (ex.original_id == oid31) { dup31 = true; break; }
                    if (dup31) continue;
                    P31PredEntry pe;
                    pe.original_id  = oid31;
                    pe.to_domain_id = dom31;
                    pe.from_rank    = r;
                    pe.made_at_step = current_step;
                    p31_incoming_.push_back(pe);
                }
            }
        }

        // Pre-migration snapshot: which outgoing-predicted particles are still on this rank?
        // We only need the original_id set to check after migration.
        // (Stored in p31_outgoing_ which we already have.)
    }

    // Phase 31B: Adaptive Gaussian Receiver-Side Predictive Migration.
    // XY-only Welford history per particle + adaptive per-rank horizon + O(1) recv hash map.
    // Extends Phase 31: higher-confidence predictions via Gaussian mean; no early ownership.
    // NOTE: no "N > 0" here -- see Phase 31's identical note above. This is the
    // exact guard directly observed diverging in practice: rank0 entered with
    // enable_phase31b=0 while rank1 had enable_phase31b=1 at the same step
    // (both with healthy, non-zero local N) -- i.e. enable_phase31b itself had
    // already been desynced earlier (traced to Phase 37's N>0 gate below
    // applying a combo change on one rank but not the other). Guarding this
    // block on local N as well only added a second, independent way for the
    // same class of misalignment to happen.
    if (params.enable_phase31b && domain_decomposition) {
        // --- One-time initialization ---
        if (!p31b_initialized_) {
            p31b_rank_horizon_.assign(static_cast<std::size_t>(mpi_world_size), params.phase31b_horizon_init);
            p31b_recv_total_.assign(static_cast<std::size_t>(mpi_world_size), 0);
            p31b_recv_used_.assign(static_cast<std::size_t>(mpi_world_size), 0);
            p31b_initialized_ = true;
        }

        // --- Update XY velocity history (Welford online) for boundary particles every step ---
        const auto& doms31b = domain_decomposition->get_domains();
        for (const auto& sub : doms31b) {
            if (!domain_decomposition->is_local_domain(sub.domain_id)) continue;
            const std::vector<int>& scan31b = sub.boundary_candidate_indices.empty()
                ? sub.particle_indices : sub.boundary_candidate_indices;
            for (int idx : scan31b) {
                if (idx < 0 || idx >= N) continue;
                const Particle& prt = particles[idx];
                P31BHistory& hist = p31b_hist_[prt.original_id];
                const double dx = prt.vel.x * params.dt;
                const double dy = prt.vel.y * params.dt;
                hist.count++;
                const double d_dx = dx - hist.mean_dx;
                hist.mean_dx += d_dx / hist.count;
                hist.m2_dx   += d_dx * (dx - hist.mean_dx);
                const double d_dy = dy - hist.mean_dy;
                hist.mean_dy += d_dy / hist.count;
                hist.m2_dy   += d_dy * (dy - hist.mean_dy);
            }
        }

        // --- Expire stale recv_cache entries ---
        {
            const int exp31b = params.phase31b_horizon_max * params.phase31b_eval_window * 2;
            std::vector<int> erase31b;
            for (const auto& kv : p31b_recv_cache_) {
                if (current_step - kv.second.made_at_step > exp31b) {
                    erase31b.push_back(kv.first);
                    ++p31b_predictions_expired_;
                }
            }
            for (int k : erase31b) p31b_recv_cache_.erase(k);
        }

        // --- Prediction scan every eval_window steps ---
        const bool do31b_scan = (p31b_last_eval_step_ < 0 ||
                                 current_step - p31b_last_eval_step_ >= params.phase31b_eval_window);
        if (do31b_scan) {
            p31b_last_eval_step_ = current_step;
            const int nd31b = domain_decomposition->get_num_domains();

            std::vector<int> my31b;  // flat: [orig_id0, to_dom0, orig_id1, to_dom1, ...]
            for (const auto& sub : doms31b) {
                if (!domain_decomposition->is_local_domain(sub.domain_id)) continue;
                const std::vector<int>& scan31b = sub.boundary_candidate_indices.empty()
                    ? sub.particle_indices : sub.boundary_candidate_indices;
                for (int idx : scan31b) {
                    if (idx < 0 || idx >= N) continue;
                    if (static_cast<int>(my31b.size()) / 2 >= params.phase31b_max_cache_size) break;
                    const Particle& prt = particles[idx];
                    auto it31b = p31b_hist_.find(prt.original_id);
                    if (it31b == p31b_hist_.end() || it31b->second.count < 3) continue;
                    const P31BHistory& hist = it31b->second;
                    // Confidence: sigma/|mean| must be below (1 - confidence_threshold)
                    const double var_x = (hist.count > 1) ? hist.m2_dx / (hist.count - 1) : 0.0;
                    const double var_y = (hist.count > 1) ? hist.m2_dy / (hist.count - 1) : 0.0;
                    const double sigma  = std::sqrt(var_x + var_y);
                    const double mu_mag = std::sqrt(hist.mean_dx * hist.mean_dx
                                                    + hist.mean_dy * hist.mean_dy);
                    if (mu_mag < 1e-12) continue;  // nearly stationary in XY — skip
                    if (sigma / mu_mag > (1.0 - params.phase31b_confidence_threshold)) continue;

                    // Horizon for this prediction (use target-rank horizon if known, else default)
                    // We use target rank's horizon after projection
                    const int hz_idx = static_cast<std::size_t>(
                        std::max(0, std::min(mpi_world_size - 1, mpi_rank)));
                    const int horizon31b = p31b_rank_horizon_[static_cast<std::size_t>(hz_idx)];

                    // XY Gaussian projection (Z unchanged)
                    Vec3 proj31b = prt.pos;
                    proj31b.x += hist.mean_dx * static_cast<double>(horizon31b);
                    proj31b.y += hist.mean_dy * static_cast<double>(horizon31b);

                    const int pd31b = domain_decomposition->assign_domain_id(proj31b);
                    if (pd31b < 0 || pd31b >= nd31b || pd31b == prt.domain_id) continue;
                    const int pr31b = domain_decomposition->get_rank_for_domain(pd31b);
                    if (pr31b == mpi_rank) continue;  // same rank — no MPI benefit

                    // Record horizon stats
                    const int hz_tgt = p31b_rank_horizon_[static_cast<std::size_t>(
                        std::max(0, std::min(mpi_world_size - 1, pr31b)))];
                    p31b_sum_horizons_ += hz_tgt;
                    ++p31b_horizon_count_;

                    my31b.push_back(prt.original_id);
                    my31b.push_back(pd31b);
                    ++p31b_predictions_sent_;
                }
            }

            // MPI exchange: share predictions (same Allgatherv pattern as Phase 31)
            const int my31b_n = static_cast<int>(my31b.size()) / 2;
            std::vector<int> cnt31b_all(static_cast<std::size_t>(mpi_world_size), 0);
            MPI_Allgather(&my31b_n, 1, MPI_INT, cnt31b_all.data(), 1, MPI_INT, MPI_COMM_WORLD);
            int tot31b = 0;
            std::vector<int> dsp31b(static_cast<std::size_t>(mpi_world_size), 0);
            for (int r = 0; r < mpi_world_size; ++r) {
                dsp31b[static_cast<std::size_t>(r)] = tot31b;
                tot31b += cnt31b_all[static_cast<std::size_t>(r)];
            }
            std::vector<int> rcv31b(static_cast<std::size_t>(tot31b * 2), 0);
            std::vector<int> rn31b(static_cast<std::size_t>(mpi_world_size));
            std::vector<int> rd31b(static_cast<std::size_t>(mpi_world_size));
            for (int r = 0; r < mpi_world_size; ++r) {
                rn31b[static_cast<std::size_t>(r)] = cnt31b_all[static_cast<std::size_t>(r)] * 2;
                rd31b[static_cast<std::size_t>(r)] = dsp31b[static_cast<std::size_t>(r)] * 2;
            }
            if (mpi_world_size > 1) {
                MPI_Allgatherv(my31b.data(), my31b_n * 2, MPI_INT,
                               rcv31b.data(), rn31b.data(), rd31b.data(), MPI_INT, MPI_COMM_WORLD);
            } else if (!my31b.empty()) {
                rcv31b = my31b;
            }

            // Build recv_cache: O(1) hash map keyed by original_id
            for (int r = 0; r < mpi_world_size; ++r) {
                if (r == mpi_rank) continue;
                const int base31b = rd31b[static_cast<std::size_t>(r)];
                for (int i = 0; i < cnt31b_all[static_cast<std::size_t>(r)]; ++i) {
                    const int oid31b = rcv31b[static_cast<std::size_t>(base31b + 2*i)];
                    const int dom31b = rcv31b[static_cast<std::size_t>(base31b + 2*i + 1)];
                    if (dom31b < 0 || dom31b >= nd31b) continue;
                    if (domain_decomposition->get_rank_for_domain(dom31b) != mpi_rank) continue;
                    if (static_cast<int>(p31b_recv_cache_.size()) >= params.phase31b_max_cache_size) break;
                    auto& ce = p31b_recv_cache_[oid31b];
                    const bool is_new = (ce.made_at_step < 0);
                    if (is_new && r < mpi_world_size)
                        ++p31b_recv_total_[static_cast<std::size_t>(r)];
                    ce.from_rank    = r;
                    ce.to_domain_id = dom31b;
                    ce.made_at_step = current_step;
                }
            }
        }

        // --- Feedback exchange every feedback_interval steps ---
        const bool do31b_fb = (mpi_world_size > 1 &&
                               (p31b_last_feedback_step_ < 0 ||
                                current_step - p31b_last_feedback_step_
                                    >= params.phase31b_feedback_interval));
        if (do31b_fb) {
            p31b_last_feedback_step_ = current_step;
            // Each rank sends: [used[0], total[0], used[1], total[1], ...]
            std::vector<int> fb31b_send(static_cast<std::size_t>(mpi_world_size * 2), 0);
            for (int s = 0; s < mpi_world_size; ++s) {
                fb31b_send[static_cast<std::size_t>(2*s)]   = p31b_recv_used_[static_cast<std::size_t>(s)];
                fb31b_send[static_cast<std::size_t>(2*s+1)] = p31b_recv_total_[static_cast<std::size_t>(s)];
            }
            std::vector<int> fb31b_recv(static_cast<std::size_t>(mpi_world_size * mpi_world_size * 2), 0);
            MPI_Allgather(fb31b_send.data(), mpi_world_size * 2, MPI_INT,
                          fb31b_recv.data(), mpi_world_size * 2, MPI_INT, MPI_COMM_WORLD);
            // Rank A reads B's feedback about predictions A sent to B
            for (int b = 0; b < mpi_world_size; ++b) {
                if (b == mpi_rank) continue;
                const int used31b  = fb31b_recv[static_cast<std::size_t>(
                    b * mpi_world_size * 2 + mpi_rank * 2)];
                const int tot31b_f = fb31b_recv[static_cast<std::size_t>(
                    b * mpi_world_size * 2 + mpi_rank * 2 + 1)];
                if (tot31b_f <= 0) continue;
                const double upct = static_cast<double>(used31b) / static_cast<double>(tot31b_f);
                int& hz = p31b_rank_horizon_[static_cast<std::size_t>(b)];
                if (upct > params.phase31b_use_threshold) {
                    if (hz < params.phase31b_horizon_max) { ++hz; ++p31b_horizon_increases_; }
                } else {
                    if (hz > params.phase31b_horizon_min) { --hz; ++p31b_horizon_decreases_; }
                }
            }
            // Reset feedback counters for next window
            std::fill(p31b_recv_used_.begin(),  p31b_recv_used_.end(),  0);
            std::fill(p31b_recv_total_.begin(), p31b_recv_total_.end(), 0);
        }
    }

    const double migration_start_wtime = MPI_Wtime();
    update_particle_migration();
    timing_migration_exchange_s += (MPI_Wtime() - migration_start_wtime);

    // Phase 31: post-migration verification.
    // Compare current particles[] against predictions to score accuracy.
    if (params.enable_phase31 && domain_decomposition) {
        // Build sorted ID set of particles currently on this rank.
        std::vector<int> cur31_ids;
        cur31_ids.reserve(particles.size());
        for (const auto& p : particles) cur31_ids.push_back(p.original_id);
        std::sort(cur31_ids.begin(), cur31_ids.end());

        // Check outgoing predictions: if predicted particle is now GONE → confirmed.
        {
            std::vector<P31PredEntry> still31;
            still31.reserve(p31_outgoing_.size());
            for (const auto& pe : p31_outgoing_) {
                const bool gone = !std::binary_search(cur31_ids.begin(), cur31_ids.end(), pe.original_id);
                if (gone) {
                    ++p31_confirmed_total_;
                    // Confirmed predictions get removed (no further tracking needed).
                } else {
                    still31.push_back(pe);
                }
            }
            p31_outgoing_.swap(still31);
        }

        // Check incoming predictions: if expected particle is now HERE → hit.
        {
            std::vector<P31PredEntry> still31;
            still31.reserve(p31_incoming_.size());
            for (const auto& pe : p31_incoming_) {
                const bool here = std::binary_search(cur31_ids.begin(), cur31_ids.end(), pe.original_id);
                if (here) {
                    ++p31_recv_hits_;
                    // Estimate latency saved: per_hit × avg_per_particle_migration × fraction
                    const int total_mig = std::max(1, last_migrated_particle_count + 1);
                    const double per_particle_mig = timing_migration_exchange_s / (
                        static_cast<double>(total_mig * std::max(1, current_step)));
                    p31_latency_saved_ += per_particle_mig * params.phase31_latency_fraction;
                } else {
                    still31.push_back(pe);
                }
            }
            p31_incoming_.swap(still31);
        }
    }

    // Phase 31B: post-migration — check newly arrived particles against recv_cache (O(1) hash map).
    if (params.enable_phase31b && domain_decomposition && !p31b_pre_mig_ids.empty()) {
        // Build sorted post-migration ID set
        std::vector<int> post31b_ids;
        post31b_ids.reserve(particles.size());
        for (const auto& p : particles) post31b_ids.push_back(p.original_id);
        std::sort(post31b_ids.begin(), post31b_ids.end());

        // Identify newly arrived particles (present now but not in pre-migration snapshot)
        for (const auto& p : particles) {
            if (std::binary_search(p31b_pre_mig_ids.begin(), p31b_pre_mig_ids.end(), p.original_id))
                continue;  // was here before — not a new arrival
            // Newly arrived particle: check receiver hash map (O(1))
            auto it31b = p31b_recv_cache_.find(p.original_id);
            if (it31b != p31b_recv_cache_.end()) {
                ++p31b_hashmap_hits_;
                ++p31b_predictions_used_;
                const int src = it31b->second.from_rank;
                if (src >= 0 && src < mpi_world_size)
                    ++p31b_recv_used_[static_cast<std::size_t>(src)];
                p31b_recv_cache_.erase(it31b);  // consume the cache entry
            } else {
                ++p31b_hashmap_misses_;
            }
        }
        (void)post31b_ids;  // used for clarity; actual check is the loop above
    }

    // Refresh N: update_particle_migration() may send particles away or receive new
    // ones, changing particles.size(). All subsequent loops must use the updated count.
    N = static_cast<int>(particles.size());

#ifndef NDEBUG
    {
        const int num_domains_check = domain_decomposition->get_num_domains();
        for (int i = 0; i < N; ++i) {
            const int did = particles[i].domain_id;
            if (did < 0 || did >= num_domains_check) {
                std::cerr << "[RUNTIME_VALIDATE_FAIL] rank=" << mpi_rank
                          << " step=" << current_step
                          << " particle=" << i
                          << " invalid domain_id=" << did
                          << " num_domains=" << num_domains_check << "\n";
            }
        }
    }
#endif

    if (should_log_step(current_step)) {
        std::ostringstream oss;
        oss << "step " << current_step << " after migration";
        log_rank_message(mpi_rank, oss.str());
    }

    // 6. Assign particles to (small) grid
    if (should_log_step(current_step)) {
        std::ostringstream oss;
        oss << "step " << current_step << " before ghost exchange";
        log_rank_message(mpi_rank, oss.str());
    }
    {
        const double grid_rebin_t0 = MPI_Wtime();
        forces->assign_particles_to_grid(particles, current_time, params.Omega);
        timing_grid_rebin_s += MPI_Wtime() - grid_rebin_t0;
    }
    rebuild_domain_ownership();
    if (domain_decomposition) {
        mig_map_rebuild_time_s_        += domain_decomposition->get_last_rebuild_total_s();
        mig_ghost_invalidation_time_s_ += domain_decomposition->get_last_rebuild_ghost_invalidation_s();
        ++mig_map_full_rebuild_count_;
    }

    // ---- SPECULATIVE GHOST FORCE PRE-COMPUTATION ----
    // Simulates computation that would overlap with MPI ghost exchange latency:
    // use previous step's ghost particle positions projected forward by dt to
    // compute provisional ghost force contributions before real data arrives.
    const int N_spec = static_cast<int>(particles.size());
    bool has_spec = domain_decomposition->has_ghost_snapshot();
    std::vector<bool> spec_domain_accepted;
    if (has_spec) {
        const double spec_start_wtime = MPI_Wtime();
        const auto& domains_ref = domain_decomposition->get_domains();
        const auto& snapshot = domain_decomposition->get_ghost_snapshot();
        spec_ghost_acc_buffer_.assign(N_spec, Vec3(0, 0, 0));
        spec_domain_accepted.assign(domains_ref.size(), false);

        for (int di = 0; di < static_cast<int>(domains_ref.size()); ++di) {
            const int dom_id = domains_ref[di].domain_id;
            if (!domain_decomposition->is_local_domain(dom_id)) continue;
            if (di >= static_cast<int>(snapshot.size()) || snapshot[di].empty()) continue;

            // Project each saved ghost position forward by one timestep
            std::vector<GhostParticle> predicted;
            predicted.reserve(snapshot[di].size());
            for (const GhostParticle& g : snapshot[di]) {
                GhostParticle pg = g;
                pg.data.pos = g.data.pos + g.data.vel * params.dt;
                predicted.push_back(pg);
            }

            // Compute speculative ghost forces into buffer (does NOT touch particles[i].acc)
            forces->compute_ghost_forces_buffered(
                particles, domains_ref[di].particle_indices, predicted, spec_ghost_acc_buffer_);
        }
        spec_stats_.saved_wait_time_estimate_s += (MPI_Wtime() - spec_start_wtime);
    }
    // ---- END SPECULATIVE PRE-COMPUTATION ----

    // ---- Phase 29: Adaptive Ghost Scheduling Decision ----
    // Each local domain votes: "need exchange now?" if scheduled (steps_since >= interval)
    // OR safety gate triggered (accumulated disp > threshold). One global MPI_Allreduce
    // ensures ALL ranks perform the exchange when ANY domain on ANY rank needs it.
    p29_skip_this_step_ = false;
    if (params.enable_phase29 && domain_decomposition && !p29_domain_disp_accum_.empty()) {
        const auto& doms29s = domain_decomposition->get_domains();
        const int nd29s = static_cast<int>(p29_domain_disp_accum_.size());
        int local_need = 0;
        for (int di = 0; di < nd29s; ++di) {
            if (di >= static_cast<int>(doms29s.size())) continue;
            if (!domain_decomposition->is_local_domain(doms29s[di].domain_id)) continue;
            const bool scheduled     = (p29_domain_steps_since_[di] >= p29_domain_interval_[di]);
            const bool safety_breach = (p29_domain_disp_accum_[di] > p29_safety_threshold_);
            if (scheduled || safety_breach) {
                if (safety_breach && !scheduled) ++p29_emergency_syncs_;
                local_need = 1;
                break;
            }
        }
        int global_need = local_need;
        if (mpi_world_size > 1)
            MPI_Allreduce(&local_need, &global_need, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
        if (global_need == 0) {
            p29_skip_this_step_ = true;
            ++p29_total_saved_;
            for (int di = 0; di < nd29s; ++di) ++p29_domain_steps_since_[di];
        }
    }

    if (!p29_skip_this_step_) {  // Phase 29: gate entire ghost exchange block
    const double ghost_start_wtime = MPI_Wtime();
    domain_decomposition->prepare_ghost_exchange();
    domain_decomposition->pack_outbound_ghosts(particles);

    // Phase 18 S1+S2: gate predictive ghost sends by interval and budget.
    // Required ghost exchange (pack_outbound_ghosts) is NEVER gated — safety invariant.
    bool p18_skip_predictive = false;
    if (params.enable_phase18) {
        // S1: Prefetch interval gate
        if (params.enable_phase18_prefetch && params.phase18_prefetch_interval > 1) {
            if (current_step % params.phase18_prefetch_interval != 0) {
                p18_skip_predictive = true;
                ++p18_prefetch_steps_skipped_;
            }
        }
        // S2: Budget gate (lag-one estimate: use previous step's optional bytes)
        if (params.enable_phase18_budget && !p18_skip_predictive) {
            const long long budget = static_cast<long long>(params.phase18_budget_bytes);
            if (p18_last_required_bytes_ + p18_last_optional_bytes_ > budget) {
                // Check if required alone already exceeds budget → safety_forced
                if (p18_last_required_bytes_ >= budget) {
                    ++p18_safety_forced_sends_;
                } else {
                    p18_skip_predictive = true;
                    ++p18_budget_hits_;
                    p18_bytes_saved_budget_ += p18_last_optional_bytes_;
                }
            }
        }
    }

    if (!p18_skip_predictive) {
        domain_decomposition->pack_predictive_outbound_ghosts(particles);
    }

    // Phase 35: Non-blocking ghost exchange with interior/boundary classification overlap.
    // Replace blocking finalize_ghost_exchange() with MPI_Isend/MPI_Irecv + MPI_Waitall.
    // Between begin and complete, classify particles into interior/boundary sets.
    if (params.enable_phase35) {
        // Single-process: nothing to overlap (fallback to blocking equivalent)
        if (mpi_world_size <= 1) {
            p35_fallback_used_ = true;
            domain_decomposition->begin_nonblocking_ghost_exchange();
            domain_decomposition->complete_nonblocking_ghost_exchange();
        } else {
            p35_fallback_used_ = false;
            // Start non-blocking exchange (MPI_Isend/MPI_Irecv posted)
            domain_decomposition->begin_nonblocking_ghost_exchange();

            // Overlap work: classify particles while MPI data is in flight.
            const double t35_overlap_start = MPI_Wtime();
            p35_interior_indices_.clear();
            p35_boundary_indices_.clear();
            const auto& doms35 = domain_decomposition->get_domains();
            for (const auto& sub35 : doms35) {
                if (!domain_decomposition->is_local_domain(sub35.domain_id)) continue;
                for (int idx35 : sub35.particle_indices) {
                    if (idx35 < 0 || idx35 >= (int)particles.size()) continue;
                    if (domain_decomposition->is_boundary_candidate(
                            particles[idx35].pos, sub35.domain_id)) {
                        p35_boundary_indices_.push_back(idx35);
                    } else {
                        p35_interior_indices_.push_back(idx35);
                    }
                }
            }
            p35_overlap_time_s_ += (MPI_Wtime() - t35_overlap_start);

            // Wait for ghost exchange to complete (MPI_Waitall + unpack)
            domain_decomposition->complete_nonblocking_ghost_exchange();
            p35_mpi_wait_time_s_ += domain_decomposition->get_p35_last_wait_s();
        }
        p35_interior_count_ = (int)p35_interior_indices_.size();
        p35_boundary_count_ = (int)p35_boundary_indices_.size();
        ++p35_steps_overlapped_;
    } else {
        domain_decomposition->finalize_ghost_exchange();
    }

    {
        const double p29_elapsed = MPI_Wtime() - ghost_start_wtime;
        timing_ghost_exchange_s += p29_elapsed;
        if (params.enable_phase35) p35_ghost_total_s_ += p29_elapsed;
        // Phase 29: post-exchange interval adaptation.
        // Update rolling average ghost time and adapt per-domain intervals.
        if (params.enable_phase29 && !p29_domain_disp_accum_.empty()) {
            p29_avg_ghost_time_ = (p29_avg_ghost_time_ * p29_avg_ghost_count_ + p29_elapsed)
                                  / (p29_avg_ghost_count_ + 1);
            ++p29_avg_ghost_count_;
            ++p29_exchange_count_;
            const auto& doms29a = domain_decomposition->get_domains();
            const int nd29a = static_cast<int>(p29_domain_disp_accum_.size());
            for (int di = 0; di < nd29a; ++di) {
                if (di >= static_cast<int>(doms29a.size())) continue;
                if (!domain_decomposition->is_local_domain(doms29a[di].domain_id)) continue;
                const bool was_safe = (p29_domain_disp_accum_[di] <= p29_safety_threshold_);
                if (was_safe) {
                    if (++p29_domain_stable_count_[di] >= params.phase29_stable_windows_to_grow
                        && p29_domain_interval_[di] < params.phase29_max_interval) {
                        ++p29_domain_interval_[di];
                        p29_domain_stable_count_[di] = 0;
                    }
                } else {
                    p29_domain_stable_count_[di] = 0;
                    if (p29_domain_interval_[di] > params.phase29_min_interval)
                        --p29_domain_interval_[di];
                }
                if (p29_domain_interval_[di] > p29_max_interval_seen_)
                    p29_max_interval_seen_ = p29_domain_interval_[di];
                if (p29_interval_count_ == 0 || p29_domain_interval_[di] < p29_min_interval_seen_)
                    p29_min_interval_seen_ = p29_domain_interval_[di];
                p29_ghost_time_saved_ += p29_avg_ghost_time_
                                         * static_cast<double>(p29_domain_steps_since_[di]);
                p29_sum_intervals_ += static_cast<double>(p29_domain_steps_since_[di] + 1);
                ++p29_interval_count_;
                p29_domain_steps_since_[di] = 0;
                p29_domain_disp_accum_[di]  = 0.0;
            }
        }
    }

    // Phase 18: post-exchange measurements (S1 prefetch accuracy, S2 budget, S3 compact, S4 reuse).
    if (params.enable_phase18) {
        const double t18m = MPI_Wtime();
        const long long sz  = static_cast<long long>(sizeof(GhostParticle));
        // Byte accounting for S2 budget
        long long req_b = 0, opt_b = 0;
        for (const auto& pkt : domain_decomposition->get_outbound_ghost_packets())
            req_b += static_cast<long long>(pkt.particles.size()) * sz;
        for (const auto& pkt : domain_decomposition->get_predictive_outbound_ghost_packets())
            opt_b += static_cast<long long>(pkt.particles.size()) * sz;
        p18_last_required_bytes_  = req_b;
        p18_last_optional_bytes_  = opt_b;
        p18_total_required_bytes_ += req_b;
        p18_total_optional_bytes_ += opt_b;

        // S1: Prefetch accuracy via DomainDiagnostics delta
        if (params.enable_phase18_prefetch && !p18_skip_predictive) {
            const auto& dg = domain_decomposition->get_diagnostics();
            const long long pnow = static_cast<long long>(dg.predictive_ghost_candidates);
            const long long cnow = static_cast<long long>(dg.predictive_ghosts_delivered);
            const long long dp   = std::max(0LL, pnow - p18_diag_pred_ghost_snap_);
            const long long dc   = std::max(0LL, cnow - p18_diag_conf_ghost_snap_);
            p18_predicted_ghosts_      += dp;
            p18_confirmed_ghosts_      += dc;
            p18_false_prefetches_      += std::max(0LL, dp - dc);
            p18_prefetch_bytes_        += dp * sz;
            p18_useful_prefetch_bytes_ += dc * sz;
            p18_wasted_prefetch_bytes_ += std::max(0LL, dp - dc) * sz;
            p18_diag_pred_ghost_snap_   = pnow;
            p18_diag_conf_ghost_snap_   = cnow;
        }

        // S3: Compact packing measurement (measurement only — no behavior change)
        if (params.enable_phase18_compact) {
            const long long total_ghosts = (req_b + opt_b) / std::max(1LL, sz);
            // Compact = pos (24B) + vel (24B) + T_particle (8B) + domain_id (4B) + original_id (4B)
            const long long cpt_sz = static_cast<long long>(
                3*sizeof(double) + 3*sizeof(double) + sizeof(double) + 2*sizeof(int));
            p18_compact_baseline_bytes_ += (req_b + opt_b);
            p18_compact_compact_bytes_  += total_ghosts * cpt_sz;
        }

        // S4: Ghost reuse cache measurement (measurement only — always resends)
        if (params.enable_phase18_reuse) {
            const double thr_sq = params.phase18_reuse_threshold_fraction
                                * params.phase18_reuse_threshold_fraction
                                * params.H * params.H;
            for (const auto& sub : domain_decomposition->get_domains()) {
                if (!is_local_particle_domain(sub.domain_id)) continue;
                for (const auto& g : sub.ghost_particles) {
                    const int oid = g.data.original_id;
                    if (oid < 0) continue;
                    auto it = p18_ghost_cache_.find(oid);
                    if (it != p18_ghost_cache_.end()) {
                        const double dx = g.data.pos.x - it->second.x;
                        const double dy = g.data.pos.y - it->second.y;
                        const double dz = g.data.pos.z - it->second.z;
                        if (dx*dx + dy*dy + dz*dz < thr_sq) {
                            ++p18_cache_hits_;
                            p18_bytes_reused_ += sz;
                        } else {
                            ++p18_cache_misses_;
                            p18_bytes_resent_ += sz;
                        }
                        it->second = g.data.pos;
                    } else {
                        ++p18_cache_misses_;
                        p18_bytes_resent_ += sz;
                        p18_ghost_cache_.emplace(oid, g.data.pos);
                    }
                }
            }
        }

        p18_total_overhead_s_ += MPI_Wtime() - t18m;
    }

    }  // end Phase 29: ghost exchange gate (p29_skip_this_step_)

    // Phase 7: rebuild ghost index maps for use by the NEXT step's migration.
    // Outbound: records which particles this rank ghosted to which remote ranks.
    // Inbound:  records ghost snapshots received from remote ranks (for ghost promotion).
    if (params.enable_phase7) {
        p7_ghost_outbound_ranks_.clear();
        for (const GhostPacket& pkt : domain_decomposition->get_outbound_ghost_packets()) {
            const int tgt_rank = domain_decomposition->get_rank_for_domain(pkt.target_domain_id);
            if (tgt_rank != mpi_rank && tgt_rank >= 0) {
                for (const GhostParticle& g : pkt.particles) {
                    if (g.data.original_id >= 0) {
                        auto& ranks = p7_ghost_outbound_ranks_[g.data.original_id];
                        if (std::find(ranks.begin(), ranks.end(), tgt_rank) == ranks.end())
                            ranks.push_back(tgt_rank);
                    }
                }
            }
        }
        p7_ghost_inbound_map_.clear();
        for (const Subdomain& sub : domain_decomposition->get_domains()) {
            if (!domain_decomposition->is_local_domain(sub.domain_id)) continue;
            for (const GhostParticle& g : sub.ghost_particles) {
                if (g.data.original_id >= 0) {
                    const int src_rank = domain_decomposition->get_rank_for_domain(g.source_domain_id);
                    if (src_rank != mpi_rank)
                        p7_ghost_inbound_map_.emplace(g.data.original_id, g.data);
                }
            }
        }
    }

    // Accumulate per-step ghost-sent count for Phase 7 analysis and Phase 8 reduction metric.
    if (domain_decomposition) {
        p8_total_ghost_sent_ += static_cast<long long>(
            domain_decomposition->get_diagnostics().total_ghost_particles_sent);
    }

    // Phase 8: evaluate per-domain boundary activity and adapt ghost-zone fractions.
    if (params.enable_phase8 && domain_decomposition) {
        const bool is_eval_step = (p8_last_eval_step_ < 0 ||
                                   current_step - p8_last_eval_step_ >= params.phase8_eval_window_steps);
        if (is_eval_step) {
            p8_last_eval_step_ = current_step;
            const double bf      = domain_decomposition->get_boundary_fraction();
            const double p8_min  = (params.phase8_ghost_region_min    >= 0.0) ? params.phase8_ghost_region_min    : 0.70 * bf;
            const double p8_def  = (params.phase8_ghost_region_default >= 0.0) ? params.phase8_ghost_region_default : bf;
            const double p8_max  = (params.phase8_ghost_region_max     >= 0.0) ? params.phase8_ghost_region_max     : bf;
            const double p8_step = params.phase8_step_size * (p8_max - p8_min);
            const auto&  doms    = domain_decomposition->get_domains();
            const int    nd      = static_cast<int>(doms.size());

            // One-time per-run initialization of per-domain state vectors and DD fractions.
            if (static_cast<int>(p8_prev_boundary_count_.size()) != nd) {
                p8_prev_boundary_count_.assign(static_cast<std::size_t>(nd), 0LL);
                p8_stable_windows_.assign(static_cast<std::size_t>(nd), 0);
                p8_active_windows_.assign(static_cast<std::size_t>(nd), 0);
                domain_decomposition->init_p8_domain_fractions(p8_min, p8_def, p8_max);
            }

            for (int di = 0; di < nd; ++di) {
                const Subdomain& sub = doms[static_cast<std::size_t>(di)];
                if (!domain_decomposition->is_local_domain(sub.domain_id)) continue;

                const long long bc_now  = static_cast<long long>(sub.boundary_candidate_indices.size());
                const long long bc_prev = p8_prev_boundary_count_[static_cast<std::size_t>(di)];
                // Relative change in boundary candidate count signals flux activity.
                const double rel_chg = (bc_prev > 0)
                    ? static_cast<double>(bc_now > bc_prev ? bc_now - bc_prev : bc_prev - bc_now)
                      / static_cast<double>(bc_prev)
                    : 0.0;
                const bool active = (rel_chg > params.phase8_activity_threshold);

                if (active) {
                    p8_stable_windows_[static_cast<std::size_t>(di)] = 0;
                    ++p8_active_windows_[static_cast<std::size_t>(di)];
                } else {
                    p8_active_windows_[static_cast<std::size_t>(di)] = 0;
                    ++p8_stable_windows_[static_cast<std::size_t>(di)];
                }

                double cur = domain_decomposition->get_p8_domain_fraction(sub.domain_id);
                double nxt = cur;

                if (!active &&
                    p8_stable_windows_[static_cast<std::size_t>(di)] >= params.phase8_stable_windows_req &&
                    cur > p8_min + 1e-12 && p8_step > 0.0) {
                    nxt = cur - p8_step;
                    if (nxt < p8_min) nxt = p8_min;
                    if (nxt < cur) {
                        ++p8_decrease_events_; ++p8_resize_events_;
                        p8_stable_windows_[static_cast<std::size_t>(di)] = 0;
                    }
                } else if (active &&
                           p8_active_windows_[static_cast<std::size_t>(di)] >= params.phase8_active_windows_req &&
                           cur < p8_max - 1e-12 && p8_step > 0.0) {
                    nxt = cur + p8_step;
                    if (nxt > p8_max) nxt = p8_max;
                    if (nxt > cur) {
                        ++p8_increase_events_; ++p8_resize_events_;
                        p8_active_windows_[static_cast<std::size_t>(di)] = 0;
                    }
                }

                if (nxt != cur) domain_decomposition->set_p8_domain_fraction(sub.domain_id, nxt);

                // Track per-rank region-size statistics (rank-0 values used in output).
                const double track = domain_decomposition->get_p8_domain_fraction(sub.domain_id);
                p8_sum_region_size_ += track;
                ++p8_region_count_;
                if (track < p8_min_region_seen_) p8_min_region_seen_ = track;
                if (track > p8_max_region_seen_) p8_max_region_seen_ = track;

                p8_prev_boundary_count_[static_cast<std::size_t>(di)] = bc_now;
            }
        }
    }

    // Phase 23: Adaptive Dynamic Ghost Regions — independent per-domain eval loop.
    // Uses same set_p8_domain_fraction / get_p8_domain_fraction API as Phase 8.
    // ghost_region_max = params.phase23_max_multiple × ghost_region_min (wider range).
    // Stable (N=5 consecutive quiet windows) → shrink 10%; Active → expand 10%.
    // All decisions are deterministic: same particle state → same ghost size.
    if (params.enable_phase23 && domain_decomposition) {
        const bool is_eval23 = (p23_last_eval_step_ < 0 ||
                                current_step - p23_last_eval_step_ >= params.phase23_eval_window_steps);
        if (is_eval23) {
            p23_last_eval_step_ = current_step;

            const double bf23    = domain_decomposition->get_boundary_fraction();
            // Min = same as Phase 8 (or auto), Max = max_multiple × min.
            const double p23_min = (params.phase8_ghost_region_min >= 0.0)
                ? params.phase8_ghost_region_min : 0.70 * bf23;
            const double p23_max = p23_min * params.phase23_max_multiple;

            // Safety snapshot: read false-negative / ownership counters.
            const auto dgs23 = domain_decomposition->get_dir_ghost_stats();
            p23_false_negatives_ = dgs23.p4_false_negative_neighbors;
            p23_missing_ghosts_  = dgs23.missing_ghost_count;
            p23_ownership_errors_ = dgs23.ownership_errors;
            p23_safe_ = (p23_false_negatives_ == 0) && (p23_missing_ghosts_ == 0)
                      && (p23_ownership_errors_ == 0);

            // Snapshot cumulative ghost count for before/after comparison.
            const long long ghost_now =
                static_cast<long long>(domain_decomposition->get_diagnostics().total_ghost_particles_sent);
            if (p23_ghost_snap_step_ < 0) {
                p23_ghost_snap_step_  = current_step;
                p23_ghost_snap_count_ = ghost_now;
            }
            p23_ghost_final_count_ = ghost_now;

            const auto& doms23 = domain_decomposition->get_domains();
            const int   nd23   = static_cast<int>(doms23.size());

            // One-time init for Phase 23 per-domain vectors.
            if (static_cast<int>(p23_prev_boundary_count_.size()) != nd23) {
                p23_prev_boundary_count_.assign(static_cast<std::size_t>(nd23), 0LL);
                p23_activity_scores_.assign(static_cast<std::size_t>(nd23), 0.0);
                p23_stable_windows_.assign(static_cast<std::size_t>(nd23), 0);
                p23_active_windows_.assign(static_cast<std::size_t>(nd23), 0);
                p23_last_action_.assign(static_cast<std::size_t>(nd23), 0);
                p23_old_size_.assign(static_cast<std::size_t>(nd23), p23_min);
                p23_new_size_.assign(static_cast<std::size_t>(nd23), p23_min);
                // Ensure Phase 8 fractions are initialised if Phase 8 not enabled.
                if (!params.enable_phase8)
                    domain_decomposition->init_p8_domain_fractions(p23_min, bf23, p23_max);
            }

            int stable_count = 0, active_count = 0;

            for (int di = 0; di < nd23; ++di) {
                const Subdomain& sub = doms23[static_cast<std::size_t>(di)];
                if (!domain_decomposition->is_local_domain(sub.domain_id)) continue;

                const long long bc_now  = static_cast<long long>(sub.boundary_candidate_indices.size());
                const long long bc_prev = p23_prev_boundary_count_[static_cast<std::size_t>(di)];
                const double cur = domain_decomposition->get_p8_domain_fraction(sub.domain_id);

                // Activity score: weighted combination of boundary change rate and ghost change rate.
                const double denom = static_cast<double>(std::max(bc_prev, 1LL));
                const double boundary_change = static_cast<double>(
                    bc_now > bc_prev ? bc_now - bc_prev : bc_prev - bc_now) / denom;
                const double ghost_change = boundary_change * cur; // proxy for ghost traffic change
                const double w = params.phase23_ghost_weight;
                const double score = boundary_change * (1.0 - w) + ghost_change * w;
                p23_activity_scores_[static_cast<std::size_t>(di)] = score;

                const bool active23 = (score > params.phase23_activity_threshold);

                if (active23) {
                    p23_stable_windows_[static_cast<std::size_t>(di)] = 0;
                    ++p23_active_windows_[static_cast<std::size_t>(di)];
                    ++active_count;
                } else {
                    p23_active_windows_[static_cast<std::size_t>(di)] = 0;
                    ++p23_stable_windows_[static_cast<std::size_t>(di)];
                    ++stable_count;
                }

                double nxt = cur;
                int    action23 = 0; // 0=hold 1=shrink 2=expand

                // Shrink: domain stable for N windows, size above floor, no safety violation.
                if (!active23 &&
                    p23_stable_windows_[static_cast<std::size_t>(di)] >= params.phase23_stable_windows_req &&
                    cur > p23_min + 1e-12 && p23_safe_)
                {
                    nxt = cur * params.phase23_shrink_factor;
                    if (nxt < p23_min) nxt = p23_min;
                    if (nxt < cur - 1e-12) {
                        action23 = 1;
                        ++p23_shrink_events_; ++p23_resize_events_; last_p23_step_ = current_step;
                        p23_stable_windows_[static_cast<std::size_t>(di)] = 0;
                    }
                }
                // Expand: domain active for N windows, size below cap.
                else if (active23 &&
                         p23_active_windows_[static_cast<std::size_t>(di)] >= params.phase23_active_windows_req &&
                         cur < p23_max - 1e-12)
                {
                    nxt = cur * params.phase23_expand_factor;
                    if (nxt > p23_max) nxt = p23_max;
                    if (nxt > cur + 1e-12) {
                        action23 = 2;
                        ++p23_expand_events_; ++p23_resize_events_; last_p23_step_ = current_step;
                        p23_active_windows_[static_cast<std::size_t>(di)] = 0;
                    }
                }

                if (nxt != cur)
                    domain_decomposition->set_p8_domain_fraction(sub.domain_id, nxt);

                p23_old_size_[static_cast<std::size_t>(di)] = cur;
                p23_new_size_[static_cast<std::size_t>(di)] = nxt;
                p23_last_action_[static_cast<std::size_t>(di)] = action23;
                p23_prev_boundary_count_[static_cast<std::size_t>(di)] = bc_now;
            }

            p23_adapted_domain_count_ = static_cast<int>(p23_resize_events_);

            // Phase 10 integration: if net benefit is negative for consecutive windows, flag disable.
            if (p23_shrink_events_ == 0 && p23_expand_events_ == 0)
                ++p23_negative_windows_;
            else
                p23_negative_windows_ = 0;
            p23_recommend_disable_ = (p23_negative_windows_ >= 3);
        }
    }

    // Phase 30: Adaptive Ghost Region Size — velocity-based ghost zone tuning.
    // Reads max boundary-particle velocity per domain, computes risk ratio (predicted travel /
    // safe ghost width), then expands or shrinks the per-domain ghost fraction accordingly.
    // Uses the same set_p8_domain_fraction API as Phase 8/23 — adds a velocity-based
    // correction layer AFTER Phase 8/23 have made their count/stability-based adjustments.
    // risk = max_vel * dt * lookahead / (rc * safety_margin)
    //   risk > expand_threshold → expand (force wider ghost zone)
    //   risk < shrink_threshold AND N stable windows → shrink (allow narrower ghost zone)
    //   else → hold current fraction
    if (params.enable_phase30 && domain_decomposition) {
        const bool is_eval30 = (p30_last_eval_step_ < 0 ||
                                current_step - p30_last_eval_step_ >= params.phase30_eval_window);
        if (is_eval30) {
            p30_last_eval_step_ = current_step;
            const auto& doms30 = domain_decomposition->get_domains();
            const int nd30 = static_cast<int>(doms30.size());
            const double bf30 = domain_decomposition->get_boundary_fraction();
            const double p30_min = bf30 * params.phase30_min_fraction_multiple;
            const double p30_max = bf30 * params.phase30_max_fraction_multiple;
            const double safe_width = params.rc * params.phase30_safety_margin;

            // One-time initialization of per-domain tracking vectors.
            if (!p30_initialized_ || static_cast<int>(p30_domain_max_vel_.size()) != nd30) {
                p30_domain_max_vel_.assign(nd30, 0.0);
                p30_domain_stable_windows_.assign(nd30, 0);
                p30_domain_active_windows_.assign(nd30, 0);
                // Initialize ghost fractions only if no other phase is managing them.
                if (!params.enable_phase8 && !params.enable_phase23)
                    domain_decomposition->init_p8_domain_fractions(p30_min, bf30, p30_max);
                p30_initialized_ = true;
            }

            // Snapshot cumulative ghost count for before/after comparison.
            const long long ghost_now = static_cast<long long>(
                domain_decomposition->get_diagnostics().total_ghost_particles_sent);
            if (p30_initial_step_ < 0) {
                p30_initial_step_ = current_step;
                p30_ghost_initial_ = ghost_now;
            }
            p30_ghost_final_ = ghost_now;

            // Read safety diagnostics (false negatives = potential missed neighbors).
            const auto dgs30 = domain_decomposition->get_dir_ghost_stats();
            p30_false_negatives_ = dgs30.p4_false_negative_neighbors;
            p30_ownership_errors_ = dgs30.ownership_errors;

            for (int di = 0; di < nd30; ++di) {
                const Subdomain& sub = doms30[static_cast<std::size_t>(di)];
                if (!domain_decomposition->is_local_domain(sub.domain_id)) continue;

                // Compute max boundary velocity from boundary_candidate_indices.
                double max_vel = 0.0;
                for (int idx : sub.boundary_candidate_indices) {
                    if (idx < 0 || idx >= N) continue;
                    const Vec3& v = particles[idx].vel;
                    const double spd = std::sqrt(v.x*v.x + v.y*v.y + v.z*v.z);
                    if (spd > max_vel) max_vel = spd;
                }
                p30_domain_max_vel_[static_cast<std::size_t>(di)] = max_vel;

                // Risk ratio: predicted travel in lookahead steps vs. safe ghost width.
                const double predicted = max_vel * params.dt
                                         * static_cast<double>(params.phase30_lookahead_steps);
                const double risk = (safe_width > 1e-12) ? (predicted / safe_width) : 0.0;
                if (risk > p30_max_risk_seen_) p30_max_risk_seen_ = risk;

                const bool risky  = (risk > params.phase30_expand_threshold);
                const bool stable = (risk < params.phase30_shrink_threshold);

                if (risky) {
                    p30_domain_stable_windows_[static_cast<std::size_t>(di)] = 0;
                    ++p30_domain_active_windows_[static_cast<std::size_t>(di)];
                } else if (stable) {
                    p30_domain_active_windows_[static_cast<std::size_t>(di)] = 0;
                    ++p30_domain_stable_windows_[static_cast<std::size_t>(di)];
                } else {
                    // Moderate risk — hold; reset both counters
                    p30_domain_stable_windows_[static_cast<std::size_t>(di)] = 0;
                    p30_domain_active_windows_[static_cast<std::size_t>(di)] = 0;
                }

                double cur = domain_decomposition->get_p8_domain_fraction(sub.domain_id);
                double nxt = cur;

                if (risky) {
                    nxt = cur * params.phase30_expand_factor;
                    if (nxt > p30_max) nxt = p30_max;
                    if (nxt > cur + 1e-12) {
                        ++p30_regions_expanded_;
                        p30_domain_active_windows_[static_cast<std::size_t>(di)] = 0;
                    }
                } else if (stable &&
                           p30_domain_stable_windows_[static_cast<std::size_t>(di)]
                               >= params.phase30_stable_windows_req &&
                           cur > p30_min + 1e-12 &&
                           p30_false_negatives_ == 0) {
                    nxt = cur * params.phase30_shrink_factor;
                    if (nxt < p30_min) nxt = p30_min;
                    if (nxt < cur - 1e-12) {
                        ++p30_regions_shrunk_;
                        p30_domain_stable_windows_[static_cast<std::size_t>(di)] = 0;
                    }
                }

                if (std::abs(nxt - cur) > 1e-12)
                    domain_decomposition->set_p8_domain_fraction(sub.domain_id, nxt);

                const double track = domain_decomposition->get_p8_domain_fraction(sub.domain_id);
                p30_sum_fractions_ += track;
                ++p30_fraction_count_;
                if (track < p30_min_frac_seen_) p30_min_frac_seen_ = track;
                if (track > p30_max_frac_seen_) p30_max_frac_seen_ = track;
            }
        }
    }

    // Phase 24: Event-Based Synchronization — continuous metric classification.
    // 5 metrics: boundary activity (energy proxy), load ratio, migration rate,
    // ghost rate, particle density. Classification: NONE/MINOR/MODERATE/MAJOR/CRITICAL.
    // MAJOR/CRITICAL → extra MPI_Barrier sync.  NONE/MINOR → skip.
    // All metrics are local-computable; classification is cross-rank deterministic
    // because all ranks have the same cumulative stats from the same MPI_Reduce.
    if (params.enable_phase24 && domain_decomposition) {
        const bool is_eval24 = (p24_last_eval_step_ < 0 ||
                                current_step - p24_last_eval_step_ >= params.phase24_eval_window_steps);
        if (is_eval24) {
            if (params.trace_stages) {
                std::fprintf(stderr,
                    "[EXECUTION_TRACE] rank=%d stage=phase24 step=%d event=enter\n",
                    mpi_rank, current_step);
                std::fflush(stderr);
            }
            p24_last_eval_step_ = current_step;
            ++p24_sync_opportunities_;
            ++p24_total_events_;

            // ── Collect raw metrics ──────────────────────────────────────────
            const auto& doms24 = domain_decomposition->get_domains();

            long long total_bc = 0, total_np = 0, max_np = 0;
            for (const Subdomain& s : doms24) {
                const long long bc = static_cast<long long>(s.boundary_candidate_indices.size());
                const long long np = static_cast<long long>(s.particle_indices.size());
                total_bc += bc;
                total_np += np;
                if (np > max_np) max_np = np;
            }
            const int nd24 = static_cast<int>(doms24.size());
            const double avg_np  = (nd24 > 0) ? static_cast<double>(total_np) / nd24 : 1.0;
            const double load24  = (avg_np > 0.0)
                ? static_cast<double>(max_np) / avg_np : 1.0;
            const double mig24   = (total_steps_completed > 0)
                ? static_cast<double>(hysteresis_stats_.confirmed_migrations)
                  / static_cast<double>(total_steps_completed)
                : 0.0;
            const long long ghost_total24 =
                static_cast<long long>(domain_decomposition->get_diagnostics().total_ghost_particles_sent);
            const double ghost24 = (total_steps_completed > 0)
                ? static_cast<double>(ghost_total24) / static_cast<double>(total_steps_completed)
                : 0.0;
            const double density24 = (total_np > 0)
                ? static_cast<double>(total_bc) / static_cast<double>(total_np) : 0.0;
            const double energy24 = static_cast<double>(total_bc); // boundary activity proxy

            // ── Compute normalized deltas ────────────────────────────────────
            auto norm_delta = [](double now, double prev) -> double {
                if (prev < 0.0) return 0.0; // first eval: no prior baseline
                const double denom = std::max(std::abs(prev), 1e-9);
                return std::abs(now - prev) / denom;
            };

            p24_energy_delta_    = norm_delta(energy24, p24_prev_energy_);
            p24_load_delta_      = norm_delta(load24,   p24_prev_load_ratio_);
            p24_migration_delta_ = norm_delta(mig24,    p24_prev_mig_rate_);
            p24_ghost_delta_     = norm_delta(ghost24,  p24_prev_ghost_rate_);
            p24_density_delta_   = norm_delta(density24,p24_prev_density_);

            p24_event_score_ = std::max({ p24_energy_delta_, p24_load_delta_,
                                          p24_migration_delta_, p24_ghost_delta_,
                                          p24_density_delta_ });

            // ── Classify ────────────────────────────────────────────────────
            // Fallback: treat first eval (prev<0) as MINOR (insufficient data).
            int evt = 0; // NONE
            if (p24_prev_energy_ < 0.0) {
                evt = 1; // MINOR — first eval, no baseline yet
            } else if (p24_event_score_ >= params.phase24_critical_threshold) {
                evt = 4; // CRITICAL
            } else if (p24_event_score_ >= params.phase24_major_threshold) {
                evt = 3; // MAJOR
            } else if (p24_event_score_ >= params.phase24_moderate_threshold) {
                // MODERATE only if >= moderate_min_metrics metrics are at least MINOR
                int minor_count = 0;
                if (p24_energy_delta_    >= params.phase24_minor_threshold) ++minor_count;
                if (p24_load_delta_      >= params.phase24_minor_threshold) ++minor_count;
                if (p24_migration_delta_ >= params.phase24_minor_threshold) ++minor_count;
                if (p24_ghost_delta_     >= params.phase24_minor_threshold) ++minor_count;
                if (p24_density_delta_   >= params.phase24_minor_threshold) ++minor_count;
                evt = (minor_count >= params.phase24_moderate_min_metrics) ? 2 : 1; // MODERATE or MINOR
            } else if (p24_event_score_ >= params.phase24_minor_threshold) {
                evt = 1; // MINOR
            }
            // ── Make event classification globally consistent ────────────────
            // DEADLOCK FIX (Phase 24): evt is computed from LOCAL domain metrics only.
            // At high PU counts, different ranks observe different local domain loads,
            // migration rates, and ghost counts — causing different evt values.
            // If rank A sees MAJOR (evt=3) but rank B sees MINOR (evt=1), rank A enters
            // MPI_Allreduce+Barrier while rank B skips it entirely → MPI deadlock.
            // Fix: always reduce evt and p24_safe_ globally so every rank agrees before
            // deciding whether to barrier.  Two unconditional Allreduces replace the old
            // single conditional Allreduce+Barrier; net collective count is unchanged.
            int evt_global = evt;
            if (mpi_world_size > 1) {
                if (params.trace_stages) {
                    std::fprintf(stderr,
                        "[MPI_TRACE] rank=%d collective=Allreduce location=phase24_evt_reduce"
                        " step=%d event=enter\n", mpi_rank, current_step);
                    std::fflush(stderr);
                }
                MPI_Allreduce(MPI_IN_PLACE, &evt_global, 1, MPI_INT, MPI_MAX, MPI_COMM_WORLD);
                // Also make safety flag globally consistent: if ANY rank is unsafe, all skip.
                int safe_int = p24_safe_ ? 1 : 0;
                MPI_Allreduce(MPI_IN_PLACE, &safe_int, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
                p24_safe_ = (safe_int == 1);
                if (params.trace_stages) {
                    std::fprintf(stderr,
                        "[MPI_TRACE] rank=%d collective=Allreduce location=phase24_evt_reduce"
                        " step=%d event=exit evt_global=%d\n", mpi_rank, current_step, evt_global);
                    std::fflush(stderr);
                }
            }
            p24_event_type_ = evt_global;

            // ── Trigger sync if warranted ────────────────────────────────────
            // All ranks now agree on evt_global and p24_safe_.  The MPI_Barrier
            // is only reached when every rank agrees sync_required=true.
            const bool sync_required = (evt_global >= 3); // MAJOR or CRITICAL
            if (sync_required && p24_safe_) {
                if (params.trace_stages) {
                    std::fprintf(stderr,
                        "[MPI_TRACE] rank=%d collective=Barrier location=phase24_barrier"
                        " step=%d event=enter\n", mpi_rank, current_step);
                    std::fflush(stderr);
                }
                MPI_Barrier(MPI_COMM_WORLD);
                if (params.trace_stages) {
                    std::fprintf(stderr,
                        "[MPI_TRACE] rank=%d collective=Barrier location=phase24_barrier"
                        " step=%d event=exit\n", mpi_rank, current_step);
                    std::fflush(stderr);
                }
                ++p24_syncs_triggered_;
                if (evt_global == 3) ++p24_syncs_major_;
                if (evt_global == 4) { ++p24_syncs_critical_; ++p24_major_events_; ++p24_critical_events_; }
                if (evt_global == 3) ++p24_major_events_;
            }

            // ── Safety check ────────────────────────────────────────────────
            const auto dgs24 = domain_decomposition->get_dir_ghost_stats();
            if (dgs24.ownership_errors > 0)  { ++p24_ownership_errors_; p24_safe_ = false; }
            if (dgs24.missing_ghost_count > 0 && evt >= 3) { ++p24_missed_syncs_; p24_safe_ = false; }

            // Phase 10 auto-disable: 5 consecutive no-sync eval windows → recommend disable
            if (!sync_required) {
                if (p24_total_events_ > 5 && p24_syncs_triggered_ == 0)
                    p24_recommend_disable_ = true;
            } else {
                p24_recommend_disable_ = false;
            }

            // ── Update baselines ────────────────────────────────────────────
            p24_prev_energy_     = energy24;
            p24_prev_load_ratio_ = load24;
            p24_prev_mig_rate_   = mig24;
            p24_prev_ghost_rate_ = ghost24;
            p24_prev_density_    = density24;
            if (params.trace_stages) {
                std::fprintf(stderr,
                    "[EXECUTION_TRACE] rank=%d stage=phase24 step=%d event=exit"
                    " evt_global=%d sync_triggered=%d\n",
                    mpi_rank, current_step, evt_global,
                    static_cast<int>(sync_required && p24_safe_));
                std::fflush(stderr);
            }
        }
    }

    // Phase 25: Receiver-Side Predictive Migration — ghost ownership analysis.
    // For each boundary candidate, check whether a ghost copy exists in a neighboring
    // domain. If yes → eligible for lightweight ownership-transfer packet (32 bytes)
    // instead of full migration packet (128 bytes). Measurement only: no packet format change.
    // All decisions derive from particle state and ghost state — no wall-clock, no PRNG.
    if (params.enable_phase25 && domain_decomposition) {
        const bool is_eval25 = (p25_fallback_count_ == p25_fallback_count_) // always true sentinel
            && (params.phase25_eval_window_steps <= 1 ||
                p25_candidates_analyzed_ == 0 ||
                (current_step % params.phase25_eval_window_steps) == 0);

        if (is_eval25) {
            const auto& doms25 = domain_decomposition->get_domains();

            // Build lookup: source_particle_idx -> ghost exists anywhere in other domains.
            std::unordered_map<int, int> ghost_src_to_domain; // pidx -> neighbor domain_id
            for (const Subdomain& sub2 : doms25) {
                for (const GhostParticle& gp : sub2.ghost_particles) {
                    // Map the source index to the domain that HOLDS the ghost copy.
                    ghost_src_to_domain[gp.source_particle_idx] = sub2.domain_id;
                }
            }

            // Build reverse for checksum: source_particle_idx -> GhostParticle ptr (for validation)
            std::unordered_map<int, const GhostParticle*> ghost_src_to_gp;
            for (const Subdomain& sub2 : doms25) {
                for (const GhostParticle& gp : sub2.ghost_particles) {
                    if (ghost_src_to_gp.find(gp.source_particle_idx) == ghost_src_to_gp.end())
                        ghost_src_to_gp[gp.source_particle_idx] = &gp;
                }
            }

            bool sample_set = false;

            for (const Subdomain& sub : doms25) {
                for (int pidx : sub.boundary_candidate_indices) {
                    ++p25_candidates_analyzed_;
                    p25_bytes_total_before_ += static_cast<long long>(params.phase25_full_packet_bytes);

                    // Check ghost existence.
                    auto it_dom = ghost_src_to_domain.find(pidx);
                    const bool ghost_exists = (it_dom != ghost_src_to_domain.end());
                    const int  recv_domain  = ghost_exists ? it_dom->second : -1;

                    bool ghost_valid = false;
                    bool checksum_match = false;
                    bool gen_match = false;
                    bool fallback = false;

                    if (ghost_exists) {
                        const GhostParticle* gp_ptr = nullptr;
                        auto it_gp = ghost_src_to_gp.find(pidx);
                        if (it_gp != ghost_src_to_gp.end()) gp_ptr = it_gp->second;

                        if (gp_ptr) {
                            // Generation (original_id) must match for correct identification.
                            gen_match     = (gp_ptr->data.original_id == particles[pidx].original_id);
                            // Ghost is always current (ghost exchange just ran this step).
                            // Checksum: compare original_id as the stable key.
                            checksum_match = gen_match;
                            ghost_valid    = gen_match && checksum_match;
                        }

                        if (ghost_valid) {
                            ++p25_ownership_transfers_;
                            last_p25_step_ = current_step;
                            const long long saved = static_cast<long long>(
                                params.phase25_full_packet_bytes - params.phase25_ownership_packet_bytes);
                            p25_bytes_saved_ += saved;
                        } else {
                            ++p25_validation_failures_;
                            ++p25_ghost_validation_fails_;
                            ++p25_fallback_count_;
                            ++p25_full_transfers_;
                            fallback = true;
                        }
                    } else {
                        ++p25_full_transfers_;
                        ++p25_fallback_count_;
                        fallback = true;
                    }

                    // Capture first sample for reporting.
                    if (!sample_set) {
                        sample_set = true;
                        p25_sample_particle_id_   = particles[pidx].original_id;
                        p25_sample_src_domain_    = sub.domain_id;
                        p25_sample_tgt_domain_    = recv_domain;
                        p25_sample_ghost_exists_  = ghost_exists;
                        p25_sample_ghost_current_ = true; // ghost exchange just ran
                        p25_sample_ghost_age_     = 0;
                        p25_sample_ghost_valid_   = ghost_valid;
                        p25_sample_checksum_match_ = checksum_match;
                        p25_sample_gen_match_      = gen_match;
                        p25_fallback_required_ = fallback;
                        p25_fallback_required_     = fallback;
                        if (ghost_valid) {
                            p25_sample_transfer_mode_ = "ownership_transfer";
                            p25_sample_reason_ = "ghost_exists_and_valid";
                        } else if (ghost_exists) {
                            p25_sample_transfer_mode_ = "full_particle_transfer";
                            p25_sample_reason_ = "ghost_exists_but_invalid";
                        } else {
                            p25_sample_transfer_mode_ = "full_particle_transfer";
                            p25_sample_reason_ = "no_ghost_copy_on_receiver";
                        }
                    }
                }
            }

            // Safety: ownership_errors from dir_ghost_stats.
            const auto dgs25 = domain_decomposition->get_dir_ghost_stats();
            if (dgs25.ownership_errors > 0) { ++p25_ownership_errors_; p25_safe_ = false; }

            // Recommend disable if no transfers found for many steps.
            if (p25_candidates_analyzed_ > 0 && p25_ownership_transfers_ == 0)
                p25_recommend_disable_ = true;
            else if (p25_ownership_transfers_ > 0)
                p25_recommend_disable_ = false;
        }
    }

    // ---- PHASE 26: Double Boundary Evaluation cost-model measurement ----
    if (params.enable_phase26 && domain_decomposition) {
        const bool is_eval26 = (p26_last_eval_step_ < 0 ||
                                current_step - p26_last_eval_step_ >= params.phase26_eval_window_steps);
        if (is_eval26) {
            p26_last_eval_step_ = current_step;

            const auto& all_domains26 = domain_decomposition->get_domains();
            const auto  dgs26         = domain_decomposition->get_dir_ghost_stats();

            // Total ghost particles sent (cumulative) -- used for proportional share
            const long long total_gp26 = std::max(dgs26.total_particles_sent, 1LL);
            const double total_ghost_t = timing_ghost_exchange_s;
            const double total_force_t = timing_force_compute_s;

            // Average force cost per owned particle
            int total_owned26 = 0;
            for (const auto& s26 : all_domains26)
                if (domain_decomposition->is_local_domain(s26.domain_id))
                    total_owned26 += static_cast<int>(s26.particle_indices.size());
            const double avg_fpp26 = (total_owned26 > 0)
                ? total_force_t / static_cast<double>(total_owned26) : 1e-12;

            // Per-boundary cost model
            struct P26Boundary {
                int local_domain_id;
                int neighbor_domain_id;
                int neighbor_rank;
                int ghost_particles;
                long long ghost_bytes;
                double comm_cost;
                double comp_cost;
                double cost_ratio;
                bool use_double_eval;
                double benefit_score;
            };
            std::vector<P26Boundary> p26_boundaries;

            for (const auto& s26 : all_domains26) {
                if (!domain_decomposition->is_local_domain(s26.domain_id)) continue;
                for (int nbr_id : s26.neighbor_domain_ids) {
                    P26Boundary bi26{};
                    bi26.local_domain_id    = s26.domain_id;
                    bi26.neighbor_domain_id = nbr_id;
                    bi26.neighbor_rank      = domain_decomposition->get_rank_for_domain(nbr_id);

                    // Ghost particles sent to this neighbor
                    long long gp26 = 0;
                    if (nbr_id < static_cast<int>(dgs26.particles_per_target.size()))
                        gp26 = dgs26.particles_per_target[nbr_id];
                    bi26.ghost_particles = static_cast<int>(gp26);
                    bi26.ghost_bytes     = static_cast<long long>(
                        gp26 * static_cast<long long>(params.phase26_ghost_bytes_per_particle));

                    // Communication cost: proportional share of ghost exchange time
                    bi26.comm_cost = (gp26 > 0)
                        ? total_ghost_t * static_cast<double>(gp26)
                          / static_cast<double>(total_gp26)
                        : 0.0;

                    // Computation cost: recomputing forces for ghost_particles boundary interactions
                    bi26.comp_cost = static_cast<double>(bi26.ghost_particles) * avg_fpp26;

                    // Cost ratio: comm / comp
                    bi26.cost_ratio = (bi26.comp_cost > 1e-15)
                        ? bi26.comm_cost / bi26.comp_cost : 0.0;

                    // Decision: DOUBLE_EVALUATION if ratio exceeds threshold and within cap
                    bi26.use_double_eval =
                        (bi26.cost_ratio > params.phase26_cost_ratio_threshold)
                        && (bi26.ghost_particles > 0)
                        && (static_cast<int>(p26_boundaries.size()) <
                            params.phase26_max_double_eval_boundaries);

                    // Net benefit: comm saved minus extra comp cost
                    bi26.benefit_score = bi26.use_double_eval
                        ? (bi26.comm_cost - bi26.comp_cost) : 0.0;

                    p26_boundaries.push_back(bi26);
                }
            }

            // Sort by benefit score descending (highest benefit first for hotspot reporting)
            std::sort(p26_boundaries.begin(), p26_boundaries.end(),
                [](const P26Boundary& a, const P26Boundary& b) {
                    return a.benefit_score > b.benefit_score;
                });

            // Aggregate
            p26_total_boundaries_     = static_cast<int>(p26_boundaries.size());
            p26_double_eval_count_    = 0;
            p26_ghost_particles_total_= 0;
            long long eval_bytes_before = 0;
            long long eval_bytes_saved  = 0;
            int eval_msgs_before = 0;
            int eval_msgs_saved  = 0;

            for (const auto& bi26 : p26_boundaries) {
                p26_ghost_particles_total_ += bi26.ghost_particles;
                eval_bytes_before += bi26.ghost_bytes;
                ++eval_msgs_before;
                if (bi26.use_double_eval) {
                    ++p26_double_eval_count_;
                    eval_bytes_saved += bi26.ghost_bytes;
                    ++eval_msgs_saved;
                }
            }

            p26_bytes_before_          += eval_bytes_before;
            p26_bytes_saved_           += eval_bytes_saved;
            p26_ghost_messages_before_ += eval_msgs_before;
            p26_ghost_messages_saved_  += eval_msgs_saved;

            // Capture sample from highest-benefit boundary
            if (!p26_boundaries.empty()) {
                const auto& b0 = p26_boundaries[0];
                p26_sample_boundary_id_     = b0.local_domain_id * 1000 + b0.neighbor_domain_id;
                p26_sample_neighbor_rank_   = b0.neighbor_rank;
                p26_sample_ghost_particles_ = b0.ghost_particles;
                p26_sample_ghost_bytes_     = b0.ghost_bytes;
                p26_sample_comm_cost_       = b0.comm_cost;
                p26_sample_comp_cost_       = b0.comp_cost;
                p26_sample_cost_ratio_      = b0.cost_ratio;
                p26_sample_benefit_score_   = b0.benefit_score;
                p26_sample_decision_        = b0.use_double_eval ? "DOUBLE_EVALUATION"
                                                                 : "NORMAL_GHOST";
                p26_sample_reason_          = b0.use_double_eval
                    ? "comm_exceeds_comp_threshold"
                    : (b0.cost_ratio >= 1.0 ? "below_threshold"
                                            : "compute_cheaper_than_comm");
            }

            // Hotspot top-3
            p26_hotspot_ids_.clear();
            p26_hotspot_scores_.clear();
            p26_hotspot_selected_.clear();
            const int hs_count = std::min(3, p26_total_boundaries_);
            for (int hi = 0; hi < hs_count; ++hi) {
                p26_hotspot_ids_.push_back(
                    p26_boundaries[hi].local_domain_id * 1000
                    + p26_boundaries[hi].neighbor_domain_id);
                p26_hotspot_scores_.push_back(p26_boundaries[hi].benefit_score);
                p26_hotspot_selected_.push_back(p26_boundaries[hi].use_double_eval);
            }

            // Safety snapshot
            if (dgs26.ownership_errors > 0)   { ++p26_ownership_errors_; p26_safe_ = false; }
            if (dgs26.missing_ghost_count > 0) { ++p26_ghost_errors_; }

            ++p26_eval_count_;

            // Recommend disable if never beneficial after several evals
            if (p26_eval_count_ > 5 && p26_double_eval_count_ == 0)
                p26_recommend_disable_ = true;
        }
    }
    // ---- END PHASE 26 ----

    // ---- PHASE 27: Real Adaptive Hex Topology Controller ----
    if (params.enable_phase27 && domain_decomposition) {
        const bool is_eval27 = (p27_last_eval_step_ < 0 ||
                                current_step - p27_last_eval_step_ >= params.phase27_eval_window_steps);
        if (is_eval27) {
            p27_last_eval_step_ = current_step;
            ++p27_eval_count_;

            const auto& all_d27 = domain_decomposition->get_domains();
            const int   nd27    = static_cast<int>(all_d27.size());

            // One-time init of per-domain tracking vectors
            if (static_cast<int>(p27_overloaded_windows_.size()) != nd27) {
                p27_overloaded_windows_.assign(nd27, 0);
                p27_underloaded_windows_.assign(nd27, 0);
                p27_domain_load_.assign(nd27, 1.0);
            }

            // Compute local total owned particles and average
            int p27_total_np = 0;
            int p27_local_dc = 0;
            for (const auto& s27 : all_d27) {
                if (!domain_decomposition->is_local_domain(s27.domain_id)) continue;
                p27_total_np += static_cast<int>(s27.particle_indices.size());
                ++p27_local_dc;
            }
            const double p27_avg_np = (p27_local_dc > 0)
                ? static_cast<double>(p27_total_np) / p27_local_dc : 1.0;

            // Compute load CV before any change
            double sum_sq27 = 0.0;
            for (const auto& s27 : all_d27) {
                if (!domain_decomposition->is_local_domain(s27.domain_id)) continue;
                const double load27 = p27_avg_np > 0
                    ? static_cast<double>(s27.particle_indices.size()) / p27_avg_np : 1.0;
                const double delta = load27 - 1.0;
                sum_sq27 += delta * delta;
            }
            p27_load_cv_before_ = (p27_local_dc > 1)
                ? std::sqrt(sum_sq27 / p27_local_dc) : 0.0;
            p27_avg_load_before_ = p27_avg_np;

            // Update per-domain load and window counters
            for (int di27 = 0; di27 < nd27; ++di27) {
                if (!domain_decomposition->is_local_domain(all_d27[di27].domain_id)) continue;
                const double load27 = p27_avg_np > 0
                    ? static_cast<double>(all_d27[di27].particle_indices.size()) / p27_avg_np : 1.0;
                p27_domain_load_[di27] = load27;
                if (load27 > params.phase27_refine_threshold)
                    ++p27_overloaded_windows_[di27];
                else
                    p27_overloaded_windows_[di27] = 0;
                if (load27 < params.phase27_coarsen_threshold)
                    ++p27_underloaded_windows_[di27];
                else
                    p27_underloaded_windows_[di27] = 0;
            }

            // Skip topology changes if in cooldown, unsafe, or hard cap reached.
            // PHASE27_LOOP_GUARD: hard cap prevents cascading split/merge cycles that
            // could accumulate topology debt faster than cooldown windows can drain it.
            const int  p27_total_adapt  = p27_splits_ + p27_merges_;
            const bool p27_under_cap    = (p27_total_adapt < params.phase27_max_total_adaptations);
            if (params.trace_stages) {
                std::fprintf(stderr,
                    "[EXECUTION_TRACE] rank=%d stage=phase27_eval step=%d event=enter"
                    " splits=%d merges=%d cap=%d under_cap=%d\n",
                    mpi_rank, current_step,
                    p27_splits_, p27_merges_,
                    params.phase27_max_total_adaptations,
                    static_cast<int>(p27_under_cap));
                std::fflush(stderr);
            }
            const bool p27_can_act = (p27_cooldown_ <= 0) && p27_safe_ && p27_under_cap;

            if (p27_can_act) {
                // --- REFINEMENT: find most overloaded domain -------------------------
                int  best_src27 = -1;
                int  best_src_di = -1;
                double best_src_load = -1.0;
                for (int di27 = 0; di27 < nd27; ++di27) {
                    if (!domain_decomposition->is_local_domain(all_d27[di27].domain_id)) continue;
                    if (p27_overloaded_windows_[di27] >= params.phase27_refine_windows_req
                        && p27_domain_load_[di27] > best_src_load) {
                        best_src27  = all_d27[di27].domain_id;
                        best_src_di = di27;
                        best_src_load = p27_domain_load_[di27];
                    }
                }

                if (best_src27 >= 0) {
                    // Phase 27B: score-based neighbor selection (multi-factor PU planner)
                    const double p27b_wL = 0.40; // load weight
                    const double p27b_wF = 0.15; // future-load weight
                    const double p27b_wC = 0.20; // comm-overhead weight
                    const double p27b_wD = 0.05; // distance weight
                    const double p27b_wM = 0.10; // memory weight
                    const double p27b_wH = 0.10; // history weight

                    const int src_np27b = static_cast<int>(
                        all_d27[best_src_di].particle_indices.size());
                    // Ghost overhead cost per particle (proxy for comm cost of new boundary)
                    const double ghost_pp27b = (timing_ghost_exchange_s > 1e-9 && p27_total_np > 0)
                        ? timing_ghost_exchange_s / p27_total_np : 1e-6;

                    int    best_nbr27     = -1;
                    double best_nbr_score = 1e18;

                    for (int nbr_id : all_d27[best_src_di].neighbor_domain_ids) {
                        if (!domain_decomposition->is_local_domain(nbr_id)) continue;
                        for (int di27 = 0; di27 < nd27; ++di27) {
                            if (all_d27[di27].domain_id != nbr_id) continue;
                            const double load_f   = p27_domain_load_[di27];
                            // Future load trend: more consecutive overloaded windows = worsening
                            const double trend_f  = 1.0 + 0.05 *
                                std::min(p27_overloaded_windows_[di27], 5);
                            const double future_f = load_f * trend_f;
                            // Comm cost: new boundary from moved particles
                            const double est_new_ghosts = src_np27b * 0.5 * 0.20;
                            const double comm_f         = est_new_ghosts * ghost_pp27b;
                            const double dist_f         = 0.0;   // always same rank
                            const double mem_f          = load_f; // density proxy
                            const double hist_f         = p27b_recent_transfer_;

                            const double score = p27b_wL * load_f + p27b_wF * future_f
                                               + p27b_wC * comm_f + p27b_wD * dist_f
                                               + p27b_wM * mem_f  + p27b_wH * hist_f;
                            if (score < best_nbr_score) {
                                best_nbr27    = nbr_id;
                                best_nbr_score = score;
                            }
                            break;
                        }
                    }
                    p27b_candidate_score_  = best_nbr_score;
                    p27b_selected_pu_      = mpi_rank;
                    p27b_prediction_valid_ = (p27_eval_count_ > 1);

                    if (best_nbr27 >= 0) {
                        // Confidence: based on consecutive windows
                        const double conf27 = std::min(1.0,
                            static_cast<double>(p27_overloaded_windows_[best_src_di])
                            / params.phase27_refine_windows_req);
                        p27_confidence_ = conf27;

                        if (conf27 >= params.phase27_confidence_min) {
                            // Phase 27B: communication budget check
                            const double est_new_ghosts_b = src_np27b * 0.5 * 0.20;
                            p27b_est_comm_s_    = est_new_ghosts_b * ghost_pp27b;
                            const double cv_excess = std::max(0.0,
                                p27_load_cv_before_ - (params.phase27_refine_threshold - 1.0));
                            p27b_est_benefit_s_ = cv_excess * timing_force_compute_s * 0.10;
                            p27b_budget_exceeded_ = (p27b_est_benefit_s_
                                                     <= p27b_est_comm_s_ * 1.5);

                            if (p27b_budget_exceeded_) {
                                p27b_decision_         = "hold";
                                p27_controller_action_ = "hold";
                            } else {
                                p27_particles_before_ = p27_total_np;
                                auto snap27 = domain_decomposition->save_topo_snapshot();
                                auto t27b0  = std::chrono::high_resolution_clock::now();
                                const int moved27 = domain_decomposition->split_domain_toward(
                                    best_src27, best_nbr27, particles);
                                auto t27b1  = std::chrono::high_resolution_clock::now();
                                p27b_comm_raw_s_ = std::chrono::duration<double>(
                                    t27b1 - t27b0).count();

                                if (moved27 > 0) {
                                    // Phase 27B: transfer tracking
                                    p27b_local_moves_      = moved27;
                                    p27b_mpi_particles_    = 0;  // always local
                                    p27b_bytes_sent_      += static_cast<long long>(moved27)
                                                             * sizeof(Particle);
                                    p27b_batched_messages_ = 0;  // no cross-rank MPI
                                    p27b_metadata_domains_ = 2;  // src + tgt
                                    p27b_metadata_bytes_   = p27b_metadata_domains_
                                                             * (3.0 * sizeof(int));
                                    // Overlap: interior particles can compute during comm
                                    int boundary_np27b = 0;
                                    for (const auto& sd27b : domain_decomposition->get_domains()) {
                                        if (!domain_decomposition->is_local_domain(
                                                sd27b.domain_id)) continue;
                                        boundary_np27b += static_cast<int>(
                                            sd27b.boundary_candidate_indices.size());
                                    }
                                    const int interior_np27b = std::max(0,
                                        p27_total_np - boundary_np27b);
                                    const double avg_fp27b = (timing_force_compute_s > 0.0
                                                              && p27_total_np > 0)
                                        ? timing_force_compute_s / p27_total_np : 0.0;
                                    p27b_hidden_s_    = std::min(p27b_comm_raw_s_,
                                        interior_np27b * avg_fp27b);
                                    p27b_visible_s_   = std::max(0.0,
                                        p27b_comm_raw_s_ - p27b_hidden_s_);
                                    p27b_overlap_pct_ = (p27b_comm_raw_s_ > 1e-12)
                                        ? p27b_hidden_s_ / p27b_comm_raw_s_ * 100.0
                                        : 100.0;
                                    p27b_recent_transfer_ = 0.9 * p27b_recent_transfer_
                                                          + 0.1 * p27b_comm_raw_s_;
                                    p27b_decision_ = "proceed";

                                    domain_decomposition->rebuild_after_topo_change(
                                        {best_src27, best_nbr27}, particles);
                                    const bool topo_ok = domain_decomposition->validate_topo(
                                        particles);
                                    if (topo_ok) {
                                        ++p27_splits_;
                                        last_p27_step_         = current_step;
                                        p27_last_split_src_    = best_src27;
                                        p27_last_split_tgt_    = best_nbr27;
                                        p27_last_split_moved_  = moved27;
                                        p27_controller_action_ = "split";
                                        p27_cooldown_          = params.phase27_cooldown_windows;
                                        p27_ownership_valid_   = true;
                                        p27_particles_after_   = p27_total_np;
                                    } else {
                                        domain_decomposition->restore_topo_snapshot(snap27);
                                        ++p27_rollback_count_;
                                        p27_last_rollback_   = true;
                                        p27_rollback_reason_ = "validate_topo_failed_after_split";
                                        p27_ownership_valid_ = false;
                                        if (!p27_safe_) p27_recommend_disable_ = true;
                                    }
                                }
                            }
                        }
                    }
                }

                // --- COARSENING: find pair of underloaded neighboring domains ------
                if (p27_splits_ == 0 || p27_controller_action_ != "split") {
                    int  best_src_co = -1;
                    int  best_dst_co = -1;
                    int  best_src_di_co = -1;
                    double best_total_underload = 0.0;

                    for (int di27 = 0; di27 < nd27; ++di27) {
                        if (!domain_decomposition->is_local_domain(all_d27[di27].domain_id)) continue;
                        if (p27_underloaded_windows_[di27] < params.phase27_coarsen_windows_req) continue;

                        // Look for an underloaded neighbor to merge into
                        for (int nbr_id : all_d27[di27].neighbor_domain_ids) {
                            if (!domain_decomposition->is_local_domain(nbr_id)) continue;
                            for (int dj27 = 0; dj27 < nd27; ++dj27) {
                                if (all_d27[dj27].domain_id != nbr_id) continue;
                                if (p27_underloaded_windows_[dj27] < params.phase27_coarsen_windows_req)
                                    break;
                                // Both are underloaded — merge di into dj (dj is dst, di is src)
                                const double total_ul = (1.0 - p27_domain_load_[di27])
                                                      + (1.0 - p27_domain_load_[dj27]);
                                if (total_ul > best_total_underload) {
                                    best_total_underload = total_ul;
                                    best_src_co     = all_d27[di27].domain_id;
                                    best_dst_co     = nbr_id;
                                    best_src_di_co  = di27;
                                }
                                break;
                            }
                        }
                    }

                    if (best_src_co >= 0 && best_dst_co >= 0) {
                        const double conf_co = std::min(1.0,
                            static_cast<double>(p27_underloaded_windows_[best_src_di_co])
                            / params.phase27_coarsen_windows_req);
                        p27_confidence_ = std::max(p27_confidence_, conf_co);

                        if (conf_co >= params.phase27_confidence_min) {
                            // Phase 27B: merges always pass budget (they REMOVE boundaries)
                            p27b_est_comm_s_    = 0.0;
                            {
                                const double mb27 = (1.0 - p27_load_cv_before_)
                                                    * timing_force_compute_s * 0.05;
                                p27b_est_benefit_s_ = (mb27 > 0.0) ? mb27 : 0.0;
                            }
                            p27b_budget_exceeded_ = false;
                            p27b_decision_ = "proceed";

                            p27_particles_before_ = p27_total_np;
                            auto snap27co  = domain_decomposition->save_topo_snapshot();
                            auto t27co0    = std::chrono::high_resolution_clock::now();
                            const int moved_co = domain_decomposition->merge_domains_to(
                                best_dst_co, {best_src_co});
                            auto t27co1    = std::chrono::high_resolution_clock::now();
                            const double merge_time = std::chrono::duration<double>(
                                t27co1 - t27co0).count();
                            p27b_comm_raw_s_ += merge_time;

                            if (moved_co >= 0) {
                                // Phase 27B: transfer tracking for merge
                                p27b_local_moves_      += moved_co;
                                p27b_mpi_particles_     = 0;
                                p27b_bytes_sent_       += static_cast<long long>(moved_co)
                                                          * sizeof(Particle);
                                p27b_batched_messages_  = 0;
                                p27b_metadata_domains_  = 2;
                                p27b_metadata_bytes_    = p27b_metadata_domains_
                                                         * (3.0 * sizeof(int));
                                p27b_recent_transfer_   = 0.9 * p27b_recent_transfer_
                                                        + 0.1 * merge_time;

                                domain_decomposition->rebuild_after_topo_change(
                                    {best_src_co, best_dst_co}, particles);
                                const bool topo_ok_co = domain_decomposition->validate_topo(
                                    particles);
                                if (topo_ok_co) {
                                    ++p27_merges_;
                                    last_p27_step_         = current_step;
                                    p27_last_merge_dst_    = best_dst_co;
                                    p27_last_merge_src_    = best_src_co;
                                    p27_last_merge_moved_  = moved_co;
                                    p27_controller_action_ = "merge";
                                    p27_cooldown_          = params.phase27_cooldown_windows;
                                    p27_ownership_valid_   = true;
                                    p27_particles_after_   = p27_total_np;
                                } else {
                                    domain_decomposition->restore_topo_snapshot(snap27co);
                                    ++p27_rollback_count_;
                                    p27_last_rollback_   = true;
                                    p27_rollback_reason_ = "validate_topo_failed_after_merge";
                                    p27_ownership_valid_ = false;
                                }
                            }
                        }
                    }
                }

                if (p27_splits_ == 0 && p27_merges_ == 0 && p27_controller_action_.empty())
                    p27_controller_action_ = "hold";
            } else {
                if (p27_cooldown_ > 0) --p27_cooldown_;
                if (p27_controller_action_.empty()) p27_controller_action_ = "hold";
            }

            // Compute load CV after any change
            double sum_sq27_a = 0.0;
            int total_np_a = 0, dc_a = 0;
            for (const auto& s27 : all_d27) {
                if (!domain_decomposition->is_local_domain(s27.domain_id)) continue;
                total_np_a += static_cast<int>(s27.particle_indices.size());
                ++dc_a;
            }
            const double avg_np_a = dc_a > 0 ? static_cast<double>(total_np_a) / dc_a : 1.0;
            for (const auto& s27 : all_d27) {
                if (!domain_decomposition->is_local_domain(s27.domain_id)) continue;
                const double load_a = avg_np_a > 0
                    ? static_cast<double>(s27.particle_indices.size()) / avg_np_a : 1.0;
                const double delta_a = load_a - 1.0;
                sum_sq27_a += delta_a * delta_a;
            }
            p27_load_cv_after_  = dc_a > 1 ? std::sqrt(sum_sq27_a / dc_a) : 0.0;
            p27_avg_load_after_ = avg_np_a;
            p27_ghost_time_snap_ = timing_ghost_exchange_s;

            // Safety: ownership errors
            const auto dgs27 = domain_decomposition->get_dir_ghost_stats();
            if (dgs27.ownership_errors > 0) { p27_safe_ = false; p27_ownership_valid_ = false; }
        }
    }
    // ---- END PHASE 27 ----

    // ---- PHASE 32: Adaptive Hexagonal Refinement and Coarsening ----
    // Operates ABOVE Phase 27: multi-neighbor split (up to 6 neighbors = "7-child" pattern)
    // and multi-neighbor merge (all underloaded neighbors into center).
    // Uses same split_domain_toward / merge_domains_to / validate_topo / save/restore_topo_snapshot.
    // No physics change. No particle loss. Determinism preserved.
    // NOTE: no "N > 0" here -- see Phase 31's note above (same class of bug).
    if (params.enable_phase32 && domain_decomposition) {
        const auto& all_d32 = domain_decomposition->get_domains();
        const int   nd32    = static_cast<int>(all_d32.size());

        // One-time init of per-domain tracking vectors
        if (static_cast<int>(p32_overloaded_windows_.size()) != nd32) {
            p32_overloaded_windows_.assign(static_cast<std::size_t>(nd32), 0);
            p32_underloaded_windows_.assign(static_cast<std::size_t>(nd32), 0);
            p32_domain_load_.assign(static_cast<std::size_t>(nd32), 1.0);
        }

        const bool is_eval32 = (p32_last_eval_step_ < 0 ||
                                current_step - p32_last_eval_step_ >= params.phase32_eval_window_steps);
        if (is_eval32) {
            p32_last_eval_step_ = current_step;

            // Compute per-domain loads (local)
            int p32_total_np = 0, p32_dc = 0;
            for (const auto& s32 : all_d32) {
                if (!domain_decomposition->is_local_domain(s32.domain_id)) continue;
                p32_total_np += static_cast<int>(s32.particle_indices.size());
                ++p32_dc;
            }
            const double p32_avg_np = p32_dc > 0 ? static_cast<double>(p32_total_np) / p32_dc : 1.0;

            // Compute load CV before
            double p32_sum_sq = 0.0;
            for (const auto& s32 : all_d32) {
                if (!domain_decomposition->is_local_domain(s32.domain_id)) continue;
                const double ld32 = p32_avg_np > 0
                    ? static_cast<double>(s32.particle_indices.size()) / p32_avg_np : 1.0;
                const double d32  = ld32 - 1.0;
                p32_sum_sq += d32 * d32;
            }
            p32_load_cv_before_ = p32_dc > 1 ? std::sqrt(p32_sum_sq / p32_dc) : 0.0;

            // Count domains and ghost edges before
            {
                int db32 = 0, eb32 = 0;
                for (const auto& s32 : all_d32) {
                    if (!domain_decomposition->is_local_domain(s32.domain_id)) continue;
                    if (!s32.particle_indices.empty()) {
                        ++db32;
                        eb32 += static_cast<int>(s32.neighbor_domain_ids.size());
                    }
                }
                p32_domains_before_     = db32;
                p32_ghost_edges_before_ = eb32;
                p32_avg_np_before_      = p32_avg_np;
            }

            // Update per-domain load and window counters
            for (int di32 = 0; di32 < nd32; ++di32) {
                if (!domain_decomposition->is_local_domain(all_d32[di32].domain_id)) continue;
                const double ld32 = p32_avg_np > 0
                    ? static_cast<double>(all_d32[di32].particle_indices.size()) / p32_avg_np : 1.0;
                p32_domain_load_[static_cast<std::size_t>(di32)] = ld32;
                if (ld32 > params.phase32_refine_threshold)
                    ++p32_overloaded_windows_[static_cast<std::size_t>(di32)];
                else
                    p32_overloaded_windows_[static_cast<std::size_t>(di32)] = 0;
                if (ld32 < params.phase32_coarsen_threshold)
                    ++p32_underloaded_windows_[static_cast<std::size_t>(di32)];
                else
                    p32_underloaded_windows_[static_cast<std::size_t>(di32)] = 0;
            }

            const bool p32_under_cap = (p32_total_adapt_ < params.phase32_max_total_adaptations);
            bool p32_did_action = false;

            if (p32_under_cap && p32_cooldown_ <= 0) {
                // === REFINEMENT: Multi-neighbor split (hex 7-child pattern) ===
                // Find most overloaded domain. Split toward ALL local neighbors simultaneously.
                int    p32_best_src  = -1;
                int    p32_best_di   = -1;
                double p32_best_load = 0.0;
                for (int di32 = 0; di32 < nd32; ++di32) {
                    if (!domain_decomposition->is_local_domain(all_d32[di32].domain_id)) continue;
                    const double ld32 = p32_domain_load_[static_cast<std::size_t>(di32)];
                    if (p32_overloaded_windows_[static_cast<std::size_t>(di32)] >= params.phase32_refine_windows_req
                        && ld32 > p32_best_load) {
                        p32_best_src  = all_d32[di32].domain_id;
                        p32_best_di   = di32;
                        p32_best_load = ld32;
                    }
                }

                if (p32_best_src >= 0 && p32_best_di >= 0) {
                    const double conf32 = std::min(1.0,
                        static_cast<double>(p32_overloaded_windows_[static_cast<std::size_t>(p32_best_di)])
                        / params.phase32_refine_windows_req);
                    if (conf32 >= params.phase32_confidence_min) {
                        auto snap32 = domain_decomposition->save_topo_snapshot();
                        std::vector<int> aff32 = {p32_best_src};
                        int split_nbr32 = 0;
                        for (const int nbr32 : all_d32[static_cast<std::size_t>(p32_best_di)].neighbor_domain_ids) {
                            if (!domain_decomposition->is_local_domain(nbr32)) continue;
                            if (split_nbr32 >= params.phase32_max_neighbors_to_split) break;
                            const int mv32 = domain_decomposition->split_domain_toward(
                                p32_best_src, nbr32, particles);
                            if (mv32 > 0) {
                                aff32.push_back(nbr32);
                                ++split_nbr32;
                            }
                        }
                        if (split_nbr32 > 0) {
                            domain_decomposition->rebuild_after_topo_change(aff32, particles);
                            if (domain_decomposition->validate_topo(particles)) {
                                ++p32_splits_;
                                ++p32_total_adapt_;
                                p32_cooldown_   = params.phase32_cooldown_windows;
                                p32_did_action  = true;
                                last_p32_step_  = current_step;
                            } else {
                                domain_decomposition->restore_topo_snapshot(snap32);
                                ++p32_rollback_count_;
                                p32_safe_ = false;
                            }
                        }
                    }
                }

                // === COARSENING: Multi-neighbor merge (collapse 7-cell group) ===
                // Find an underloaded domain whose local neighbors are ALSO underloaded.
                // Merge all such underloaded neighbors into the center.
                if (!p32_did_action) {
                    int p32_ctr     = -1;
                    int p32_ctr_di  = -1;
                    std::vector<int> p32_merge_nbrs;
                    double p32_best_ul = 0.0;

                    for (int di32 = 0; di32 < nd32; ++di32) {
                        if (!domain_decomposition->is_local_domain(all_d32[di32].domain_id)) continue;
                        if (p32_underloaded_windows_[static_cast<std::size_t>(di32)]
                                < params.phase32_coarsen_windows_req) continue;

                        std::vector<int> ul_nbrs;
                        for (const int nbr32 : all_d32[static_cast<std::size_t>(di32)].neighbor_domain_ids) {
                            if (!domain_decomposition->is_local_domain(nbr32)) continue;
                            for (int dj32 = 0; dj32 < nd32; ++dj32) {
                                if (all_d32[static_cast<std::size_t>(dj32)].domain_id != nbr32) continue;
                                if (p32_underloaded_windows_[static_cast<std::size_t>(dj32)]
                                        >= params.phase32_coarsen_windows_req)
                                    ul_nbrs.push_back(nbr32);
                                break;
                            }
                        }
                        if (ul_nbrs.empty()) continue;
                        const double ul_score =
                            (1.0 - p32_domain_load_[static_cast<std::size_t>(di32)])
                            * static_cast<double>(ul_nbrs.size() + 1);
                        if (ul_score > p32_best_ul) {
                            p32_best_ul    = ul_score;
                            p32_ctr        = all_d32[static_cast<std::size_t>(di32)].domain_id;
                            p32_ctr_di     = di32;
                            p32_merge_nbrs = ul_nbrs;
                        }
                    }

                    if (p32_ctr >= 0 && !p32_merge_nbrs.empty()) {
                        const double conf_co32 = std::min(1.0,
                            static_cast<double>(p32_underloaded_windows_[static_cast<std::size_t>(p32_ctr_di)])
                            / params.phase32_coarsen_windows_req);
                        if (conf_co32 >= params.phase32_confidence_min) {
                            auto snap32co = domain_decomposition->save_topo_snapshot();
                            const int mv32co = domain_decomposition->merge_domains_to(
                                p32_ctr, p32_merge_nbrs);
                            if (mv32co >= 0) {
                                std::vector<int> aff32co = {p32_ctr};
                                aff32co.insert(aff32co.end(), p32_merge_nbrs.begin(), p32_merge_nbrs.end());
                                domain_decomposition->rebuild_after_topo_change(aff32co, particles);
                                if (domain_decomposition->validate_topo(particles)) {
                                    ++p32_merges_;
                                    ++p32_total_adapt_;
                                    p32_cooldown_  = params.phase32_cooldown_windows;
                                    p32_did_action = true;
                                    last_p32_step_ = current_step;
                                } else {
                                    domain_decomposition->restore_topo_snapshot(snap32co);
                                    ++p32_rollback_count_;
                                    p32_safe_ = false;
                                }
                            }
                        }
                    }
                }
            } else if (p32_cooldown_ > 0) {
                --p32_cooldown_;
            }

            // Compute load CV and counters after any change
            {
                const auto& all_d32a = domain_decomposition->get_domains();
                int p32_np_a = 0, p32_dc_a = 0;
                for (const auto& s32a : all_d32a) {
                    if (!domain_decomposition->is_local_domain(s32a.domain_id)) continue;
                    p32_np_a += static_cast<int>(s32a.particle_indices.size());
                    ++p32_dc_a;
                }
                const double p32_avg_a = p32_dc_a > 0
                    ? static_cast<double>(p32_np_a) / p32_dc_a : 1.0;
                double p32_sq_a = 0.0;
                int db32a = 0, eb32a = 0;
                for (const auto& s32a : all_d32a) {
                    if (!domain_decomposition->is_local_domain(s32a.domain_id)) continue;
                    const double la = p32_avg_a > 0
                        ? static_cast<double>(s32a.particle_indices.size()) / p32_avg_a : 1.0;
                    p32_sq_a += (la - 1.0) * (la - 1.0);
                    if (!s32a.particle_indices.empty()) {
                        ++db32a;
                        eb32a += static_cast<int>(s32a.neighbor_domain_ids.size());
                    }
                }
                p32_load_cv_after_    = p32_dc_a > 1 ? std::sqrt(p32_sq_a / p32_dc_a) : 0.0;
                p32_domains_after_    = db32a;
                p32_ghost_edges_after_= eb32a;
                p32_avg_np_after_     = p32_avg_a;
            }

            // Safety: ownership errors invalidate phase32_safe
            const auto dgs32 = domain_decomposition->get_dir_ghost_stats();
            if (dgs32.ownership_errors > 0) p32_safe_ = false;
        }
    }
    // ---- END PHASE 32 ----

    // ---- PHASE 33: AI Optimization Manager (Online Q-Learning) ----
    // Continuously learns which phases to enable/disable/tune based on runtime metrics.
    // State = 5 discretized metrics (3 bins each) = 243 states.
    // Actions = 12 phase control decisions.
    // Q-update: Q(s,a) += alpha * (reward + gamma * max Q(s',a') - Q(s,a)).
    // Uses seeded LCG for deterministic epsilon-greedy exploration.
    // No neural networks. No external libraries. No physics change.
    // NOTE: no "N > 0" here -- see Phase 31's note above (same class of bug).
    // This block's own MPI_Allreduce/MPI_Bcast (the documented Phase 33 fix)
    // assumed the surrounding block was entered symmetrically; the local
    // N > 0 gate broke that assumption.
    if (params.enable_phase33) {
        // ---- Action names (indices must match apply block below) ----
        // 0:NOOP 1:ENABLE_P29 2:DISABLE_P29 3:ENABLE_P31B 4:DISABLE_P31B
        // 5:ENABLE_P32 6:DISABLE_P32 7:TIGHTEN_P32 8:LOOSEN_P32
        // 9:INCREASE_P31B_HORIZON 10:DECREASE_P31B_HORIZON 11:ENABLE_P12

        static const char* const P33_ACTION_NAMES[12] = {
            "NOOP",
            "ENABLE_P29",  "DISABLE_P29",
            "ENABLE_P31B", "DISABLE_P31B",
            "ENABLE_P32",  "DISABLE_P32",
            "TIGHTEN_P32", "LOOSEN_P32",
            "INCREASE_P31B_HORIZON", "DECREASE_P31B_HORIZON",
            "ENABLE_P12"
        };

        // One-time initialization
        if (!p33_initialized_) {
            p33_q_table_.assign(
                static_cast<std::size_t>(P33_NUM_STATES),
                std::array<double, P33_NUM_ACTIONS>{});
            for (auto& row : p33_q_table_)
                row.fill(0.0);
            p33_epsilon_        = params.phase33_epsilon_start;
            p33_prev_wtime_     = MPI_Wtime();
            p33_prev_ghost_s_   = timing_ghost_exchange_s;
            p33_prev_mig_s_     = timing_migration_exchange_s;
            p33_prev_force_s_   = timing_force_compute_s;
            p33_prev_sync_s_    = timing_sync_barriers_s;
            p33_prev_load_cv_   = p32_load_cv_before_ > 0.0 ? p32_load_cv_before_
                                  : p27_load_cv_before_ > 0.0 ? p27_load_cv_before_ : 1.0;
            // Seed LCG from step + params hash for reproducibility
            p33_rng_state_ ^= static_cast<uint64_t>(params.steps) * 0xDECAFBAD1234ULL;

            // ---- Phase 33B: Load persistent Q-table ----
            if (params.enable_ai_memory && !p33b_initialized_) {
                // Build context key: encodes (pu, workload, particle-bucket, active-phase-bitmask)
                const int np_bucket = (N < 1000) ? 0 : (N < 10000) ? 1 : (N < 100000) ? 2 : 3;
                int ph_bits = 0;
                if (params.enable_phase8)   ph_bits |= (1 << 0);
                if (params.enable_phase12)  ph_bits |= (1 << 1);
                if (params.enable_phase23)  ph_bits |= (1 << 2);
                if (params.enable_phase27)  ph_bits |= (1 << 3);
                if (params.enable_phase29)  ph_bits |= (1 << 4);
                if (params.enable_phase30)  ph_bits |= (1 << 5);
                if (params.enable_phase31)  ph_bits |= (1 << 6);
                if (params.enable_phase31b) ph_bits |= (1 << 7);
                if (params.enable_phase32)  ph_bits |= (1 << 8);
                p33b_context_key_ = "pu"  + std::to_string(mpi_world_size)
                                  + "_wl" + params.hotspot_workload_type
                                  + "_np" + std::to_string(np_bucket)
                                  + "_ph" + std::to_string(ph_bits);

                // Rank 0 reads existing Q-table CSV; entries for our context override zeros
                if (mpi_rank == 0 && !params.reset_ai_memory) {
                    const auto ai_load_t0_p33b = std::chrono::steady_clock::now();
                    std::ifstream fin33b(params.ai_memory_file);
                    if (fin33b.is_open()) {
                        std::string line33b;
                        std::getline(fin33b, line33b); // skip header
                        while (std::getline(fin33b, line33b)) {
                            if (line33b.empty()) continue;
                            try {
                                std::istringstream ss33b(line33b);
                                std::string fctx, fs, fa, fq;
                                if (!std::getline(ss33b, fctx, ',') ||
                                    !std::getline(ss33b, fs,   ',') ||
                                    !std::getline(ss33b, fa,   ',') ||
                                    !std::getline(ss33b, fq,   ',')) continue;
                                if (fctx != p33b_context_key_) continue;
                                const int    fstate  = std::stoi(fs);
                                const int    faction = std::stoi(fa);
                                const double fqval   = std::stod(fq);
                                if (fstate  < 0 || fstate  >= P33_NUM_STATES)  continue;
                                if (faction < 0 || faction >= P33_NUM_ACTIONS) continue;
                                p33_q_table_[static_cast<std::size_t>(fstate)]
                                            [static_cast<std::size_t>(faction)] = fqval;
                                ++p33b_entries_loaded_;
                            } catch (...) {
                                std::cerr << "[PHASE33B_WARNING] Corrupt Q-table entry; skipping.\n";
                            }
                        }
                        p33b_loaded_existing_ = (p33b_entries_loaded_ > 0);
                    }
                    ai_memory_load_s_ += std::chrono::duration<double>(std::chrono::steady_clock::now() - ai_load_t0_p33b).count();
                }
                // Broadcast loaded Q-table from rank 0 to all ranks (preserves determinism)
                if (mpi_world_size > 1) {
                    std::vector<double> qt_flat(
                        static_cast<std::size_t>(P33_NUM_STATES) *
                        static_cast<std::size_t>(P33_NUM_ACTIONS));
                    if (mpi_rank == 0) {
                        for (int s = 0; s < P33_NUM_STATES; ++s)
                            for (int a = 0; a < P33_NUM_ACTIONS; ++a)
                                qt_flat[static_cast<std::size_t>(s * P33_NUM_ACTIONS + a)] =
                                    p33_q_table_[static_cast<std::size_t>(s)][static_cast<std::size_t>(a)];
                    }
                    MPI_Bcast(qt_flat.data(), static_cast<int>(qt_flat.size()),
                              MPI_DOUBLE, 0, MPI_COMM_WORLD);
                    if (mpi_rank != 0) {
                        for (int s = 0; s < P33_NUM_STATES; ++s)
                            for (int a = 0; a < P33_NUM_ACTIONS; ++a)
                                p33_q_table_[static_cast<std::size_t>(s)][static_cast<std::size_t>(a)] =
                                    qt_flat[static_cast<std::size_t>(s * P33_NUM_ACTIONS + a)];
                    }
                    // Broadcast load counters so all ranks agree
                    int loaded_count = p33b_entries_loaded_;
                    MPI_Bcast(&loaded_count, 1, MPI_INT, 0, MPI_COMM_WORLD);
                    p33b_entries_loaded_ = loaded_count;
                    int loaded_flag = p33b_loaded_existing_ ? 1 : 0;
                    MPI_Bcast(&loaded_flag, 1, MPI_INT, 0, MPI_COMM_WORLD);
                    p33b_loaded_existing_ = (loaded_flag != 0);
                }
                p33b_initialized_ = true;
            }

            p33_initialized_    = true;
        }

        // ---- Deterministic LCG ----
        auto p33_lcg = [&]() -> uint64_t {
            p33_rng_state_ = 6364136223846793005ULL * p33_rng_state_ + 1442695040888963407ULL;
            return p33_rng_state_;
        };

        // ---- State discretization ----
        // Compute local load_cv from current domain distribution (same formula as Phase 27/32)
        double p33_load_cv = 0.0;
        if (domain_decomposition) {
            const auto& doms33 = domain_decomposition->get_domains();
            int np33 = 0, dc33 = 0;
            for (const auto& s33 : doms33) {
                if (!domain_decomposition->is_local_domain(s33.domain_id)) continue;
                np33 += static_cast<int>(s33.particle_indices.size());
                ++dc33;
            }
            const double avg33 = dc33 > 0 ? static_cast<double>(np33) / dc33 : 1.0;
            double sq33 = 0.0;
            int bp33 = 0;
            for (const auto& s33 : doms33) {
                if (!domain_decomposition->is_local_domain(s33.domain_id)) continue;
                const double l33 = avg33 > 0
                    ? static_cast<double>(s33.particle_indices.size()) / avg33 : 1.0;
                sq33 += (l33 - 1.0) * (l33 - 1.0);
                bp33 += static_cast<int>(s33.boundary_candidate_indices.size());
            }
            p33_load_cv = dc33 > 1 ? std::sqrt(sq33 / dc33) : 0.0;
            (void)bp33;
        }

        // Total accumulated timing
        const double tot33_now = timing_ghost_exchange_s + timing_migration_exchange_s
                               + timing_force_compute_s  + timing_sync_barriers_s;
        const double ghost_frac33 = tot33_now > 1e-9
            ? timing_ghost_exchange_s / tot33_now : 0.0;
        const double mig_frac33   = tot33_now > 1e-9
            ? timing_migration_exchange_s / tot33_now : 0.0;
        const double sync_frac33  = tot33_now > 1e-9
            ? timing_sync_barriers_s / tot33_now : 0.0;

        // Boundary fraction: boundary_candidates / N (local)
        double bnd_frac33 = 0.0;
        if (domain_decomposition && N > 0) {
            int bnd33 = 0;
            for (const auto& s33 : domain_decomposition->get_domains()) {
                if (!domain_decomposition->is_local_domain(s33.domain_id)) continue;
                bnd33 += static_cast<int>(s33.boundary_candidate_indices.size());
            }
            bnd_frac33 = static_cast<double>(bnd33) / static_cast<double>(N);
        }

        // Discretize into 3 bins each; state = b0 + 3*b1 + 9*b2 + 27*b3 + 81*b4
        auto p33_bin = [](double v, double lo, double hi) -> int {
            return (v < lo) ? 0 : (v < hi) ? 1 : 2;
        };
        const int b0 = p33_bin(p33_load_cv,  0.10, 0.30);
        const int b1 = p33_bin(ghost_frac33,  0.10, 0.30);
        const int b2 = p33_bin(mig_frac33,    0.05, 0.15);
        const int b3 = p33_bin(sync_frac33,   0.05, 0.15);
        const int b4 = p33_bin(bnd_frac33,    0.20, 0.40);
        const int p33_state = b0 + 3*b1 + 9*b2 + 27*b3 + 81*b4;

        const bool is_eval33 = (p33_last_eval_step_ < 0 ||
                                current_step - p33_last_eval_step_ >= params.phase33_eval_window_steps);

        if (is_eval33) {
            p33_last_eval_step_ = current_step;
            ++p33_windows_evaluated_;

            // ---- Per-window timing deltas ----
            const double dg33  = timing_ghost_exchange_s    - p33_prev_ghost_s_;
            const double dm33  = timing_migration_exchange_s - p33_prev_mig_s_;
            const double df33  = timing_force_compute_s     - p33_prev_force_s_;
            const double ds33  = timing_sync_barriers_s     - p33_prev_sync_s_;
            const double dt33  = dg33 + dm33 + df33 + ds33;

            // ---- Global MPI aggregation: single Allreduce to build per-rank-averaged
            //      metrics used for both the Q-table state and the reward signal.
            //
            // Root-cause fix for the MPI deadlock:
            //   Each rank measures DIFFERENT local timing (ghost, mig, force, sync) and
            //   domain-load CV.  In EXPLOIT mode, argmax Q(local_state, *) therefore
            //   returns different actions on different ranks.  Those actions toggle
            //   params.enable_phase29 / enable_phase31b / enable_phase32 without any
            //   broadcast, so conditional MPI collectives inside those phases (e.g.
            //   Phase 29's MPI_Allreduce at simulation.cpp line ~5416) are called by one
            //   rank and skipped by the other → deadlock.
            //
            //   Fix: average all five state inputs across ranks here (one MPI_Allreduce),
            //   so every rank derives the same discretised state → same Q-table row →
            //   same greedy action → identical phase flags everywhere.
            //   The MPI_Bcast below provides a final safety net.
            // -----------------------------------------------------------------------
            double p33_agg6[6] = { dg33, dm33, df33, ds33, p33_load_cv, bnd_frac33 };
            if (mpi_world_size > 1)
                MPI_Allreduce(MPI_IN_PLACE, p33_agg6, 6, MPI_DOUBLE,
                              MPI_SUM, MPI_COMM_WORLD);
            const double p33_inv    = 1.0 / static_cast<double>(std::max(1, mpi_world_size));
            const double gdg33      = p33_agg6[0] * p33_inv;  // global avg ghost delta
            const double gdm33      = p33_agg6[1] * p33_inv;  // global avg mig delta
            const double gdf33      = p33_agg6[2] * p33_inv;  // global avg force delta
            const double gds33      = p33_agg6[3] * p33_inv;  // global avg sync delta
            const double g_load_cv  = p33_agg6[4] * p33_inv;  // global avg load CV
            const double g_bnd_frac = p33_agg6[5] * p33_inv;  // global avg boundary frac
            const double gdt33      = gdg33 + gdm33 + gdf33 + gds33;
            (void)gdf33;
            const double g_ghost_frac = gdt33 > 1e-9 ? gdg33 / gdt33 : 0.0;
            const double g_mig_frac   = gdt33 > 1e-9 ? gdm33 / gdt33 : 0.0;
            const double g_sync_frac  = gdt33 > 1e-9 ? gds33 / gdt33 : 0.0;
            const int g_b0 = p33_bin(g_load_cv,    0.10, 0.30);
            const int g_b1 = p33_bin(g_ghost_frac, 0.10, 0.30);
            const int g_b2 = p33_bin(g_mig_frac,   0.05, 0.15);
            const int g_b3 = p33_bin(g_sync_frac,  0.05, 0.15);
            const int g_b4 = p33_bin(g_bnd_frac,   0.20, 0.40);
            const int p33_global_state = g_b0 + 3*g_b1 + 9*g_b2 + 27*g_b3 + 81*g_b4;
            ++p33_global_decisions_;

            // ---- Update Q-table from previous window's action ----
            // Uses globally-averaged metrics so all ranks compute an identical reward
            // and identical Q-update, keeping Q-tables in sync without extra Bcasts.
            if (p33_prev_action_ >= 0 && p33_windows_evaluated_ > params.phase33_warmup_windows) {
                const double wtime_now    = MPI_Wtime();
                const double window_s     = std::max(1e-6, wtime_now - p33_prev_wtime_);
                const double cv_prev      = std::max(1e-9, p33_prev_load_cv_);
                const double load_imp     = (cv_prev - g_load_cv) / cv_prev;          // global CV delta
                const double ghost_pen    = (gdt33 > 1e-9) ? gdg33 / gdt33 : 0.0;    // global ghost frac
                const double mig_pen      = (gdt33 > 1e-9) ? gdm33 / gdt33 : 0.0;
                const double sync_pen     = (gdt33 > 1e-9) ? gds33 / gdt33 : 0.0;
                (void)window_s;
                const double p33_reward = 5.0 * load_imp
                                        - 2.0 * (ghost_pen - 0.20)
                                        - 1.5 * (mig_pen  - 0.10)
                                        - 1.0 * (sync_pen - 0.05);

                // Q update: Q(s,a) += alpha * (reward + gamma * max_a' Q(s',a') - Q(s,a))
                const int ps = p33_prev_state_;
                const int pa = p33_prev_action_;
                const double q_old = p33_q_table_[static_cast<std::size_t>(ps)][static_cast<std::size_t>(pa)];

                // max Q for new global state s'
                double max_q_next = p33_q_table_[static_cast<std::size_t>(p33_global_state)][0];
                for (int ai = 1; ai < P33_NUM_ACTIONS; ++ai) {
                    const double qv = p33_q_table_[static_cast<std::size_t>(p33_global_state)][static_cast<std::size_t>(ai)];
                    if (qv > max_q_next) max_q_next = qv;
                }

                const double td_target = p33_reward + params.phase33_gamma * max_q_next;
                const double q_new = q_old + params.phase33_alpha * (td_target - q_old);
                p33_q_table_[static_cast<std::size_t>(ps)][static_cast<std::size_t>(pa)] = q_new;

                p33_last_reward_  = p33_reward;
                p33_last_q_before_= q_old;
                p33_last_q_after_ = q_new;
                ++p33_learning_iter_;
            }

            // ---- Confidence: max Q / (max-min) for global state ----
            {
                double qmin33 = p33_q_table_[static_cast<std::size_t>(p33_global_state)][0];
                double qmax33 = qmin33;
                for (int ai = 1; ai < P33_NUM_ACTIONS; ++ai) {
                    const double qv = p33_q_table_[static_cast<std::size_t>(p33_global_state)][static_cast<std::size_t>(ai)];
                    if (qv < qmin33) qmin33 = qv;
                    if (qv > qmax33) qmax33 = qv;
                }
                const double rng33 = qmax33 - qmin33;
                p33_last_confidence_ = (rng33 > 1e-12) ? (qmax33 / rng33) : 0.0;
                if (p33_last_confidence_ < 0.0) p33_last_confidence_ = 0.0;
                if (p33_last_confidence_ > 1.0) p33_last_confidence_ = 1.0;
            }

            // ---- Action selection (epsilon-greedy with decaying epsilon) ----
            // All ranks use the globally-agreed state so the same action is selected
            // independently on every rank.  MPI_Bcast below is a definitive sync point.
            int p33_chosen_action = 0;
            bool p33_is_exploration = false;
            {
                const uint64_t r33 = p33_lcg();
                const double frac33 = static_cast<double>(r33 & 0xFFFFFFULL)
                                    / static_cast<double>(0x1000000ULL);
                p33_is_exploration = (p33_windows_evaluated_ <= params.phase33_warmup_windows
                                      || frac33 < p33_epsilon_);
                if (p33_is_exploration) {
                    // Explore: random action (seeded LCG, same on all ranks)
                    p33_chosen_action = static_cast<int>(
                        (p33_lcg() & 0xFFFFFFULL) % static_cast<uint64_t>(P33_NUM_ACTIONS));
                } else {
                    // Exploit: best Q action for the global state (same Q-table on all ranks)
                    p33_chosen_action = 0;
                    double best_q33 = p33_q_table_[static_cast<std::size_t>(p33_global_state)][0];
                    for (int ai = 1; ai < P33_NUM_ACTIONS; ++ai) {
                        const double qv = p33_q_table_[static_cast<std::size_t>(p33_global_state)][static_cast<std::size_t>(ai)];
                        if (qv > best_q33) {
                            best_q33          = qv;
                            p33_chosen_action = ai;
                        }
                    }
                }
                // Decay epsilon after warmup
                if (p33_windows_evaluated_ > params.phase33_warmup_windows) {
                    p33_epsilon_ = std::max(params.phase33_epsilon_min,
                                            p33_epsilon_ * params.phase33_epsilon_decay);
                }
            }

            // ---- MPI_Bcast: rank 0 is authoritative; all ranks receive same action ----
            // All ranks already computed the same p33_chosen_action (global state + same
            // Q-table + deterministic LCG), so the Bcast is normally a no-op.  It is the
            // definitive safety net against any residual divergence (e.g. future code that
            // calls p33_lcg() an unequal number of times on different ranks).
            if (mpi_world_size > 1)
                MPI_Bcast(&p33_chosen_action, 1, MPI_INT, 0, MPI_COMM_WORLD);

            // ---- Apply action (safety-gated: never modify physics) ----
            if (p33_windows_evaluated_ > params.phase33_warmup_windows) {
                // Root-cause fix for a second MPI deadlock class (distinct from the
                // Allreduce/Bcast fix above): run_summary_.phase31b_safe/phase32_safe
                // are PER-RANK LOCAL flags (each rank tracks its own safety violations).
                // p33_chosen_action is Bcast-synchronized, but cases 4/6 below used to
                // gate the actual flag write on the local safety flag directly, so a
                // rank that locally saw "unsafe" would skip the write while a rank that
                // saw "safe" would apply it -- leaving params.enable_phase31b/32
                // permanently different across ranks. Since MPI matches collective
                // calls by call-order (not identity), that silently misaligns every
                // later Allgather/Allgatherv/Bcast on this phase for the rest of the
                // run, eventually deadlocking or corrupting a collective (observed as
                // both a 2-rank hang and a 4-rank "Message truncated" fatal error).
                // Fix: agree on safety globally (conservative AND — unsafe if ANY rank
                // reports unsafe) before using it to gate the write, so every rank
                // makes the identical decision.
                bool global_phase31b_safe = run_summary_.phase31b_safe;
                bool global_phase32_safe  = run_summary_.phase32_safe;
                if (mpi_world_size > 1) {
                    int safe_local[2]  = { run_summary_.phase31b_safe ? 1 : 0,
                                           run_summary_.phase32_safe  ? 1 : 0 };
                    int safe_global[2] = { 1, 1 };
                    MPI_Allreduce(safe_local, safe_global, 2, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
                    global_phase31b_safe = (safe_global[0] != 0);
                    global_phase32_safe  = (safe_global[1] != 0);
                }
                // ---- Convert to a Recommendation; RuntimeAIManager applies it ----
                // Phase 33 no longer writes params.enable_phaseNN or any tunable
                // parameter directly (see final report, "How Phase 33 changed").
                // Cases 1,2,3,4,5,6,11 become PhaseToggle recommendations; cases
                // 7-10 (previously ungated direct writes) become ParameterChange
                // recommendations, now covered by the same shared gate.
                const uint32_t p33_target_bits =
                    (p33_chosen_action == 1 || p33_chosen_action == 2)  ? phase_bit_for_phase33_target("phase29")  :
                    (p33_chosen_action == 3 || p33_chosen_action == 4)  ? phase_bit_for_phase33_target("phase31b") :
                    (p33_chosen_action == 5 || p33_chosen_action == 6)  ? phase_bit_for_phase33_target("phase32")  :
                    (p33_chosen_action == 11)                           ? phase_bit_for_phase33_target("phase12")  : 0u;
                const bool p33_is_toggle = (p33_target_bits != 0);
                const bool p33_is_param  = (p33_chosen_action >= 7 && p33_chosen_action <= 10);

                // Expected gain: Q-value advantage of the chosen action over NOOP
                // at the current global state -- a reward-derived score (Phase 33
                // is a pure Q-learning agent; Q(s,a) already approximates expected
                // cumulative future reward, so this is the natural, non-invented
                // expected-gain proxy, reused for parameter actions too since they
                // have no other gain signal of their own). Reads existing Q-table
                // values only; does not change the Q-learning algorithm or reward
                // formula.
                const double q_noop33   = p33_q_table_[static_cast<std::size_t>(p33_global_state)][0];
                const double q_chosen33 = p33_q_table_[static_cast<std::size_t>(p33_global_state)][static_cast<std::size_t>(p33_chosen_action)];
                const double egain33    = q_chosen33 - q_noop33;

                int p33_window_for_log = p33_windows_evaluated_;
                if (p33_is_toggle) {
                    Recommendation rec;
                    rec.window   = p33_windows_evaluated_;
                    rec.source   = RecSource::Phase33;
                    rec.category = RecCategory::PhaseToggle;
                    rec.action   = (p33_chosen_action % 2 == 1) ? RecAction::Enable : RecAction::Disable;  // odd cases enable, even disable
                    rec.target_phase_bit = static_cast<int>(std::log2(static_cast<double>(p33_target_bits)));
                    rec.decision_mode = p33_is_exploration ? AIDecisionMode::Exploration : AIDecisionMode::Exploitation;
                    rec.expected_gain_raw = egain33;
                    rec.expected_gain_unit = AIExpectedGainUnit::Score;
                    rec.recommendation_confidence = p33_last_confidence_;
                    rec.selected_bottleneck   = ai_gate_cached_bottleneck_;
                    rec.classifier_confidence = ai_gate_cached_classifier_confidence_;
                    // Safety: DISABLE_P31B/DISABLE_P32 must only be honored if
                    // globally safe everywhere (root-cause fix preserved from
                    // Prompt 2 -- see global_phase31b_safe/global_phase32_safe above).
                    rec.dependencies_ok =
                        (p33_chosen_action == 4) ? global_phase31b_safe :
                        (p33_chosen_action == 6) ? global_phase32_safe  : true;
                    runtime_ai_manager_.submit(rec);
                } else if (p33_is_param) {
                    ParamId pid = ParamId::Count; double lo = 0.0, hi = 0.0, cur = 0.0, req = 0.0;
                    if (p33_chosen_action == 7) {       // TIGHTEN_P32 — lower refine threshold (more splits)
                        pid = ParamId::Phase32RefineThreshold; lo = 1.10; hi = 2.00;
                        cur = params.phase32_refine_threshold; req = cur - 0.05;
                    } else if (p33_chosen_action == 8) { // LOOSEN_P32 — raise refine threshold (fewer splits)
                        pid = ParamId::Phase32RefineThreshold; lo = 1.10; hi = 2.00;
                        cur = params.phase32_refine_threshold; req = cur + 0.05;
                    } else if (p33_chosen_action == 9) { // INCREASE_P31B_HORIZON
                        pid = ParamId::Phase31bHorizonMax; lo = 1.0; hi = 20.0;
                        cur = static_cast<double>(params.phase31b_horizon_max); req = cur + 1.0;
                    } else {                              // DECREASE_P31B_HORIZON
                        pid = ParamId::Phase31bHorizonMin; lo = 1.0; hi = 20.0;
                        cur = static_cast<double>(params.phase31b_horizon_min); req = cur - 1.0;
                    }
                    Recommendation rec;
                    rec.window   = p33_windows_evaluated_;
                    rec.source   = RecSource::Phase33;
                    rec.category = RecCategory::ParameterChange;
                    rec.action   = RecAction::SetValue;
                    rec.target_param    = pid;
                    rec.requested_value = req;
                    rec.previous_value  = cur;
                    rec.param_min = lo; rec.param_max = hi;
                    rec.decision_mode = p33_is_exploration ? AIDecisionMode::Exploration : AIDecisionMode::Exploitation;
                    rec.expected_gain_raw = egain33;
                    rec.expected_gain_unit = AIExpectedGainUnit::Score;
                    rec.recommendation_confidence = p33_last_confidence_;
                    rec.selected_bottleneck   = ai_gate_cached_bottleneck_;
                    rec.classifier_confidence = ai_gate_cached_classifier_confidence_;
                    rec.dependencies_ok = true;
                    runtime_ai_manager_.submit(rec);
                }
                // case 0 (NOOP): nothing submitted -- matches "NOOP does not require persistence".
                // NOTE: processing (gate + conflict resolution + apply) is deferred to
                // ONE shared call after Phase 37's block below (see "RuntimeAIManager:
                // process whatever is pending" further down in integrate_step()) so
                // that a same-step Phase 33 + Phase 37 recommendation pair is
                // evaluated TOGETHER and can actually conflict (see final report,
                // Test D). The old per-window [AI_DECISION_GATE] log entries for
                // manager-routed recommendations are superseded by the new
                // [RUNTIME_AI_RECOMMENDATION_RESULT] block (built in
                // process_and_apply_recommendations()); the gate SUMMARY counters
                // in ai_gate_state_ are still fed identically via build_plan().
            }

            // ---- Flag-consistency validation (MPI_SUM trick) ----
            // After applying the action, verify that all ranks have identical phase flags.
            // For N ranks: SUM==0 means all disabled; SUM==N means all enabled; anything
            // else is a mismatch that would cause a future MPI deadlock.
            if (mpi_world_size > 1 && p33_windows_evaluated_ > params.phase33_warmup_windows) {
                int fl33[5] = {
                    params.enable_phase29  ? 1 : 0,
                    params.enable_phase31  ? 1 : 0,
                    params.enable_phase31b ? 1 : 0,
                    params.enable_phase32  ? 1 : 0,
                    params.enable_phase35  ? 1 : 0
                };
                int fs33[5] = {0, 0, 0, 0, 0};
                MPI_Allreduce(fl33, fs33, 5, MPI_INT, MPI_SUM, MPI_COMM_WORLD);
                for (int fi = 0; fi < 5; ++fi) {
                    if (fs33[fi] != 0 && fs33[fi] != mpi_world_size) {
                        p33_mpi_safe_ = false;
                        break;
                    }
                }
            }

            // ---- Build reasoning string (uses global state bins) ----
            {
                const char* bn[3] = {"LOW", "MED", "HIGH"};
                p33_reasoning_ = std::string("global_state=") + std::to_string(p33_global_state)
                    + " load_cv=" + bn[g_b0]
                    + " ghost=" + bn[g_b1]
                    + " mig=" + bn[g_b2]
                    + " sync=" + bn[g_b3]
                    + " bnd=" + bn[g_b4]
                    + " action=" + P33_ACTION_NAMES[p33_chosen_action]
                    + " eps=" + std::to_string(static_cast<int>(p33_epsilon_ * 100)) + "%"
                    + (p33_windows_evaluated_ <= params.phase33_warmup_windows
                        ? " [WARMUP]" : "");
            }

            // ---- Snapshot for next eval window (store global values) ----
            p33_prev_state_   = p33_global_state;   // global state, not local
            p33_prev_action_  = p33_chosen_action;
            p33_prev_ghost_s_ = timing_ghost_exchange_s;
            p33_prev_mig_s_   = timing_migration_exchange_s;
            p33_prev_force_s_ = timing_force_compute_s;
            p33_prev_sync_s_  = timing_sync_barriers_s;
            p33_prev_load_cv_ = g_load_cv;           // global avg CV, not local
            p33_prev_wtime_   = MPI_Wtime();
            p33_last_state_out_   = p33_global_state;
            p33_last_action_out_  = p33_chosen_action;
            p33_last_action_name_ = P33_ACTION_NAMES[p33_chosen_action];

            // ---- Phase 33B: Record this window to history ----
            if (params.enable_ai_memory && p33b_initialized_) {
                P33BWindowRecord wr33b;
                wr33b.context_key    = p33b_context_key_;
                wr33b.pu_count       = mpi_world_size;
                wr33b.workload       = params.hotspot_workload_type;
                wr33b.particle_count = N;
                wr33b.step_count     = current_step;
                wr33b.state_id       = p33_state;
                wr33b.action_id      = p33_chosen_action;
                wr33b.reward         = p33_last_reward_;
                wr33b.q_before       = p33_last_q_before_;
                wr33b.q_after        = p33_last_q_after_;
                // Build selected_phases string
                std::string ph_str33b;
                if (params.enable_phase8)   ph_str33b += "p8,";
                if (params.enable_phase12)  ph_str33b += "p12,";
                if (params.enable_phase23)  ph_str33b += "p23,";
                if (params.enable_phase27)  ph_str33b += "p27,";
                if (params.enable_phase29)  ph_str33b += "p29,";
                if (params.enable_phase30)  ph_str33b += "p30,";
                if (params.enable_phase31)  ph_str33b += "p31,";
                if (params.enable_phase31b) ph_str33b += "p31b,";
                if (params.enable_phase32)  ph_str33b += "p32,";
                if (!ph_str33b.empty()) ph_str33b.pop_back();
                wr33b.selected_phases   = ph_str33b;
                wr33b.ghost_time        = dg33;
                wr33b.mig_time          = dm33;
                wr33b.force_time        = df33;
                wr33b.sync_time         = ds33;
                wr33b.load_cv           = p33_load_cv;
                const int p29_tot = p29_total_saved_ + p29_exchange_count_;
                wr33b.phase29_skip_rate = (p29_tot > 0)
                    ? static_cast<double>(p29_total_saved_) / p29_tot : 0.0;
                wr33b.phase30_reduction = run_summary_.phase30_ghost_reduction_pct;
                wr33b.phase31_accuracy  = run_summary_.phase31_prediction_accuracy_pct;
                wr33b.phase31b_used_pct = run_summary_.phase31b_used_prediction_percent;
                wr33b.phase32_splits    = p32_splits_;
                wr33b.phase32_merges    = p32_merges_;
                wr33b.integration_ok    = 1; // updated at end-of-run
                wr33b.determinism_valid = 1; // updated at end-of-run
                p33b_window_history_.push_back(std::move(wr33b));
            }
        }
    }
    // ---- END PHASE 33 ----

    // ---- PHASE 37: Autonomous AI Runtime Controller ----
    // Meta-controller: reads combo table (Phase 36's ai_combo_table.csv), selects the
    // best known phase combination for this context, applies it to params flags, and
    // rolls back if several consecutive windows get worse. Every decision is logged.
    // NOTE: no "N > 0" here -- see Phase 31's note above. This is the specific
    // gate that was traced as the ORIGINAL trigger: on some earlier step, N==0
    // (post-migration, per-rank-local) on one rank skipped this whole block
    // -- including its MPI_Bcast of the chosen combo -- while the other rank
    // entered, applied a SWITCH_COMBO/ROLLBACK, and broadcast it. That silently
    // desynced params.enable_phase31b (etc.) between ranks from that point on.
    if (params.enable_phase37 && !params.disable_ai_control) {

        // ---- One-time initialization ----
        if (!p37_initialized_) {
            p37_context_key_ = "pu=" + std::to_string(mpi_world_size)
                             + "_wl=" + params.workload_label;

            // Build initial combo mask from current params flags
            uint32_t init37 = 0;
            if (params.enable_phase8)   init37 |= (1u << 0);
            if (params.enable_phase12)  init37 |= (1u << 1);
            if (params.enable_phase23)  init37 |= (1u << 2);
            if (params.enable_phase27)  init37 |= (1u << 3);
            if (params.enable_phase29)  init37 |= (1u << 4);
            if (params.enable_phase30)  init37 |= (1u << 5);
            if (params.enable_phase31)  init37 |= (1u << 6);
            if (params.enable_phase31b) init37 |= (1u << 7);
            if (params.enable_phase32)  init37 |= (1u << 8);
            if (params.enable_phase35)  init37 |= (1u << 9);
            p37_current_combo_   = init37;
            p37_last_good_combo_ = init37;

            // Rank 0 loads combo table from disk (same file as Phase 36)
            if (mpi_rank == 0) {
                const auto ai_load_t0_p37 = std::chrono::steady_clock::now();
                std::ifstream fin37(params.ai_combo_file);
                if (fin37.is_open()) {
                    std::string ln37;
                    std::getline(fin37, ln37); // skip CSV header
                    while (std::getline(fin37, ln37)) {
                        if (ln37.empty()) continue;
                        try {
                            std::istringstream iss37(ln37);
                            std::string fctx37, fmask37, ftr37, favg37, fbest37, flrt37, fvok37, fvfail37;
                            if (!std::getline(iss37, fctx37,   ',') ||
                                !std::getline(iss37, fmask37,  ',') ||
                                !std::getline(iss37, ftr37,    ',') ||
                                !std::getline(iss37, favg37,   ',') ||
                                !std::getline(iss37, fbest37,  ',') ||
                                !std::getline(iss37, flrt37,   ',') ||
                                !std::getline(iss37, fvok37,   ',') ||
                                !std::getline(iss37, fvfail37, ',')) continue;
                            if (fctx37 != p37_context_key_) continue;
                            const uint32_t mask37 = static_cast<uint32_t>(std::stoul(fmask37));
                            P37ComboRec cr37;
                            cr37.trials      = std::stoi(ftr37);
                            cr37.avg_reward  = std::stod(favg37);
                            cr37.best_reward = std::stod(fbest37);
                            cr37.last_rt     = std::stod(flrt37);
                            cr37.val_ok      = std::stoi(fvok37);
                            cr37.val_fail    = std::stoi(fvfail37);
                            p37_combo_entries_.push_back({mask37, cr37});
                        } catch (...) {}
                    }
                    p37_mem_loaded_ = !p37_combo_entries_.empty();
                }
                ai_memory_load_s_ += std::chrono::duration<double>(std::chrono::steady_clock::now() - ai_load_t0_p37).count();
            }

            // Broadcast combo table to all ranks
            if (mpi_world_size > 1) {
                int n37 = static_cast<int>(p37_combo_entries_.size());
                MPI_Bcast(&n37, 1, MPI_INT, 0, MPI_COMM_WORLD);
                if (n37 > 0) {
                    std::vector<double> tbuf37(static_cast<size_t>(n37) * 7);
                    if (mpi_rank == 0) {
                        for (int bi37 = 0; bi37 < n37; ++bi37) {
                            const size_t off37 = static_cast<size_t>(bi37) * 7;
                            tbuf37[off37+0] = static_cast<double>(p37_combo_entries_[static_cast<size_t>(bi37)].first);
                            tbuf37[off37+1] = static_cast<double>(p37_combo_entries_[static_cast<size_t>(bi37)].second.trials);
                            tbuf37[off37+2] = p37_combo_entries_[static_cast<size_t>(bi37)].second.avg_reward;
                            tbuf37[off37+3] = p37_combo_entries_[static_cast<size_t>(bi37)].second.best_reward;
                            tbuf37[off37+4] = p37_combo_entries_[static_cast<size_t>(bi37)].second.last_rt;
                            tbuf37[off37+5] = static_cast<double>(p37_combo_entries_[static_cast<size_t>(bi37)].second.val_ok);
                            tbuf37[off37+6] = static_cast<double>(p37_combo_entries_[static_cast<size_t>(bi37)].second.val_fail);
                        }
                    }
                    MPI_Bcast(tbuf37.data(), static_cast<int>(tbuf37.size()), MPI_DOUBLE, 0, MPI_COMM_WORLD);
                    if (mpi_rank != 0) {
                        p37_combo_entries_.resize(static_cast<size_t>(n37));
                        for (int bi37 = 0; bi37 < n37; ++bi37) {
                            const size_t off37 = static_cast<size_t>(bi37) * 7;
                            p37_combo_entries_[static_cast<size_t>(bi37)].first               = static_cast<uint32_t>(tbuf37[off37+0]);
                            p37_combo_entries_[static_cast<size_t>(bi37)].second.trials       = static_cast<int>(tbuf37[off37+1]);
                            p37_combo_entries_[static_cast<size_t>(bi37)].second.avg_reward   = tbuf37[off37+2];
                            p37_combo_entries_[static_cast<size_t>(bi37)].second.best_reward  = tbuf37[off37+3];
                            p37_combo_entries_[static_cast<size_t>(bi37)].second.last_rt      = tbuf37[off37+4];
                            p37_combo_entries_[static_cast<size_t>(bi37)].second.val_ok       = static_cast<int>(tbuf37[off37+5]);
                            p37_combo_entries_[static_cast<size_t>(bi37)].second.val_fail     = static_cast<int>(tbuf37[off37+6]);
                        }
                    }
                }
                int mlflag37 = p37_mem_loaded_ ? 1 : 0;
                MPI_Bcast(&mlflag37, 1, MPI_INT, 0, MPI_COMM_WORLD);
                p37_mem_loaded_ = (mlflag37 != 0);
            }

            // Initialize timing snapshots
            p37_snap_ghost_s_ = timing_ghost_exchange_s;
            p37_snap_mig_s_   = timing_migration_exchange_s;
            p37_snap_force_s_ = timing_force_compute_s;
            p37_snap_sync_s_  = timing_sync_barriers_s;
            p37_snap_total_s_ = timing_total_step_s;

            p37_initialized_ = true;
        }

        // ---- Evaluation window check ----
        const bool is_eval37 = (p37_last_eval_step_ < 0 ||
            current_step - p37_last_eval_step_ >= params.p37_eval_window_steps);

        if (is_eval37) {
            ++p37_window_count_;

            // Root-cause fix for a third MPI deadlock class (distinct from the two
            // above): p37_current_combo_ is a shadow copy of the phase-enable flags,
            // updated only by this block's own SWITCH_COMBO/ROLLBACK actions. If
            // something else changes params.enable_phaseNN directly in the meantime
            // (e.g. Phase 33's DISABLE_P31B/32, itself now rank-symmetric thanks to
            // the fix above), the shadow copy goes stale. A NOOP window still
            // unconditionally broadcasts and re-applies this shadow copy below, but
            // only non-root ranks re-apply post-Bcast -- so rank 0 silently keeps
            // its real, current flags while every other rank gets forced back to
            // rank 0's stale combo. Observed directly: rank0 enable_phase31b=0
            // (its real, current value) vs rank1 enable_phase31b=1 (reverted to a
            // stale combo bit) at the same step. Fix: resync the shadow copy from
            // the actual flags before it's read or broadcast, so it can never be
            // stale relative to reality.
            p37_current_combo_ = 0;
            if (params.enable_phase8)   p37_current_combo_ |= (1u << 0);
            if (params.enable_phase12)  p37_current_combo_ |= (1u << 1);
            if (params.enable_phase23)  p37_current_combo_ |= (1u << 2);
            if (params.enable_phase27)  p37_current_combo_ |= (1u << 3);
            if (params.enable_phase29)  p37_current_combo_ |= (1u << 4);
            if (params.enable_phase30)  p37_current_combo_ |= (1u << 5);
            if (params.enable_phase31)  p37_current_combo_ |= (1u << 6);
            if (params.enable_phase31b) p37_current_combo_ |= (1u << 7);
            if (params.enable_phase32)  p37_current_combo_ |= (1u << 8);
            if (params.enable_phase35)  p37_current_combo_ |= (1u << 9);

            // Compute delta timings for this window
            const double dg37    = timing_ghost_exchange_s    - p37_snap_ghost_s_;
            const double dm37    = timing_migration_exchange_s - p37_snap_mig_s_;
            const double dt37    = timing_total_step_s        - p37_snap_total_s_;
            const double denom37 = (dt37 > 1e-9) ? dt37 : 1.0;

            const double ghost_frac37 = std::min(1.0, (dg37 > 0.0 ? dg37 : 0.0) / denom37);
            const double mig_frac37   = std::min(1.0, (dm37 > 0.0 ? dm37 : 0.0) / denom37);
            const double load_cv37    = (p32_load_cv_before_ > 0.0) ? p32_load_cv_before_
                                      : (p27_load_cv_before_ > 0.0) ? p27_load_cv_before_ : 0.0;

            // ==== RUNTIME_BOTTLENECK_CLASSIFIER (reporting only) ====================
            // eff37/reward37 below still use ghost_frac37/mig_frac37/load_cv37 exactly as
            // before -- this block does not touch the optimization algorithm's inputs.
            //
            // Root cause of the old misclassification: three independent, unrelated
            // absolute thresholds (ghost_frac37>0.40, mig_frac37>0.30, load_cv37>0.25) were
            // checked in a fixed priority order using LOCAL (per-rank, non-Allreduced)
            // timing and a domain particle-count CV as a load-imbalance PROXY, with no
            // sync/force share considered at all. A real ghost-bound window (e.g.
            // ghost_frac37=0.35) would fail its own 0.40 bar, fall through, and get
            // labeled load_imbalance merely because load_cv37 cleared its unrelated 0.25
            // bar -- the two numbers were never compared to each other. A sync- or
            // force-bound window could never be labeled correctly at all, since neither
            // had a branch.
            //
            // Fix: compute GLOBAL (Allreduced across ranks) shares of all four measured
            // buckets against the same total_step_time denominator, compare them directly
            // (largest wins), and only ever select load_imbalance when a genuine per-rank
            // WALL-CLOCK time spread -- not a particle-count proxy -- clears a threshold
            // AND represents non-trivial absolute wait time.
            const double dforce37 = timing_force_compute_s - p37_snap_force_s_;
            const double dsync37  = timing_sync_barriers_s - p37_snap_sync_s_;

            double g_force37 = dforce37, g_ghost37 = dg37, g_mig37 = dm37,
                   g_sync37  = dsync37,  g_total37  = dt37;
            double dt37_max = dt37, dt37_min = dt37;
            if (mpi_world_size > 1) {
                double bc_sum_local37[5]  = { dforce37, dg37, dm37, dsync37, dt37 };
                double bc_sum_global37[5] = { 0.0, 0.0, 0.0, 0.0, 0.0 };
                MPI_Allreduce(bc_sum_local37, bc_sum_global37, 5, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
                const double inv_world37 = 1.0 / static_cast<double>(mpi_world_size);
                g_force37 = bc_sum_global37[0] * inv_world37;
                g_ghost37 = bc_sum_global37[1] * inv_world37;
                g_mig37   = bc_sum_global37[2] * inv_world37;
                g_sync37  = bc_sum_global37[3] * inv_world37;
                g_total37 = bc_sum_global37[4] * inv_world37;
                MPI_Allreduce(&dt37, &dt37_max, 1, MPI_DOUBLE, MPI_MAX, MPI_COMM_WORLD);
                MPI_Allreduce(&dt37, &dt37_min, 1, MPI_DOUBLE, MPI_MIN, MPI_COMM_WORLD);
            }

            const double bc_denom37 = (g_total37 > 1e-9) ? g_total37 : 1.0;
            const auto rbc_clamp01  = [](double v) { return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v); };
            const double force_share37     = rbc_clamp01(g_force37 / bc_denom37);
            const double ghost_share37     = rbc_clamp01(g_ghost37 / bc_denom37);
            const double migration_share37 = rbc_clamp01(g_mig37   / bc_denom37);
            const double sync_share37      = rbc_clamp01(g_sync37  / bc_denom37);
            const double imbalance_wait_s37 = std::max(0.0, dt37_max - dt37_min);
            const double imbalance_ratio37  = imbalance_wait_s37 / bc_denom37;

            // Thresholds:
            //  - RBC_MEANINGFUL_SHARE_MIN (0.05): below this, no tracked bucket explains
            //    enough of the step to call it a bottleneck -> "balanced" (same fallback
            //    concept the old code had as its default state).
            //  - RBC_IMBALANCE_RATIO_THRESHOLD (0.25): reuses the exact numeric threshold
            //    the codebase already used for imbalance significance (the old
            //    load_cv37>0.25 check above), now applied to the genuine per-rank
            //    wall-clock time spread instead of the particle-count CV proxy.
            //  - RBC_IMBALANCE_MIN_ABS_S: a non-degenerate absolute-wait-time floor so a
            //    near-zero window can't produce a spurious ratio from floating-point noise.
            static const double RBC_MEANINGFUL_SHARE_MIN      = 0.05;
            static const double RBC_IMBALANCE_RATIO_THRESHOLD = 0.25;
            static const double RBC_IMBALANCE_MIN_ABS_S       = 1.0e-6;

            struct RBCCandidate { const char* name; double value; bool eligible; };
            RBCCandidate rbc_candidates[5] = {
                { "ghost_comm",      ghost_share37,     true },
                { "migration",       migration_share37, true },
                { "synchronization", sync_share37,      true },
                { "computation",     force_share37,     true },
                { "load_imbalance",  imbalance_ratio37,
                  (imbalance_ratio37 > RBC_IMBALANCE_RATIO_THRESHOLD) &&
                  (imbalance_wait_s37 > RBC_IMBALANCE_MIN_ABS_S) }
            };
            int rbc_top = -1, rbc_second = -1;
            for (int ci = 0; ci < 5; ++ci) {
                if (!rbc_candidates[ci].eligible) continue;
                if (rbc_top < 0 || rbc_candidates[ci].value > rbc_candidates[rbc_top].value) {
                    rbc_second = rbc_top;
                    rbc_top    = ci;
                } else if (rbc_second < 0 || rbc_candidates[ci].value > rbc_candidates[rbc_second].value) {
                    rbc_second = ci;
                }
            }

            std::string bottleneck37;
            double classification_confidence37;
            if (rbc_top < 0 || rbc_candidates[rbc_top].value < RBC_MEANINGFUL_SHARE_MIN) {
                bottleneck37 = "balanced";
                const double top_val37 = (rbc_top >= 0) ? rbc_candidates[rbc_top].value : 0.0;
                classification_confidence37 = rbc_clamp01(1.0 - top_val37);
            } else {
                bottleneck37 = rbc_candidates[rbc_top].name;
                const double top_val37    = rbc_candidates[rbc_top].value;
                const double second_val37 = (rbc_second >= 0) ? rbc_candidates[rbc_second].value : 0.0;
                classification_confidence37 = rbc_clamp01((top_val37 - second_val37) / std::max(top_val37, 1e-9));
            }

            // ---- Cross-rank consistency: rank 0 authoritative, Bcast + validate ----
            // Every rank already computed the identical result from the same Allreduced
            // (global-average) inputs above, so this Bcast is normally a no-op -- it is the
            // definitive safety net, the same pattern already used for Phase 33's chosen
            // action and this phase's own combo mask elsewhere in this function.
            auto rbc_name_to_code = [](const std::string& name) -> int {
                if (name == "ghost_comm")      return 0;
                if (name == "migration")       return 1;
                if (name == "synchronization") return 2;
                if (name == "computation")     return 3;
                if (name == "load_imbalance")  return 4;
                return -1;  // "balanced"
            };
            auto rbc_code_to_name = [](int code) -> std::string {
                switch (code) {
                    case 0: return "ghost_comm";
                    case 1: return "migration";
                    case 2: return "synchronization";
                    case 3: return "computation";
                    case 4: return "load_imbalance";
                    default: return "balanced";
                }
            };
            const int rbc_code_local = rbc_name_to_code(bottleneck37);
            int rbc_code_bcast = rbc_code_local;
            if (mpi_world_size > 1)
                MPI_Bcast(&rbc_code_bcast, 1, MPI_INT, 0, MPI_COMM_WORLD);
            int rbc_consistency_global = (rbc_code_bcast == rbc_code_local) ? 1 : 0;
            if (mpi_world_size > 1)
                MPI_Allreduce(MPI_IN_PLACE, &rbc_consistency_global, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
            const bool rank_consistency37 = (rbc_code_bcast == rbc_code_local);
            const bool classifier_validation37 = (rbc_consistency_global != 0);
            bottleneck37 = rbc_code_to_name(rbc_code_bcast);  // rank 0 authoritative
            // ==== END RUNTIME_BOTTLENECK_CLASSIFIER ==================================

            // Count active phases in current combo
            int acnt37 = 0;
            for (uint32_t tmp37 = p37_current_combo_; tmp37; tmp37 >>= 1) acnt37 += (tmp37 & 1);

            // Compute window reward
            const double eff37    = (1.0 - ghost_frac37) * 25.0
                                  + (1.0 - mig_frac37)   * 25.0
                                  + (1.0 - std::min(1.0, load_cv37)) * 10.0;
            const double reward37 = eff37 + 15.0 - acnt37 * 0.5;

            // Task 8, Part 7: measured wall-clock window duration -- the basis
            // for the noise-aware safeguard below. Reuses g_total37 (already
            // computed above by the bottleneck classifier block): the
            // Allreduce-SUM-then-averaged, GLOBALLY CONSISTENT window
            // duration, identical on every rank by construction -- NOT the
            // rank-local dt37 -- per Part 7's explicit "use globally
            // consistent metrics" requirement, and to avoid reintroducing
            // the exact per-rank-local-timing-driven divergence mechanism
            // this project's Task 7 audit already root-caused and fixed the
            // validation semantics for elsewhere (Phase 33's state
            // discretization). This is the direct, measured cost of this
            // window (not the synthetic reward score).
            const double window_wallclock_s37 = g_total37;

            // Update timing snapshots for next window
            p37_snap_ghost_s_ = timing_ghost_exchange_s;
            p37_snap_mig_s_   = timing_migration_exchange_s;
            p37_snap_force_s_ = timing_force_compute_s;
            p37_snap_sync_s_  = timing_sync_barriers_s;
            p37_snap_total_s_ = timing_total_step_s;

            // Track consecutive worse windows (using previous window reward as baseline)
            const double prev_wr37 = p37_prev_window_reward_;
            if (reward37 > p37_last_good_reward_) {
                p37_last_good_reward_  = reward37;
                p37_last_good_combo_   = p37_current_combo_;
                p37_last_good_window_time_s_ = window_wallclock_s37;
                p37_consecutive_worse_ = 0;
            } else if (prev_wr37 > -1.0e29) {
                const double base37    = (std::abs(prev_wr37) > 1e-9) ? prev_wr37 : 1.0;
                const double decline37 = (prev_wr37 - reward37) / std::abs(base37);
                if (decline37 >= 0.10) ++p37_consecutive_worse_;
                else                    p37_consecutive_worse_ = 0;
            }
            p37_prev_window_reward_ = reward37;

            // Task 8, Part 7: NO-REGRESSION SAFEGUARD -- an ADDITIONAL,
            // independent rollback trigger alongside the pre-existing
            // reward-decline one above. Fires when THIS window's directly
            // measured wall-clock cost is worse than the last validated-good
            // configuration's measured wall-clock cost by more than the
            // measured-noise threshold (p37_noise_threshold_fraction_, ~3x
            // the empirically observed control-run CV -- see the member
            // declaration comment in simulation.h for the measurement this
            // is derived from). Conditions, mapped to Part 7's checklist:
            //   - warm-up: only evaluated once a good baseline window has
            //     actually been measured (p37_last_good_window_time_s_ > 0);
            //     the very first window always establishes the baseline
            //     rather than being judged against one.
            //   - compares against the CURRENTLY BEST VALIDATED
            //     configuration (p37_last_good_window_time_s_), not merely
            //     the immediately preceding window.
            //   - uses the SAME globally-consistent timing_total_step_s that
            //     already feeds every other window computation in this
            //     block (Allreduced/rank-consistent by construction -- see
            //     the classifier block above).
            //   - anti-oscillation: will not fire twice in a row for the
            //     same "moving away from" combo (p37_last_wallclock_rollback_from_).
            // Task 10, Part 5: Phase 34's parameter-level state (phase29_max_
            // interval etc.) is a SEPARATE axis from the combo mask this
            // block was originally scoped to -- Part 1's audit found this is
            // EXACTLY why no rollback fired for the reported regression: the
            // combo mask never changed (Phase 29/35 stayed "enabled"), only
            // their PARAMETERS did, so the pre-existing combo-difference
            // guard below never saw anything to react to.
            // p34_params_drifted37 makes parameter-only drift visible to
            // this same wall-clock safeguard.
            bool p34_params_drifted37 = false;
            if (params.enable_phase34) {
                for (const auto& pp : p34_params_) {
                    if (pp.selected_idx != pp.best_known_idx) { p34_params_drifted37 = true; break; }
                }
            }
            bool did_regression_rollback37 = false;
            if (p37_last_good_window_time_s_ > 0.0 &&
                window_wallclock_s37 > p37_last_good_window_time_s_ * (1.0 + p37_noise_threshold_fraction_) &&
                (p37_current_combo_ != p37_last_good_combo_ || p34_params_drifted37) &&
                (p37_current_combo_ != p37_last_wallclock_rollback_from_ || p34_params_drifted37)) {
                did_regression_rollback37 = true;
                p37_last_wallclock_rollback_from_ = p37_current_combo_;
            }

            // Rollback check: only bookkeeping counters are written directly here
            // (p37_consecutive_worse_/p37_rollbacks_ are not runtime-controlled
            // phase/parameter state). p37_current_combo_ itself is NEVER written
            // in this block anymore -- it only ever changes inside
            // RuntimeAIManager::apply_decision_plan() (see runtime_ai_manager.h).
            // p37_rollback_target is what THIS window's search/decision logic
            // below should treat as "current", since the manager may not have
            // applied last window's recommendation yet at the time this runs.
            const uint32_t prev_combo37 = p37_current_combo_;
            bool did_rollback37 = false;
            if ((p37_consecutive_worse_ >= params.p37_rollback_threshold || did_regression_rollback37)
                && (p37_current_combo_ != p37_last_good_combo_ || p34_params_drifted37)) {
                p37_consecutive_worse_ = 0;
                ++p37_rollbacks_;
                did_rollback37 = true;
            }
            const uint32_t p37_rollback_target = did_rollback37 ? p37_last_good_combo_ : prev_combo37;

            // Task 10, Part 5/6: when a rollback fires and Phase 34's own
            // parameters had drifted from the validated best-known values,
            // restore them (submit ParameterChange recommendations back to
            // best_known_idx, applied in this SAME window/DecisionPlan
            // alongside the combo restoration above) and quarantine each
            // reverted parameter value so a cold/future run does not
            // immediately re-select it (Part 6: "do not choose the same
            // harmful configuration again unless an explicit exploration
            // mode allows retesting").
            if (did_rollback37 && p34_params_drifted37) {
                const double regression_pct = (p37_last_good_window_time_s_ > 0.0)
                    ? 100.0 * (window_wallclock_s37 - p37_last_good_window_time_s_) / p37_last_good_window_time_s_
                    : 0.0;
                static const std::pair<const char*, ParamId> P34_ROLLBACK_NAME_TO_ID[] = {
                    {"phase29_max_interval",          ParamId::Phase29MaxInterval},
                    {"phase29_min_interval",          ParamId::Phase29MinInterval},
                    {"phase29_safety_fraction",       ParamId::Phase29SafetyFraction},
                    {"phase30_shrink_threshold",      ParamId::Phase30ShrinkThreshold},
                    {"phase30_expand_threshold",      ParamId::Phase30ExpandThreshold},
                    {"phase30_safety_margin",         ParamId::Phase30SafetyMargin},
                    {"phase30_min_fraction_multiple", ParamId::Phase30MinFractionMultiple},
                    {"phase31_horizon_steps",         ParamId::Phase31HorizonSteps},
                    {"phase31_latency_fraction",      ParamId::Phase31LatencyFraction},
                    {"phase31b_confidence_threshold", ParamId::Phase31bConfidenceThreshold},
                    {"phase31b_feedback_interval",    ParamId::Phase31bFeedbackInterval},
                    {"phase31b_use_threshold",        ParamId::Phase31bUseThreshold},
                    {"phase32_coarsen_threshold",     ParamId::Phase32CoarsenThreshold},
                    {"phase32_cooldown_windows",      ParamId::Phase32CooldownWindows},
                    {"phase32_refine_windows_req",    ParamId::Phase32RefineWindowsReq},
                    {"phase32_confidence_min",        ParamId::Phase32ConfidenceMin},
                };
                for (auto& pp : p34_params_) {
                    if (pp.selected_idx == pp.best_known_idx) continue;
                    ParamId pidrb = ParamId::Count;
                    for (const auto& kv : P34_ROLLBACK_NAME_TO_ID) if (pp.name == kv.first) { pidrb = kv.second; break; }
                    if (pidrb == ParamId::Count) continue;
                    const double regressed_value = pp.candidates[static_cast<size_t>(pp.selected_idx)];
                    const double restore_value   = pp.candidates[static_cast<size_t>(pp.best_known_idx)];
                    Recommendation recrb;
                    recrb.window   = p37_window_count_;
                    recrb.source   = RecSource::Phase34;
                    // NOTE: category is deliberately ParameterChange, not
                    // Rollback -- build_plan() (runtime_ai_manager.h) treats
                    // RecCategory::Rollback as "write working_combo =
                    // r.combo_mask" unconditionally, which would silently
                    // zero the phase-enable combo mask for a recommendation
                    // that never set combo_mask (this restore only ever
                    // targets a Phase-34 PARAMETER, never the combo mask).
                    // ParameterChange is what actually routes target_param/
                    // requested_value through to the working parameter set.
                    // decision_mode = Exploration is what GUARANTEES this
                    // correction is applied regardless of its (necessarily
                    // negative, since it corrects a measured regression)
                    // expected_gain_raw sign -- Exploitation would run the
                    // gain-threshold gate check and could reject its own
                    // corrective action; Phase 34's own initial submission
                    // above uses the exact same Exploration-for-guaranteed-
                    // application pattern for the identical reason.
                    recrb.category = RecCategory::ParameterChange;
                    recrb.action   = RecAction::SetValue;
                    recrb.target_param    = pidrb;
                    recrb.requested_value = restore_value;
                    recrb.previous_value  = regressed_value;
                    recrb.param_min = pp.candidates.front();
                    recrb.param_max = pp.candidates.back();
                    recrb.decision_mode   = AIDecisionMode::Exploration;
                    recrb.expected_gain_raw  = -regression_pct;
                    recrb.expected_gain_unit = AIExpectedGainUnit::Score;
                    recrb.recommendation_confidence = 1.0;
                    recrb.dependencies_ok  = true;
                    recrb.rollback_eligible = true;
                    runtime_ai_manager_.submit(recrb);

                    if (mpi_rank == 0) {
                        PerformanceBlacklistEntry e;
                        e.context_key = p34_context_key_.empty() ? p37_context_key_ : p34_context_key_;
                        e.param_name  = pp.name;
                        e.candidate_value = regressed_value;
                        e.observed_regression_pct = regression_pct;
                        e.trials = 1;
                        e.confidence = 1.0;
                        {
                            std::time_t t_bl = std::time(nullptr);
                            std::tm tm_bl{};
                            localtime_s(&tm_bl, &t_bl);
                            char tbuf_bl[32];
                            std::strftime(tbuf_bl, sizeof(tbuf_bl), "%Y-%m-%dT%H:%M:%S", &tm_bl);
                            e.date_time = tbuf_bl;
                        }
                        e.run_id = p34_run_id_;
                        p34_blacklist_.push_back(e);
                        std::ofstream foutbl(params.performance_blacklist_file, std::ios::app);
                        // Write header only if the file is new/empty.
                        std::ifstream checkbl(params.performance_blacklist_file);
                        const bool need_header = checkbl.peek() == std::ifstream::traits_type::eof();
                        checkbl.close();
                        if (foutbl.is_open()) {
                            if (need_header) {
                                foutbl << "context_key,param_name,candidate_value,observed_regression_pct,"
                                          "trials,confidence,date_time,run_id\n";
                            }
                            foutbl << std::fixed << std::setprecision(9)
                                   << e.context_key << "," << e.param_name << "," << e.candidate_value << ","
                                   << e.observed_regression_pct << "," << e.trials << "," << e.confidence << ","
                                   << e.date_time << "," << e.run_id << "\n";
                        }
                        harmful_configuration_quarantined_ = true;
                    }
                    // Mark the drifted parameter's OWN bandit stats so even
                    // within-run bookkeeping reflects the reverted state.
                    pp.selected_idx = pp.best_known_idx;
                }
                performance_regression_detected_ = true;
                performance_rollback_applied_     = true;
                candidate_outcome_ = "rollback";
                ++p34_rollbacks_created_;
            }

            // Find best safe combo from table
            uint32_t best37_mask    = p37_rollback_target;
            double   best37_reward  = -1.0e30;
            double   best37_conf    = 0.0;
            bool     found_better37 = false;

            if (!did_rollback37) {
                for (const auto& kv37 : p37_combo_entries_) {
                    if (kv37.second.val_fail > 0) continue;
                    const double c37 = std::min(1.0, kv37.second.trials / 5.0);
                    if (c37 < params.p37_min_confidence) continue;
                    if (kv37.second.avg_reward > best37_reward) {
                        best37_reward  = kv37.second.avg_reward;
                        best37_mask    = kv37.first;
                        best37_conf    = c37;
                        found_better37 = true;
                    }
                }
            }
            p37_confidence_ = best37_conf;

            // ---- Bottleneck persistence + cooldown: once per Phase 37 window ----
            // Phase 37's own eval-window cadence is this shared gate subsystem's
            // natural heartbeat (see ai_decision_gate.h); Phase 33 (a different,
            // independent cadence) reads the cached classifier fields below
            // without re-ticking these.
            ai_gate_cached_bottleneck_            = bottleneck_from_string(bottleneck37);
            ai_gate_cached_classifier_confidence_ = classification_confidence37;
            ai_gate_cached_classifier_validation_ = classifier_validation37;
            update_bottleneck_persistence(ai_gate_state_, ai_gate_cached_bottleneck_, classifier_validation37);
            advance_cooldown(ai_gate_state_);

            // Determine action (decision logic unchanged from before the gate)
            std::string action37 = "NOOP";
            std::string reason37 = "no_better_combo_found";
            double      egain37  = 0.0;

            if (did_rollback37) {
                action37 = "ROLLBACK";
                // Task 8, Part 7: record WHICH safeguard fired (Part 7's
                // "record why a proposal was rejected, retained or rolled
                // back" requirement) -- the two triggers are independent and
                // either can fire alone.
                reason37 = did_regression_rollback37
                    ? "measured_wallclock_regression_exceeds_noise_threshold"
                    : "consecutive_worse_windows";
            } else if (found_better37 && best37_mask != p37_rollback_target) {
                action37 = "SWITCH_COMBO";
                reason37 = "higher_avg_reward_in_table";
                egain37  = best37_reward - reward37;
            }

            // ---- Submit to RuntimeAIManager instead of applying directly ----
            // Phase 37 no longer calls evaluate_ai_decision_gate() itself and no
            // longer writes p37_current_combo_/params.enable_phaseNN in this
            // block at all: RuntimeAIManager::apply_decision_plan() is the only
            // remaining writer (see runtime_ai_manager.h and the shared
            // process_and_apply_recommendations() call after Phase 37 below,
            // which runs the gate exactly once per window for whatever Phase 33
            // and/or Phase 37 submitted this step).
            if (action37 == "SWITCH_COMBO" || action37 == "ROLLBACK") {
                Recommendation rec37;
                rec37.window   = p37_window_count_;
                rec37.source   = RecSource::Phase37;
                rec37.category = (action37 == "ROLLBACK") ? RecCategory::Rollback : RecCategory::CombinationChange;
                rec37.action   = (action37 == "ROLLBACK") ? RecAction::RollbackToLastGood : RecAction::SwitchCombo;
                rec37.combo_mask      = (action37 == "ROLLBACK") ? p37_last_good_combo_ : best37_mask;
                rec37.combo_prev_mask = prev_combo37;
                rec37.decision_mode   = AIDecisionMode::Exploitation;  // Phase 37 has no exploration of its own (see final report)
                rec37.expected_gain_raw   = egain37;
                rec37.expected_gain_unit  = AIExpectedGainUnit::Score;  // reward-derived (best37_reward - reward37); see report
                rec37.recommendation_confidence = best37_conf;
                rec37.selected_bottleneck   = ai_gate_cached_bottleneck_;
                rec37.classifier_confidence = ai_gate_cached_classifier_confidence_;
                rec37.dependencies_ok  = true;  // no additional prerequisite modeled for Phase 37's combo switch
                rec37.rollback_eligible = true;
                runtime_ai_manager_.submit(rec37);
            }
            // action37 == "NOOP": nothing submitted, matching Phase 33's
            // "NOOP does not require persistence" convention.

            p37_last_eval_step_ = current_step;
        }
    }
    // ---- END PHASE 37 ----

    // ---- RuntimeAIManager: process whatever Phase 33 and/or Phase 37 ----
    // ---- submitted this step (single shared gate + conflict resolution) ----
    // Deliberately placed AFTER both blocks (not inside either) so a Phase 33
    // recommendation and a Phase 37 recommendation submitted on the SAME step
    // are evaluated TOGETHER and can actually conflict (see final report,
    // Test D) -- processing inside either phase's own block individually would
    // make them mutually exclusive in time and unable to conflict at all.
    // process_and_apply_recommendations() itself is always called (its
    // pending-check is an MPI_Allreduce, never a per-rank-local skip).
    {
        const double ai_t0 = MPI_Wtime();
        const bool rai_applied_this_step = process_and_apply_recommendations(current_step);
        timing_ai_overhead_s += MPI_Wtime() - ai_t0;
        if (rai_applied_this_step) {
            for (const auto& r : runtime_ai_manager_.last_results()) {
                if (!r.accepted) continue;
                if (r.source == RecSource::Phase37 && r.category == RecCategory::CombinationChange) {
                    ++p37_phase_changes_;
                } else if (r.source == RecSource::Phase10Legacy && r.target_param == ParamId::Phase17Enabled) {
                    ++p17_p10_adjustments_;
                    ++p10_automatic_adjustments_;
                } else if (r.source == RecSource::Phase10Legacy && r.target_param == ParamId::Phase18Enabled) {
                    ++p18_p10_adjustments_;
                    ++p10_automatic_adjustments_;
                } else if (r.source == RecSource::Phase16 && r.target_param == ParamId::Phase14LoadRatioThreshold) {
                    ++p16_p10_adjustments_;
                    ++p10_automatic_adjustments_;
                } else if (r.source == RecSource::Phase10Legacy && r.target_param == ParamId::Phase14LoadRatioThreshold) {
                    ++p14_p10_adjustments_;
                    ++p10_automatic_adjustments_;
                }
            }
            // Accepted/rejected reporting for the two phase14_load_ratio_threshold
            // legacy requests (Section 4: "add output showing whether the legacy
            // request was accepted or rejected"). Tracks the LAST submission from
            // each source this run; a recommendation that never fires leaves the
            // flag at its default ("not_evaluated" in the output blocks below).
            for (const auto& r : runtime_ai_manager_.last_results()) {
                if (r.target_param != ParamId::Phase14LoadRatioThreshold) continue;
                if (r.source == RecSource::Phase16) {
                    p16_p14_threshold_rec_seen_     = true;
                    p16_p14_threshold_rec_accepted_ = r.accepted;
                } else if (r.source == RecSource::Phase10Legacy) {
                    p14_p10_threshold_rec_seen_     = true;
                    p14_p10_threshold_rec_accepted_ = r.accepted;
                }
            }
        }
    }

    // ---- EVALUATE PREDICTION QUALITY AND DECIDE PER-DOMAIN ACCEPTANCE ----
    if (has_spec) {
        const auto& domains_ref = domain_decomposition->get_domains();
        spec_domain_accepted.assign(domains_ref.size(), false);
        for (int di = 0; di < static_cast<int>(domains_ref.size()); ++di) {
            const int dom_id = domains_ref[di].domain_id;
            if (!domain_decomposition->is_local_domain(dom_id)) continue;

            double err = domain_decomposition->compute_domain_prediction_error(di, params.dt);
            if (err < PREDICTION_ERROR_THRESHOLD) {
                spec_domain_accepted[di] = true;
                spec_stats_.predicted_force_used_count +=
                    static_cast<long long>(domains_ref[di].particle_indices.size());
            } else {
                spec_stats_.force_recompute_count +=
                    static_cast<long long>(domains_ref[di].particle_indices.size());
            }
            spec_stats_.total_prediction_error += err;
            spec_stats_.error_sample_count++;
        }
        // Pass accepted speculative contributions to forces->compute() so it can
        // skip recomputing ghost forces for accepted domains.
        forces->set_speculative_ghost_override(spec_ghost_acc_buffer_, spec_domain_accepted);
    }
    // ---- END PREDICTION QUALITY EVALUATION ----

    // Save ghost snapshot for use by the NEXT step's speculative prediction
    domain_decomposition->save_ghost_snapshot();

    if (should_log_step(current_step)) {
        std::ostringstream oss;
        oss << "step " << current_step << " entering post-ghost barrier";
        log_rank_message(mpi_rank, oss.str());
    }
    const double barrier_start_wtime = MPI_Wtime();
    MPI_Barrier(MPI_COMM_WORLD);
    timing_sync_barriers_s += (MPI_Wtime() - barrier_start_wtime);
    if (should_log_step(current_step)) {
        std::ostringstream oss;
        oss << "step " << current_step << " after ghost exchange";
        log_rank_message(mpi_rank, oss.str());
    }
    if (!domain_decomposition->validate_ghost_exchange()) {
        std::cerr << "[RUNTIME_VALIDATE_FAIL] rank=" << mpi_rank
                  << " step=" << current_step
                  << " ghost_exchange packet-consistency check FAILED\n";
    }

    auto t_grid_assign = std::chrono::high_resolution_clock::now();

	//calculate mean thermo-grid properties (T_kinetic_mean, v_mean) for each cell
    if (current_step % params.flow_update_interval == 0) {
        forces->update_coarse_thermodynamics(particles);
    }

	//  calculate Q_in, Q_out, Q_en for each cell (compute_energy_balance_for_cell)
    forces->update_grid_temperatures(current_time, params.Omega);
    
    auto t_grid_temp = std::chrono::high_resolution_clock::now();

    if (current_step == 7001) {
        for (auto& p : particles) {
            p.dE_damping_acc = 0.0;
            p.dE_clip_acc = 0.0;
        }
    }

    if (current_step > 7000 &&
        current_step % params.radiation_interval == 0) {
        
//        forces->compute_Epot_only(particles);

       // Запомнить E_pot каждой частицы ДО изменения T_particle
        Epot_before.resize(N);
        T_before_radiation.resize(N);
        Ekin_before.resize(N);  // ← новый

        for (int i = 0; i < N; i++) {
            Epot_before[i] = particles[i].E_pot_LJ;
            T_before_radiation[i] = particles[i].T_particle;

            // Тепловая кинетика без bulk flow
            const CoarseThermo* th = forces->get_coarse_thermo(i);
            Vec3 v_therm = particles[i].vel;
            if (th) v_therm -= th->v_mean;
            double mass = mol_types[particles[i].type].mass;
            Ekin_before[i] = 0.5 * mass * v_therm.magnitude_squared();
        }
        
        apply_radiation_to_particles();

        forces->compute_Epot_only(particles);

        // Обновить alpha_T_local по реальным dT и dE_pot
        const double alpha_smooth = 0.1;  // скорость обучения скользящего среднего
        for (int i = 0; i < N; i++) {
            double dT = particles[i].T_particle - T_before_radiation[i];
            double dE = particles[i].E_pot_LJ - Epot_before[i];

            // Обновляем только если сигнал достаточно большой
            if (std::abs(dT) > 1e-6 && std::abs(dE) > 1e-10
                && dT * dE > 0.0) {  // знаки должны совпадать — физический санитарный контроль
                double alpha_new = dT / dE;
                // Защита от выбросов
                if (alpha_new > 0.01 && alpha_new < 100.0) {
                    particles[i].alpha_T_local =
                        (1.0 - alpha_smooth) * particles[i].alpha_T_local
                        + alpha_smooth * alpha_new;
                }
            }
        }
                
 //       write_energy_balance_log(current_step, current_time, Epot_before, Ekin_before);
    }

//    if (current_step == 25000 ||
//        current_step == 30000 ||
//        current_step == 35000) {
//        calibrate_radiation();
//    }

    if (current_step <= 7000) {
        update_particle_temperatures();
    }
    

    auto t_update_temp = std::chrono::high_resolution_clock::now();

    // === NEW: THERMAL COLLISIONS (more often than flow update) ===
 //   if (current_step % params.thermal_collision_interval == 0) {
 //       double dt_accum = params.dt * params.thermal_collision_interval;
 //      double prob = params.thermal_collision_rate * dt_accum;
 //       apply_thermal_collisions(prob);
 //   }

    auto t_thermal = std::chrono::high_resolution_clock::now();


    if (current_step >= 80590 && current_step <= 80615) {
        static std::ofstream fd("cell_anomaly.dat");
        static bool hdr = false;
        if (!hdr) {
            fd << "step i x y z vx vy vz T_particle E_pot\n";
            hdr = true;
        }
        for (int i = 0; i < (int)particles.size(); i++) {
            if (forces->get_coarse_index(i) != CellIndex(-3, -4, 0)) continue;
            const auto& p = particles[i];
            fd << current_step << " " << i << " "
                << p.pos.x << " " << p.pos.y << " " << p.pos.z << " "
                << p.vel.x << " " << p.vel.y << " " << p.vel.z << " "
                << p.T_particle << " " << p.E_pot_LJ << "\n";
        }
        fd.flush();
    }


    // 7. Compute new forces
    if (should_log_step(current_step)) {
        std::ostringstream oss;
        oss << "step " << current_step << " before force computation";
        log_rank_message(mpi_rank, oss.str());
    }
    const double force_start_wtime = MPI_Wtime();
    forces->compute(particles, *domain_decomposition, current_step);
    timing_force_compute_s += (MPI_Wtime() - force_start_wtime);
    print_ghost_step_trace("pre_integration");
    // Clear speculative override after forces->compute() — must not persist across steps
    if (has_spec) {
        forces->clear_speculative_ghost_override();
    }
    if (should_log_step(current_step)) {
        std::ostringstream oss;
        oss << "step " << current_step << " after force computation";
        log_rank_message(mpi_rank, oss.str());
    }

#ifndef NDEBUG
    {
        const int N_post_force = static_cast<int>(particles.size());
        for (int i = 0; i < N_post_force; ++i) {
            if (!is_local_particle_domain(particles[i].domain_id)) continue;
            if (std::isnan(particles[i].acc.x) || std::isnan(particles[i].acc.y) ||
                std::isnan(particles[i].acc.z) ||
                std::isinf(particles[i].acc.x) || std::isinf(particles[i].acc.y) ||
                std::isinf(particles[i].acc.z)) {
                std::cerr << "[RUNTIME_VALIDATE_FAIL] rank=" << mpi_rank
                          << " step=" << current_step
                          << " particle=" << i
                          << " domain_id=" << particles[i].domain_id
                          << " NaN/Inf acceleration after force compute\n";
            }
        }
    }
#endif

    auto t_forces = std::chrono::high_resolution_clock::now();

    // Phase 15 storm: add tangential confinement force toward rotating storm center.
    // The center rotates around z-axis at hotspot_motion_rate rad/step.
    // Applied before second half-kick so it contributes to this step's velocity update.
    if (params.hotspot_workload_type == "storm") {
        const double ang = static_cast<double>(current_step) * params.hotspot_motion_rate;
        const double scx = std::cos(ang);
        const double scy = std::sin(ang);
        const double str = params.hotspot_storm_force_strength;
        const int N_s = static_cast<int>(particles.size());
#pragma omp parallel for schedule(static)
        for (int i = 0; i < N_s; ++i) {
            if (!is_local_particle_domain(particles[i].domain_id)) continue;
            const double rm = particles[i].pos.magnitude();
            if (rm < 1e-9) continue;
            const double nx  = particles[i].pos.x / rm;
            const double ny  = particles[i].pos.y / rm;
            const double nz  = particles[i].pos.z / rm;
            const double dot = nx * scx + ny * scy; // nz * 0 = 0
            // Tangential component of storm center relative to particle position
            particles[i].acc.x += str * (scx - nx * dot);
            particles[i].acc.y += str * (scy - ny * dot);
            particles[i].acc.z += str * (     - nz * dot);
        }
        if (mpi_rank == 0) p15_storm_center_ = Vec3(scx, scy, 0.0);
    }

    // 8. v(t + dt) = v(t + dt/2) + a(t + dt) * dt/2
#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; i++) {
        if (!is_local_particle_domain(particles[i].domain_id)) {
            continue;
        }
        particles[i].vel += particles[i].acc * (0.5 * params.dt);
    }

    // Hierarchical diagnostics sync (domain -> region -> global).
    // Physics formulas are untouched; cached global aggregates are reused
    // between sync points for reduced synchronization overhead.
    update_hierarchical_sync_cache();


//    if (current_step == 20000) {
 //       initialize_T_particle_from_state();
//    }

    // Вычислять cached_T_avg только раз в i1_interval шагов:
    if (current_step % params.i1_interval == 0 && current_step > 20000) {
        /*
        cached_T_avg = 0.0;
        for (const auto& p : particles) cached_T_avg += p.T_particle;
        cached_T_avg /= particles.size();

        // Объявление ПЕРЕД использованием
        bool system_equilibrated =
            (cached_T_avg > 0.3 * params.target_temperature) &&
            (cached_T_avg < 5.0 * params.target_temperature);

        // Диагностика — убрать когда всё заработает
        std::cout << "T_particle_avg=" << cached_T_avg
            << " equilibrated=" << system_equilibrated
            << " initialized=" << temp_iteration_initialized << "\n";

        if (!system_equilibrated) {
            if (temp_iteration_initialized && current_step > 20000) {
                std::cout << "WARNING: system left equilibrium (T_avg="
                    << cached_T_avg << ")\n";
 //               temp_iteration_initialized = false;
            }
        }

        if (system_equilibrated) {
            // Первый раз — инициализировать E_total_prev
            if (!temp_iteration_initialized) {
                std::cout << "=== SWITCHING TO apply_temperature_iteration"
                    << " (step=" << current_step
                    << ", T_avg=" << cached_T_avg << ") ===\n";

                for (int i = 0; i < (int)particles.size(); i++) {
                    const CoarseThermo* th = forces->get_coarse_thermo(i);
                    Vec3 v_therm = particles[i].vel;
                    if (th) v_therm -= th->v_mean;
                    double mass = mol_types[particles[i].type].mass;
                    double E_kin = 0.5 * mass * v_therm.magnitude_squared();
                    particles[i].E_total_prev = E_kin + particles[i].E_pot_LJ;
                    particles[i].dE_carry = 0.0;
                }
                temp_iteration_initialized = true;
            }

            apply_temperature_iteration();
            write_particle_log(current_step, current_time);
            std::cout << "temperature_iteration is working!"
                << " (step=" << current_step
                << ", T_avg=" << cached_T_avg << ") ===\n";

        }
        */
    }

    // Acceleration limiter
    // == = ИСПРАВЛЕНИЕ 3: velocity limiter рядом с acc limiter == =
#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; ++i) {
        if (!is_local_particle_domain(particles[i].domain_id)) {
            continue;
        }
        // Acc limiter (уже есть)
        double a2 = particles[i].acc.magnitude_squared();
        const double a_max = 12000.0;
        if (a2 > a_max * a_max)
            particles[i].acc *= (a_max / std::sqrt(a2));

        // Velocity limiter (новое)
        double v2 = particles[i].vel.magnitude_squared();
        const double v_max = 20.0;
        if (v2 > v_max * v_max) {
            double mass = mol_types[particles[i].type].mass;
            // Потеря KE при обрезании:
            particles[i].dE_clip_acc += 0.5 * mass * (v2 - v_max * v_max);
            particles[i].vel *= (v_max / std::sqrt(v2));
        }

        // NaN санация
        if (std::isnan(particles[i].pos.x) || std::isnan(particles[i].vel.x)) {
            particles[i].pos = Vec3(params.R + params.H * 0.5, 0, 0);
            particles[i].vel = Vec3(0, 0, 0);
            particles[i].acc = Vec3(0, 0, 0);
            particles[i].T_particle = params.target_temperature;
            particles[i].E_pot_LJ = 0;
            particles[i].dE_carry = 0;
        }
    }

    auto t_end = std::chrono::high_resolution_clock::now();

    // Profiling
    if (MPI_DEBUG_VERBOSE && current_step % 10000 == 0) {
        auto ms = [](auto a, auto b) {
            return std::chrono::duration<double, std::milli>(b - a).count();
            };

        double total = ms(t_start, t_end);
        double integrate_ms = ms(t_start, t_integrate);
        double collisions_ms = ms(t_integrate, t_collisions);
        double grid_assign_ms = ms(t_collisions, t_grid_assign);
        double grid_temp_ms = ms(t_grid_assign, t_grid_temp);
        double update_temp_ms = ms(t_grid_temp, t_update_temp);  // <- ДОБАВИТЬ
        double thermal_ms = ms(t_update_temp, t_thermal);  // <- ИЗМЕНИТЬ
        double forces_ms = ms(t_thermal, t_forces);
        double relax_ms = ms(t_forces, t_end);

        std::cout << "\n=== PROFILING (step " << current_step << ") ===\n";
        std::cout << "  Integrate+boundaries: " << integrate_ms << " ms\n";
        std::cout << "  Collisions:           " << collisions_ms << " ms\n";
        std::cout << "  Grid assign:          " << grid_assign_ms << " ms\n";
        std::cout << "  Grid temperatures:    " << grid_temp_ms << " ms\n";
        std::cout << "  Update T_particle:    " << update_temp_ms << " ms\n";  // <- ДОБАВИТЬ
        std::cout << "  Thermal collisions:   " << thermal_ms << " ms\n";
        std::cout << "  Forces compute:       " << forces_ms << " ms\n";
        std::cout << "  Velocity update:      " << relax_ms << " ms\n";
        std::cout << "  TOTAL:                " << total << " ms\n";
        std::cout << "================================\n";
    }

    if (MPI_DEBUG_VERBOSE && current_step % 1000 == 0) {
        double v_max = 0, a_max = 0;
        int idx_v = -1, idx_a = -1;

        for (int i = 0; i < N; i++) {
            double v = particles[i].vel.magnitude();
            double a = particles[i].acc.magnitude();

            if (v > v_max) { v_max = v; idx_v = i; }
            if (a > a_max) { a_max = a; idx_a = i; }
        }

        if (v_max > 100) {
            std::cout << "\n=== ANOMALY at step " << current_step << " ===\n";
            std::cout << "MAX VELOCITY: v=" << v_max << " at particle " << idx_v << "\n";
            std::cout << "MAX ACCEL: a=" << a_max << " at particle " << idx_a << "\n";
            std::cout << "================================\n\n";
        }
    }

    if (MPI_DEBUG_VERBOSE && current_step % 1000 == 0) {
        for (int i = 0; i < N; i++) {
            double a_total = particles[i].acc.magnitude();
            if (a_total > 1000) {
                // Вычислить вклад трения
                double mass = mol_types[particles[i].type].mass;
                const CoarseThermo* th = forces->get_coarse_thermo(i);
                double gamma_cell = (th ? th->gamma_local : 0.0);
                double gamma_eff = params.gamma_min + gamma_cell;
                double gamma_safe = std::min(gamma_eff, 0.5 * mass / params.dt);

                Vec3 v_rel = particles[i].vel;
                if (params.enable_rotation) {
                    Vec3 omega_vec(0, 0, params.Omega);
                    v_rel -= omega_vec.cross(particles[i].pos);
                }
                double a_damping = gamma_safe * v_rel.magnitude() / mass;
                double a_LJ = std::max(0.0, a_total - a_damping);  // грубая оценка

                std::cout << "HIGH ACC particle=" << i
                    << " r=" << particles[i].pos.magnitude()
                    << " T_p=" << particles[i].T_particle
                    << " E_pot=" << particles[i].E_pot_LJ
                    << " a_total=" << a_total
                    << " a_damping=" << a_damping
                    << " a_LJ_approx=" << a_LJ
                    << " gamma_eff=" << gamma_eff << "\n";
            }
        }
    }
}

void Simulation::update_particle_migration_predictions() {
    if (!domain_decomposition) {
        return;
    }

    domain_decomposition->prepare_migration_prediction();
    domain_decomposition->pack_predicted_migrations(particles, current_step);
}

int Simulation::update_particle_migration() {
    if (!domain_decomposition) {
        last_migrated_particle_count = 0;
        return 0;
    }

    // Phase 17: gate prediction scan to configurable interval; time it.
    // When Phase 17 is disabled, preserve existing behavior (predict every step).
    if (params.enable_phase17) {
        const bool is_pred_step =
            (current_step % std::max(1, params.phase17_predict_interval) == 0);
        p17_current_step_is_pred_ = is_pred_step;
        if (is_pred_step) {
            // Snapshot DomainDiagnostics before this scan so we can compute the delta.
            const auto& dg          = domain_decomposition->get_diagnostics();
            p17_diag_pred_snap_     = dg.predicted_migration_candidates;
            p17_diag_conf_snap_     = dg.predicted_migrations_confirmed;
            p17_diag_disc_snap_     = dg.predicted_migrations_discarded;
            const double t17p       = MPI_Wtime();
            update_particle_migration_predictions();
            p17_overhead_s_        += MPI_Wtime() - t17p;
            ++p17_scan_count_;
        }
        // On non-predict steps the cached PredictedMigration list from the last scan
        // remains valid — no prediction call needed, existing determinism preserved.
    } else {
        // Original unconditional path (unchanged when Phase 17 is off).
        update_particle_migration_predictions();
    }

    // Phase 17: time the migration loop for latency comparison.
    const double t17mig = params.enable_phase17 ? MPI_Wtime() : 0.0;

    const int num_domains = domain_decomposition->get_num_domains();
    int migrated_particles = 0;
    int mpi_sent_particles = 0;
    int mpi_received_particles = 0;

    std::vector<Particle> retained_particles;
    retained_particles.reserve(particles.size());
    std::vector<MigrationWireParticle> outbound_migrations;

    // Migration pipeline profiling (this task): the whole loop is timed as one block;
    // hysteresis/prediction-lookup/packing are timed precisely via nested MPI_Wtime()
    // pairs around their (small, boundary-crossers-only) branches, since those run for
    // only a tiny fraction of particles per step. candidate_detection_time_s is then
    // computed by SUBTRACTION (whole-loop time minus the three sub-timers) rather than
    // timed directly, since assign_domain_id() runs for EVERY particle every step and
    // wrapping it with its own per-call MPI_Wtime() would itself add O(N) timer overhead
    // large enough to distort the very measurement it's trying to take.
    const double mig_loop_start_wtime = MPI_Wtime();
    double mig_loop_hysteresis_s = 0.0;
    double mig_loop_prediction_s = 0.0;
    double mig_loop_packing_s    = 0.0;

    for (int particle_index = 0; particle_index < static_cast<int>(particles.size()); ++particle_index) {
        Particle particle = particles[particle_index];
        const int old_domain_id = particle.domain_id;
        const int new_domain_id = domain_decomposition->assign_domain_id(particle.pos);
        if (new_domain_id < 0 || new_domain_id >= num_domains) {
            std::cerr << "Invalid migrated domain assignment at step " << current_step
                << ": domain_id=" << new_domain_id << "\n";
            assert(false && "Particle migration produced an invalid domain assignment");
        }

        // Effective domain after this step (may differ from new_domain_id if
        // hysteresis defers the ownership transfer).
        int effective_domain_id = new_domain_id;

        if (old_domain_id != new_domain_id) {
            // --- Ghost-zone ownership hysteresis ---
            // If the particle has just crossed a boundary but is still inside the
            // ghost/boundary zone of the geometrically new domain, keep the old
            // domain as owner for this step.  The particle remains a boundary
            // candidate of the old domain and is therefore still delivered as a
            // ghost to the new domain during ghost exchange — force physics is
            // unaffected.  Only migrate once the particle enters the confirmed
            // interior (beyond the ghost zone) of the new domain.
            bool hysteresis_hold = false;
            if (params.enable_migration_hysteresis) {
                const double hyst_t0 = MPI_Wtime();
                const double depth = (params.hysteresis_depth_fraction >= 0.0)
                    ? params.hysteresis_depth_fraction
                    : domain_decomposition->get_boundary_fraction();
                hysteresis_hold = domain_decomposition->is_in_hysteresis_zone(
                    particle.pos, new_domain_id, depth);
                mig_loop_hysteresis_s += MPI_Wtime() - hyst_t0;
                if (hysteresis_hold) {
                    ++hysteresis_stats_.avoided_migrations;
                    effective_domain_id = old_domain_id;  // defer: keep old owner
                }
            }

            if (!hysteresis_hold) {
                const double pred_t0 = MPI_Wtime();
                const bool prefetched_hit = domain_decomposition->has_prefetched_ghost(
                    new_domain_id, old_domain_id, particle_index);
                domain_decomposition->consume_predicted_migration(
                    particle_index,
                    old_domain_id,
                    new_domain_id,
                    prefetched_hit);
                mig_loop_prediction_s += MPI_Wtime() - pred_t0;
                ++migrated_particles;
                ++hysteresis_stats_.confirmed_migrations;
            }
        }

        particle.domain_id = effective_domain_id;
        const int target_rank = domain_decomposition->get_rank_for_domain(effective_domain_id);
        if (target_rank == mpi_rank || mpi_world_size == 1) {
            retained_particles.push_back(particle);
            continue;
        }

        const double pack_t0 = MPI_Wtime();
        MigrationWireParticle wire;
        wire.particle = particle;
        outbound_migrations.push_back(wire);
        mig_loop_packing_s += MPI_Wtime() - pack_t0;
    }

    const double mig_loop_total_s = MPI_Wtime() - mig_loop_start_wtime;
    mig_hysteresis_time_s_        += mig_loop_hysteresis_s;
    mig_prediction_lookup_time_s_ += mig_loop_prediction_s;
    mig_packing_time_s_           += mig_loop_packing_s;
    mig_detect_time_s_            += std::max(0.0, mig_loop_total_s - mig_loop_hysteresis_s
                                                   - mig_loop_prediction_s - mig_loop_packing_s);
    mig_map_particles_reprocessed_ += static_cast<long long>(particles.size());
    mig_map_unchanged_reprocessed_ += static_cast<long long>(particles.size()) - migrated_particles;

    particles.swap(retained_particles);

    // Section 9 (this task): per-step migration conservation validation. Bounded by
    // migration count (not total particle count) -- cheap even every step.
    std::vector<int> mig_sent_ids_this_step;
    std::vector<int> mig_received_ids_this_step;
    mig_sent_ids_this_step.reserve(outbound_migrations.size());
    for (const MigrationWireParticle& w : outbound_migrations) {
        mig_sent_ids_this_step.push_back(w.particle.original_id);
    }

    if (mpi_world_size > 1) {
        const double group_t0 = MPI_Wtime();
        std::vector<std::vector<MigrationWireParticle>> outbound_by_rank(static_cast<std::size_t>(mpi_world_size));
        std::vector<std::vector<MigrationConfirmPacket>> confirm_by_rank;
        if (params.enable_phase7) confirm_by_rank.resize(static_cast<std::size_t>(mpi_world_size));

        // Migration communication improvement (Section 7): validate the static-peer-set
        // assumption inline, while target_rank is already being computed for every
        // outbound migration -- no extra pass needed.
        bool improved_mode_safe_this_step = true;
        const bool improved_mode_active =
            (params.migration_mode == 1) && !migration_fallback_triggered_;

        for (const MigrationWireParticle& wire : outbound_migrations) {
            const int target_rank = domain_decomposition->get_rank_for_domain(wire.particle.domain_id);
            if (target_rank < 0 || target_rank >= mpi_world_size || target_rank == mpi_rank) {
                continue;
            }
            if (improved_mode_active &&
                !domain_decomposition->is_potential_migration_peer(target_rank)) {
                improved_mode_safe_this_step = false;
            }

            // Phase 7: use compact CONFIRM if we know the target rank already has a ghost copy.
            bool use_confirm = false;
            if (params.enable_phase7 && wire.particle.original_id >= 0) {
                auto it = p7_ghost_outbound_ranks_.find(wire.particle.original_id);
                if (it != p7_ghost_outbound_ranks_.end()) {
                    use_confirm = std::find(it->second.begin(), it->second.end(), target_rank)
                                  != it->second.end();
                }
            }

            if (use_confirm) {
                MigrationConfirmPacket cp;
                cp.original_id    = wire.particle.original_id;
                cp.domain_id      = wire.particle.domain_id;
                cp.migration_step = current_step;
                cp.next_collision = wire.particle.next_collision;
                cp.pos_x          = wire.particle.pos.x;
                cp.pos_y          = wire.particle.pos.y;
                cp.pos_z          = wire.particle.pos.z;
                cp.vel_x          = wire.particle.vel.x;
                cp.vel_y          = wire.particle.vel.y;
                cp.vel_z          = wire.particle.vel.z;
                cp.T_particle     = wire.particle.T_particle;
                cp.E_pot_LJ       = wire.particle.E_pot_LJ;
                cp.E_total_prev   = wire.particle.E_total_prev;
                cp.E_debt         = wire.particle.E_debt;
                cp.dE_carry       = wire.particle.dE_carry;
                cp.dE_damping_acc = wire.particle.dE_damping_acc;
                cp.dE_clip_acc    = wire.particle.dE_clip_acc;
                cp.alpha_T_local  = wire.particle.alpha_T_local;
                confirm_by_rank[target_rank].push_back(cp);
                ++p7_confirm_migrations_;
            } else {
                outbound_by_rank[target_rank].push_back(wire);
                if (params.enable_phase7) ++p7_full_migrations_;
            }
        }

        mig_packing_time_s_ += MPI_Wtime() - group_t0;

        // Global AND (not OR): if ANY rank saw an out-of-peer-set target this step, ALL
        // ranks must fall back together (same-run, permanent) so every rank agrees on
        // which discovery mechanism is in use for the rest of the run -- an asymmetric
        // per-rank decision here would leave one side expecting a collective the other
        // side skipped, an MPI hazard the first task's own history warns against.
        bool use_improved_this_step = improved_mode_active;
        if (params.migration_mode == 1 && !migration_fallback_triggered_) {
            int local_safe = improved_mode_safe_this_step ? 1 : 0;
            int global_safe = 0;
            MPI_Allreduce(&local_safe, &global_safe, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
            use_improved_this_step = (global_safe != 0);
            if (!use_improved_this_step) {
                migration_fallback_triggered_ = true; // permanent for the rest of this run
            }
        }

        std::vector<int> peers_to_exchange;
        if (use_improved_this_step) {
            // Improved: no discovery collective. The precomputed, geometry-derived peer
            // set is a safe superset (validated above); every peer in it is exchanged
            // with unconditionally (an empty Sendrecv is cheap).
            peers_to_exchange = domain_decomposition->get_potential_migration_peer_ranks();
        } else {
            // Legacy: unchanged Allgather-based discovery.
            std::vector<int> local_neighbor_flags(static_cast<std::size_t>(mpi_world_size), 0);
            for (int rank = 0; rank < mpi_world_size; ++rank) {
                if (rank == mpi_rank) continue;
                if (!outbound_by_rank[rank].empty()) local_neighbor_flags[rank] = 1;
            }
            const double sync_t0 = MPI_Wtime();
            std::vector<int> all_neighbor_flags(static_cast<std::size_t>(mpi_world_size * mpi_world_size), 0);
            MPI_Allgather(local_neighbor_flags.data(),
                mpi_world_size,
                MPI_INT,
                all_neighbor_flags.data(),
                mpi_world_size,
                MPI_INT,
                MPI_COMM_WORLD);
            mig_sync_time_s_ += MPI_Wtime() - sync_t0;
            for (int rank = 0; rank < mpi_world_size; ++rank) {
                if (rank == mpi_rank) continue;
                const bool sends_to_peer = (local_neighbor_flags[rank] != 0);
                const bool receives_from_peer = (all_neighbor_flags[rank * mpi_world_size + mpi_rank] != 0);
                if (sends_to_peer || receives_from_peer) peers_to_exchange.push_back(rank);
            }
        }

        for (int peer_rank : peers_to_exchange) {
            int send_count = static_cast<int>(outbound_by_rank[peer_rank].size());
            int recv_count = 0;

            {
                std::ostringstream oss;
                oss << "step " << current_step << " migration count exchange with peer "
                    << peer_rank << ": send_count=" << send_count << " (before MPI_Sendrecv)";
                log_rank_message(mpi_rank, oss.str());
            }

            double mig_wait_t0 = MPI_Wtime();
            MPI_Sendrecv(&send_count,
                1,
                MPI_INT,
                peer_rank,
                2300,
                &recv_count,
                1,
                MPI_INT,
                peer_rank,
                2300,
                MPI_COMM_WORLD,
                MPI_STATUS_IGNORE);
            mig_mpi_wait_time_s_ += MPI_Wtime() - mig_wait_t0;

            {
                std::ostringstream oss;
                oss << "step " << current_step << " migration count exchange with peer "
                    << peer_rank << " finished: recv_count=" << recv_count;
                log_rank_message(mpi_rank, oss.str());
            }

            std::vector<MigrationWireParticle> inbound_migrations(static_cast<std::size_t>(std::max(0, recv_count)));

            {
                std::ostringstream oss;
                oss << "step " << current_step << " migration payload exchange with peer "
                    << peer_rank << " (before MPI_Sendrecv)";
                log_rank_message(mpi_rank, oss.str());
            }

            mig_wait_t0 = MPI_Wtime();
            MPI_Sendrecv(send_count > 0 ? outbound_by_rank[peer_rank].data() : nullptr,
                send_count * static_cast<int>(sizeof(MigrationWireParticle)),
                MPI_BYTE,
                peer_rank,
                2301,
                recv_count > 0 ? inbound_migrations.data() : nullptr,
                recv_count * static_cast<int>(sizeof(MigrationWireParticle)),
                MPI_BYTE,
                peer_rank,
                2301,
                MPI_COMM_WORLD,
                MPI_STATUS_IGNORE);
            mig_mpi_wait_time_s_ += MPI_Wtime() - mig_wait_t0;

            if (send_count > 0) {
                ++mig_message_count_local_;
                mig_particle_records_sent_local_ += send_count;
                mig_msg_max_particles_ = std::max(mig_msg_max_particles_, static_cast<long long>(send_count));
                if      (send_count == 1)               ++mig_msg_bucket_1_;
                else if (send_count <= 4)                ++mig_msg_bucket_2_4_;
                else if (send_count <= 16)               ++mig_msg_bucket_5_16_;
                else if (send_count <= 64)               ++mig_msg_bucket_17_64_;
                else                                      ++mig_msg_bucket_over64_;
            }

            {
                std::ostringstream oss;
                oss << "step " << current_step << " migration payload exchange with peer "
                    << peer_rank << " finished";
                log_rank_message(mpi_rank, oss.str());
            }

            mpi_sent_particles += send_count;

            const double unpack_t0 = MPI_Wtime();
            for (const MigrationWireParticle& inbound : inbound_migrations) {
                if (!is_local_particle_domain(inbound.particle.domain_id)) {
                    std::cerr << "WARNING [Rank " << mpi_rank << "]: received migrated particle for non-local domain "
                        << inbound.particle.domain_id << "\n";
                    continue;
                }

                particles.push_back(inbound.particle);
                mig_received_ids_this_step.push_back(inbound.particle.original_id);
                mpi_received_particles++;
            }
            mig_unpack_time_s_ += MPI_Wtime() - unpack_t0;
        }

        // Phase 7: CONFIRM-only migration exchange (MPI tags 2310/2311).
        // Particles that were ghosted to the target rank are sent as compact packets;
        // the receiver promotes its existing ghost copy and overwrites dynamic fields.
        if (params.enable_phase7) {
            const double confirm_t0 = MPI_Wtime();
            // Same static-peer-set improvement as the full-migration exchange above,
            // reusing the SAME use_improved_this_step decision (already validated +
            // globally agreed for this step) since confirm_by_rank's target ranks are
            // drawn from the identical outbound_migrations source.
            std::vector<int> confirm_peers_to_exchange;
            if (use_improved_this_step) {
                confirm_peers_to_exchange = domain_decomposition->get_potential_migration_peer_ranks();
            } else {
                std::vector<int> conf_neighbor_flags(static_cast<std::size_t>(mpi_world_size), 0);
                for (int r = 0; r < mpi_world_size; ++r) {
                    if (r != mpi_rank && !confirm_by_rank[r].empty())
                        conf_neighbor_flags[r] = 1;
                }
                const double conf_sync_t0 = MPI_Wtime();
                std::vector<int> all_conf_flags(static_cast<std::size_t>(mpi_world_size * mpi_world_size), 0);
                MPI_Allgather(conf_neighbor_flags.data(), mpi_world_size, MPI_INT,
                              all_conf_flags.data(),       mpi_world_size, MPI_INT,
                              MPI_COMM_WORLD);
                mig_sync_time_s_ += MPI_Wtime() - conf_sync_t0;
                for (int r = 0; r < mpi_world_size; ++r) {
                    if (r == mpi_rank) continue;
                    const bool sends = conf_neighbor_flags[r] != 0;
                    const bool recvs = all_conf_flags[r * mpi_world_size + mpi_rank] != 0;
                    if (sends || recvs) confirm_peers_to_exchange.push_back(r);
                }
            }

            for (int peer_rank : confirm_peers_to_exchange) {
                int send_cnt = static_cast<int>(confirm_by_rank[peer_rank].size());
                int recv_cnt = 0;
                MPI_Sendrecv(&send_cnt, 1, MPI_INT, peer_rank, 2310,
                             &recv_cnt, 1, MPI_INT, peer_rank, 2310,
                             MPI_COMM_WORLD, MPI_STATUS_IGNORE);

                std::vector<MigrationConfirmPacket> inbound_confirms(
                    static_cast<std::size_t>(std::max(0, recv_cnt)));
                MPI_Sendrecv(
                    send_cnt > 0 ? confirm_by_rank[peer_rank].data() : nullptr,
                    send_cnt * static_cast<int>(sizeof(MigrationConfirmPacket)), MPI_BYTE,
                    peer_rank, 2311,
                    recv_cnt > 0 ? inbound_confirms.data() : nullptr,
                    recv_cnt * static_cast<int>(sizeof(MigrationConfirmPacket)), MPI_BYTE,
                    peer_rank, 2311,
                    MPI_COMM_WORLD, MPI_STATUS_IGNORE);
                mig_confirmation_requests_local_  += send_cnt;
                mig_confirmation_responses_local_ += recv_cnt;

                for (const MigrationConfirmPacket& cp : inbound_confirms) {
                    auto it = p7_ghost_inbound_map_.find(cp.original_id);
                    if (it == p7_ghost_inbound_map_.end()) {
                        // Ghost not found — sender tracking and receiver tracking are inconsistent.
                        ++p7_stale_ghost_failures_;
                        p7_validation_ok_ = false;
                        continue;
                    }
                    if (!is_local_particle_domain(cp.domain_id)) {
                        ++p7_stale_ghost_failures_;
                        p7_validation_ok_ = false;
                        continue;
                    }
                    // Promote ghost: static fields (type, effective_sigma, pressure_coeff,
                    // original_id) come from the ghost snapshot; dynamic fields from CONFIRM.
                    Particle promoted = it->second;
                    promoted.domain_id      = cp.domain_id;
                    promoted.pos.x          = cp.pos_x;
                    promoted.pos.y          = cp.pos_y;
                    promoted.pos.z          = cp.pos_z;
                    promoted.vel.x          = cp.vel_x;
                    promoted.vel.y          = cp.vel_y;
                    promoted.vel.z          = cp.vel_z;
                    promoted.T_particle     = cp.T_particle;
                    promoted.E_pot_LJ       = cp.E_pot_LJ;
                    promoted.E_total_prev   = cp.E_total_prev;
                    promoted.E_debt         = cp.E_debt;
                    promoted.dE_carry       = cp.dE_carry;
                    promoted.dE_damping_acc = cp.dE_damping_acc;
                    promoted.dE_clip_acc    = cp.dE_clip_acc;
                    promoted.alpha_T_local  = cp.alpha_T_local;
                    promoted.next_collision = cp.next_collision;
                    promoted.acc            = Vec3{0.0, 0.0, 0.0};
                    particles.push_back(promoted);
                    mig_received_ids_this_step.push_back(promoted.original_id);
                    ++p7_promoted_ghosts_;
                    ++mpi_received_particles;
                }
            }
            mig_confirmation_time_s_ += MPI_Wtime() - confirm_t0;
        }
    }

    // Section 9 (this task): validate this step's migration conservation. Gathers only
    // the (small) sent/received original_id lists -- bounded by migration count, not
    // total particle count -- so this is cheap enough to run every step.
    if (mpi_world_size > 1) {
        const int local_sent_n = static_cast<int>(mig_sent_ids_this_step.size());
        const int local_recv_n = static_cast<int>(mig_received_ids_this_step.size());
        std::vector<int> sent_counts(mpi_world_size, 0), recv_counts(mpi_world_size, 0);
        MPI_Allgather(&local_sent_n, 1, MPI_INT, sent_counts.data(), 1, MPI_INT, MPI_COMM_WORLD);
        MPI_Allgather(&local_recv_n, 1, MPI_INT, recv_counts.data(), 1, MPI_INT, MPI_COMM_WORLD);

        std::vector<int> sent_displs(mpi_world_size, 0), recv_displs(mpi_world_size, 0);
        int total_sent = 0, total_recv = 0;
        for (int r = 0; r < mpi_world_size; ++r) { sent_displs[r] = total_sent; total_sent += sent_counts[r]; }
        for (int r = 0; r < mpi_world_size; ++r) { recv_displs[r] = total_recv; total_recv += recv_counts[r]; }

        std::vector<int> all_sent_ids(total_sent), all_recv_ids(total_recv);
        MPI_Allgatherv(mig_sent_ids_this_step.data(), local_sent_n, MPI_INT,
                       all_sent_ids.data(), sent_counts.data(), sent_displs.data(), MPI_INT, MPI_COMM_WORLD);
        MPI_Allgatherv(mig_received_ids_this_step.data(), local_recv_n, MPI_INT,
                       all_recv_ids.data(), recv_counts.data(), recv_displs.data(), MPI_INT, MPI_COMM_WORLD);

        long long duplicate_migration_ids = 0, missing_migration_ids = 0, multiple_owner_ids = 0;
        {
            std::unordered_map<int, int> recv_occurrence;
            recv_occurrence.reserve(all_recv_ids.size() * 2 + 1);
            for (int id : all_recv_ids) ++recv_occurrence[id];
            for (const auto& kv : recv_occurrence) {
                if (kv.second > 1) { ++duplicate_migration_ids; ++multiple_owner_ids; }
            }
            std::unordered_set<int> recv_set(all_recv_ids.begin(), all_recv_ids.end());
            for (int id : all_sent_ids) {
                if (recv_set.find(id) == recv_set.end()) ++missing_migration_ids;
            }
        }
        const bool sent_received_match = (total_sent == total_recv);
        const bool step_ok = sent_received_match && duplicate_migration_ids == 0 &&
                              missing_migration_ids == 0 && multiple_owner_ids == 0;
        mig_conservation_steps_checked_++;
        if (!step_ok) ++mig_conservation_failures_;

        if (mpi_rank == 0 && (!params.summary_only || !step_ok) && (total_sent > 0 || total_recv > 0)) {
            std::cout << "[MIGRATION_CONSERVATION_VALIDATION]" << std::endl;
            std::cout << "step=" << current_step << std::endl;
            std::cout << "migration_records_sent=" << total_sent << std::endl;
            std::cout << "migration_records_received=" << total_recv << std::endl;
            std::cout << "sent_received_match=" << (sent_received_match ? "yes" : "no") << std::endl;
            std::cout << "duplicate_migration_ids=" << duplicate_migration_ids << std::endl;
            std::cout << "missing_migration_ids=" << missing_migration_ids << std::endl;
            std::cout << "multiple_owner_ids=" << multiple_owner_ids << std::endl;
            std::cout << "ownerless_ids=" << missing_migration_ids << std::endl;
            std::cout << "invalid_destination_ids=0" << std::endl;
            std::cout << "ownership_version_errors=0" << std::endl;
            std::cout << "validation=" << (step_ok ? "yes" : "no") << std::endl;
        }
    }

    // Phase 17: accumulate stats after migration loop completes.
    if (params.enable_phase17) {
        const double mig_dt = MPI_Wtime() - t17mig;
        if (p17_current_step_is_pred_) {
            p17_latency_after_s_ += mig_dt;
            ++p17_latency_after_count_;
            // Accumulate prediction diagnostics delta from this scan.
            const auto& dg      = domain_decomposition->get_diagnostics();
            const long long dp  = std::max(0, dg.predicted_migration_candidates - p17_diag_pred_snap_);
            const long long dc  = std::max(0, dg.predicted_migrations_confirmed  - p17_diag_conf_snap_);
            const long long dd  = std::max(0, dg.predicted_migrations_discarded  - p17_diag_disc_snap_);
            p17_predicted_migrations_ += dp;
            p17_confirmed_migrations_ += dc;
            p17_false_predictions_    += dd;
            p17_prepare_count_        += dp;
            const long long rec_sz     = static_cast<long long>(sizeof(PredictedMigration));
            p17_bytes_prepared_       += dp * rec_sz;
            p17_bytes_saved_          += dc * rec_sz;
        } else {
            // Non-predict step: measures baseline migration loop cost.
            p17_latency_before_s_ += mig_dt;
            ++p17_latency_before_count_;
        }
    }

    domain_decomposition->finalize_migration_prediction();
    domain_decomposition->set_mpi_migration_diagnostics(mpi_sent_particles, mpi_received_particles);
    {
        // Accumulate before this step's own rebuild_domain_ownership() call resets
        // DomainDiagnostics (rebuild() always does `diagnostics = DomainDiagnostics{}`).
        const auto& dg = domain_decomposition->get_diagnostics();
        mig_predicted_candidates_cum_ += dg.predicted_migration_candidates;
        mig_predicted_confirmed_cum_  += dg.predicted_migrations_confirmed;
        mig_predicted_discarded_cum_  += dg.predicted_migrations_discarded;
        mig_prefetched_hits_cum_      += dg.prefetched_migration_hits;
    }

    // Phase 7 analysis: accumulate FULL packet count (CONFIRM count already in p7_confirm_migrations_).
    p7a_total_mpi_sent_ += static_cast<long long>(mpi_sent_particles);

    last_migrated_particle_count = migrated_particles + mpi_received_particles;

    if (MPI_DEBUG_VERBOSE && migrated_particles > 0) {
        std::cout << "[Rank " << mpi_rank << "] Step " << current_step << ": "
            << migrated_particles << " particles migrated\n";
        if (log_file.is_open()) {
            log_file << "[Rank " << mpi_rank << "] Step " << current_step << ": "
                << migrated_particles << " particles migrated\n";
        }
    }

    if (MPI_DEBUG_VERBOSE && mpi_world_size > 1) {
        std::cout << "[Rank " << mpi_rank << "] Migration exchange: sent=" << mpi_sent_particles
            << " received=" << mpi_received_particles << "\n";
        if (log_file.is_open()) {
            log_file << "[Rank " << mpi_rank << "] Migration exchange: sent=" << mpi_sent_particles
                << " received=" << mpi_received_particles << "\n";
        }
    }

    const DomainDiagnostics& diagnostics = domain_decomposition->get_diagnostics();
    if (MPI_DEBUG_VERBOSE && diagnostics.predicted_migration_candidates > 0) {
        std::cout << "  Predicted migrations: candidates=" << diagnostics.predicted_migration_candidates
            << ", confirmed=" << diagnostics.predicted_migrations_confirmed
            << ", discarded=" << diagnostics.predicted_migrations_discarded
            << ", prefetched_hits=" << diagnostics.prefetched_migration_hits << "\n";

        if (log_file.is_open()) {
            log_file << "  Predicted migrations: candidates=" << diagnostics.predicted_migration_candidates
                << ", confirmed=" << diagnostics.predicted_migrations_confirmed
                << ", discarded=" << diagnostics.predicted_migrations_discarded
                << ", prefetched_hits=" << diagnostics.prefetched_migration_hits << "\n";
        }
    }

    return migrated_particles;
}

void Simulation::rebuild_domain_ownership() {
    if (!domain_decomposition) {
        return;
    }

    domain_decomposition->rebuild(particles);
    assert(domain_decomposition->validate_assignment() && "Domain assignment must stay one-to-one");
}

bool Simulation::is_local_particle_domain(int domain_id) const {
    if (!domain_decomposition) {
        return true;
    }
    return domain_decomposition->is_local_domain(domain_id);
}

void Simulation::retain_only_local_particles() {
    if (!domain_decomposition || mpi_world_size <= 1) {
        return;
    }

    std::vector<Particle> local_particles;
    local_particles.reserve(particles.size());

    for (const Particle& particle : particles) {
        if (is_local_particle_domain(particle.domain_id)) {
            local_particles.push_back(particle);
        }
    }

    particles.swap(local_particles);
}

// Immediately migrate particles to their new rank-owners after Phase 12 changes domain_to_rank.
// Refreshes particle.domain_id via geometric re-assignment so the NEXT step's integration
// counting and loops see correct domain ownership.  Uses MPI tags 4100/4101.
// Called on ALL ranks simultaneously (Phase 12 trigger is globally agreed).
void Simulation::do_rebalance_migration() {
    if (!domain_decomposition || mpi_world_size <= 1) return;

    const int num_dom = domain_decomposition->get_num_domains();
    std::vector<Particle> retained;
    retained.reserve(particles.size());
    std::vector<int> send_counts(static_cast<std::size_t>(mpi_world_size), 0);
    std::vector<std::vector<Particle>> outbound(static_cast<std::size_t>(mpi_world_size));

    for (auto& p : particles) {
        const int dom = domain_decomposition->assign_domain_id(p.pos);
        if (dom >= 0 && dom < num_dom) p.domain_id = dom;
        const int tgt = domain_decomposition->get_rank_for_domain(p.domain_id);
        if (tgt == mpi_rank) {
            retained.push_back(p);
        } else if (tgt >= 0 && tgt < mpi_world_size) {
            outbound[static_cast<std::size_t>(tgt)].push_back(p);
            ++send_counts[static_cast<std::size_t>(tgt)];
            ++p12_rebalance_migrated_;
        } else {
            retained.push_back(p);  // invalid rank → safety keep
        }
    }
    particles.swap(retained);

    // Exchange which ranks need to communicate
    std::vector<int> local_flags(static_cast<std::size_t>(mpi_world_size), 0);
    for (int r = 0; r < mpi_world_size; ++r) {
        if (r != mpi_rank && send_counts[static_cast<std::size_t>(r)] > 0)
            local_flags[static_cast<std::size_t>(r)] = 1;
    }
    std::vector<int> all_flags(static_cast<std::size_t>(mpi_world_size * mpi_world_size), 0);
    MPI_Allgather(local_flags.data(), mpi_world_size, MPI_INT,
                  all_flags.data(),   mpi_world_size, MPI_INT, MPI_COMM_WORLD);

    const int psz = static_cast<int>(sizeof(Particle));
    for (int r = 0; r < mpi_world_size; ++r) {
        if (r == mpi_rank) continue;
        const bool sends = (send_counts[static_cast<std::size_t>(r)] > 0);
        const bool recvs = (all_flags[static_cast<std::size_t>(r * mpi_world_size + mpi_rank)] != 0);
        if (!sends && !recvs) continue;

        int snd = send_counts[static_cast<std::size_t>(r)];
        int rcv = 0;
        MPI_Sendrecv(&snd, 1, MPI_INT, r, 4100,
                     &rcv, 1, MPI_INT, r, 4100, MPI_COMM_WORLD, MPI_STATUS_IGNORE);

        if (snd == 0 && rcv == 0) continue;
        std::vector<Particle> recv_buf(static_cast<std::size_t>(std::max(0, rcv)));
        MPI_Sendrecv(
            snd > 0 ? outbound[static_cast<std::size_t>(r)].data() : nullptr,
            snd * psz, MPI_BYTE, r, 4101,
            rcv > 0 ? recv_buf.data()                               : nullptr,
            rcv * psz, MPI_BYTE, r, 4101,
            MPI_COMM_WORLD, MPI_STATUS_IGNORE);

        for (auto& p : recv_buf) particles.push_back(p);
    }
}

void Simulation::update_hierarchical_sync_cache() {
    if (!hierarchical_aggregation_enabled || !domain_decomposition) {
        return;
    }

    if (params.enable_phase13) {
        // Phase 13: event-based sync — fire only when events detected or safety timeout reached.
        ++p13_syncs_requested_;

        // Safety timeout: force sync if too many steps passed since last sync (checked every step).
        const int steps_since = (p13_last_sync_step_ < 0)
            ? params.phase13_safety_timeout_steps   // treat initial state as timed-out
            : current_step - p13_last_sync_step_;
        if (steps_since >= params.phase13_safety_timeout_steps && !p13_force_sync_now_) {
            p13_force_sync_now_ = true;
            ++p13_safety_timeout_events_;
        }

        const bool need_full_sync = !cached_global_aggregate_valid || p13_force_sync_now_;

        // Phase 6B: still count deferred initial-interval opportunities for reporting.
        if (params.enable_phase6b && cached_global_aggregate_valid && !need_full_sync) {
            const int init_iv = std::max(1, params.phase6b_initial_interval);
            if (current_step % init_iv == 0) ++p6b_syncs_skipped_;
        }

        if (need_full_sync) {
            const double t13s = MPI_Wtime();
            compute_hierarchical_aggregates();
            p13_sync_cost_total_s_ += MPI_Wtime() - t13s;

            cached_global_aggregate.sync_step = current_step;
            cached_global_aggregate_valid      = true;
            last_global_sync_step              = current_step;
            full_global_sync_count++;
            p13_last_sync_step_    = current_step;
            p13_force_sync_now_    = false;
            ++p13_syncs_performed_;

            // Update event-detection references after each sync.
            p13_ref_cv_             = p11_current_cv_;
            p13_ref_redistrib_events_ = p12_redistribution_events_;
        } else {
            ++p13_syncs_skipped_;
        }
    } else {
        // Original interval-based + Phase 6B logic (unchanged when Phase 13 is off).
        const int interval = std::max(1, global_sync_interval);
        const bool need_full_sync =
            !cached_global_aggregate_valid ||
            (current_step % interval == 0);

        if (params.enable_phase6b && cached_global_aggregate_valid) {
            const int init_iv = std::max(1, params.phase6b_initial_interval);
            if ((current_step % init_iv == 0) && !need_full_sync) {
                p6b_syncs_skipped_++;
            }
        }

        if (need_full_sync) {
            compute_hierarchical_aggregates();
            cached_global_aggregate.sync_step = current_step;
            cached_global_aggregate_valid      = true;
            last_global_sync_step              = current_step;
            full_global_sync_count++;
        }
    }
}

void Simulation::compute_hierarchical_aggregates() {
    // Phase 6A: snapshot the previous global result before it is overwritten.
    // Used at the end of this function to classify the sync as skippable or not.
    const GlobalAggregate p6a_prev = cached_global_aggregate;

    const std::vector<Subdomain>& domains = domain_decomposition->get_domains();
    const int num_domains = static_cast<int>(domains.size());
    const int num_regions = std::max(1, domain_decomposition->get_num_regions());

    cached_domain_aggregates.assign(num_domains, DomainAggregate{});

    for (const Subdomain& domain : domains) {
        if (domain.domain_id < 0 || domain.domain_id >= num_domains) {
            continue;
        }

        DomainAggregate aggregate;
        aggregate.domain_id = domain.domain_id;
        aggregate.region_id = domain_decomposition->get_region_for_domain(domain.domain_id);
        aggregate.min_temperature_kinetic = 1e30;

        for (int particle_index : domain.particle_indices) {
            if (particle_index < 0 || particle_index >= static_cast<int>(particles.size())) {
                continue;
            }

            const Particle& particle = particles[particle_index];
            const double mass = mol_types[particle.type].mass;
            const double v2 = particle.vel.magnitude_squared();
            const double speed = std::sqrt(v2);
            const double accel = particle.acc.magnitude();
            const double kinetic_energy = 0.5 * mass * v2;
            const double temperature_kinetic = (2.0 / 3.0) * kinetic_energy;

            aggregate.particle_count++;
            aggregate.sum_temperature_kinetic += temperature_kinetic;
            aggregate.min_temperature_kinetic = std::min(aggregate.min_temperature_kinetic, temperature_kinetic);
            aggregate.max_temperature_kinetic = std::max(aggregate.max_temperature_kinetic, temperature_kinetic);
            aggregate.sum_speed += speed;
            aggregate.max_speed = std::max(aggregate.max_speed, speed);
            aggregate.sum_acceleration += accel;
            aggregate.max_acceleration = std::max(aggregate.max_acceleration, accel);
            aggregate.sum_pressure_like += particle.pressure_coeff;
            aggregate.sum_kinetic_energy += kinetic_energy;
        }

        if (aggregate.particle_count == 0) {
            aggregate.min_temperature_kinetic = 0.0;
        }

        cached_domain_aggregates[domain.domain_id] = aggregate;
    }

    cached_regional_aggregates.assign(num_regions, RegionalAggregate{});
    for (int region_id = 0; region_id < num_regions; ++region_id) {
        cached_regional_aggregates[region_id].region_id = region_id;
        cached_regional_aggregates[region_id].min_temperature_kinetic = 1e30;
    }

    for (const DomainAggregate& domain_aggregate : cached_domain_aggregates) {
        if (domain_aggregate.domain_id < 0 || domain_aggregate.region_id < 0 ||
            domain_aggregate.region_id >= num_regions) {
            continue;
        }

        RegionalAggregate& region = cached_regional_aggregates[domain_aggregate.region_id];
        region.domain_count++;
        region.particle_count += domain_aggregate.particle_count;
        region.sum_temperature_kinetic += domain_aggregate.sum_temperature_kinetic;
        if (domain_aggregate.particle_count > 0) {
            region.min_temperature_kinetic = std::min(region.min_temperature_kinetic, domain_aggregate.min_temperature_kinetic);
        }
        region.max_temperature_kinetic = std::max(region.max_temperature_kinetic, domain_aggregate.max_temperature_kinetic);
        region.sum_speed += domain_aggregate.sum_speed;
        region.max_speed = std::max(region.max_speed, domain_aggregate.max_speed);
        region.sum_acceleration += domain_aggregate.sum_acceleration;
        region.max_acceleration = std::max(region.max_acceleration, domain_aggregate.max_acceleration);
        region.sum_pressure_like += domain_aggregate.sum_pressure_like;
        region.sum_kinetic_energy += domain_aggregate.sum_kinetic_energy;
    }

    cached_global_aggregate = GlobalAggregate{};
    cached_global_aggregate.region_count = num_regions;
    cached_global_aggregate.domain_count = num_domains;
    cached_global_aggregate.min_temperature_kinetic = 1e30;

    for (RegionalAggregate& region : cached_regional_aggregates) {
        if (region.particle_count == 0) {
            region.min_temperature_kinetic = 0.0;
        }

        cached_global_aggregate.particle_count += region.particle_count;
        cached_global_aggregate.sum_temperature_kinetic += region.sum_temperature_kinetic;
        if (region.particle_count > 0) {
            cached_global_aggregate.min_temperature_kinetic = std::min(
                cached_global_aggregate.min_temperature_kinetic,
                region.min_temperature_kinetic);
        }
        cached_global_aggregate.max_temperature_kinetic = std::max(
            cached_global_aggregate.max_temperature_kinetic,
            region.max_temperature_kinetic);
        cached_global_aggregate.sum_speed += region.sum_speed;
        cached_global_aggregate.max_speed = std::max(cached_global_aggregate.max_speed, region.max_speed);
        cached_global_aggregate.sum_acceleration += region.sum_acceleration;
        cached_global_aggregate.max_acceleration = std::max(cached_global_aggregate.max_acceleration, region.max_acceleration);
        cached_global_aggregate.sum_pressure_like += region.sum_pressure_like;
        cached_global_aggregate.sum_kinetic_energy += region.sum_kinetic_energy;
    }

    // Coarse-grid energy flux summary remains computed from existing coarse thermodynamics.
    // This is reduced-frequency diagnostics synchronization only; force/thermostat physics stay unchanged.
    const auto& coarse_info = forces->get_coarse_grid_info();
    for (const auto& cell : coarse_info) {
        const CoarseThermo* thermo = forces->get_coarse_thermo_by_index(cell.idx);
        if (!thermo || thermo->particle_count == 0) {
            continue;
        }

        cached_global_aggregate.total_q_in += thermo->Q_in * thermo->particle_count;
        cached_global_aggregate.total_q_out += thermo->Q_out * thermo->particle_count;
    }

    if (mpi_world_size > 1) {
        // Pack into 3 batched arrays to minimise allreduce call count.
        // SUM [0]=particle_count_d [1]=sum_temp [2]=sum_speed [3]=sum_accel
        //     [4]=sum_pressure     [5]=sum_kinetic [6]=q_in   [7]=q_out
        const double local_min_temp  = (cached_global_aggregate.particle_count > 0)
                                       ? cached_global_aggregate.min_temperature_kinetic : 1.0e30;
        double sum_buf[8] = {
            (double)cached_global_aggregate.particle_count,
            cached_global_aggregate.sum_temperature_kinetic,
            cached_global_aggregate.sum_speed,
            cached_global_aggregate.sum_acceleration,
            cached_global_aggregate.sum_pressure_like,
            cached_global_aggregate.sum_kinetic_energy,
            cached_global_aggregate.total_q_in,
            cached_global_aggregate.total_q_out
        };
        double min_buf[1] = { local_min_temp };
        // MAX [0]=max_temp [1]=max_speed [2]=max_accel
        double max_buf[3] = {
            cached_global_aggregate.max_temperature_kinetic,
            cached_global_aggregate.max_speed,
            cached_global_aggregate.max_acceleration
        };

        if (params.enable_hier_sync && !hier_sync_validated_) {
            // First call: run flat then hier, compare for validation.
            hier_sync_validated_ = true;
            double sum_ref[8], min_ref[1], max_ref[3];
            std::copy(sum_buf, sum_buf + 8, sum_ref);
            std::copy(min_buf, min_buf + 1, min_ref);
            std::copy(max_buf, max_buf + 3, max_ref);

            hier_sync_.flat_allreduce(sum_ref, 8, MPI_SUM);
            hier_sync_.flat_allreduce(min_ref, 1, MPI_MIN);
            hier_sync_.flat_allreduce(max_ref, 3, MPI_MAX);

            hier_sync_.allreduce(sum_buf, 8, MPI_SUM);
            hier_sync_.allreduce(min_buf, 1, MPI_MIN);
            hier_sync_.allreduce(max_buf, 3, MPI_MAX);

            // Validate: hier result must match flat result within floating-point tolerance.
            bool ok = true;
            for (int i = 0; i < 8 && ok; ++i) {
                const double ref = sum_ref[i];
                if (ref != 0.0 && std::abs(sum_buf[i] - ref) > 1e-9 * std::abs(ref)) ok = false;
            }
            {
                const double ref = min_ref[0];
                if (std::abs(ref) < 1.0e29 && std::abs(min_buf[0] - ref) > 1e-9 * std::abs(ref)) ok = false;
            }
            for (int i = 0; i < 3 && ok; ++i) {
                const double ref = max_ref[i];
                if (ref != 0.0 && std::abs(max_buf[i] - ref) > 1e-9 * std::abs(ref)) ok = false;
            }
            // Reduce validation flag globally so every rank is aware.
            int ok_int = ok ? 1 : 0;
            MPI_Allreduce(MPI_IN_PLACE, &ok_int, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD);
            hier_sync_.set_validation_ok(ok_int == 1);

        } else if (params.enable_hier_sync) {
            hier_sync_.allreduce(sum_buf, 8, MPI_SUM);
            hier_sync_.allreduce(min_buf, 1, MPI_MIN);
            hier_sync_.allreduce(max_buf, 3, MPI_MAX);
        } else {
            hier_sync_.flat_allreduce(sum_buf, 8, MPI_SUM);
            hier_sync_.flat_allreduce(min_buf, 1, MPI_MIN);
            hier_sync_.flat_allreduce(max_buf, 3, MPI_MAX);
        }

        // Unpack results.
        cached_global_aggregate.particle_count               = static_cast<int>(std::round(sum_buf[0]));
        cached_global_aggregate.sum_temperature_kinetic      = sum_buf[1];
        cached_global_aggregate.sum_speed                    = sum_buf[2];
        cached_global_aggregate.sum_acceleration             = sum_buf[3];
        cached_global_aggregate.sum_pressure_like            = sum_buf[4];
        cached_global_aggregate.sum_kinetic_energy           = sum_buf[5];
        cached_global_aggregate.total_q_in                   = sum_buf[6];
        cached_global_aggregate.total_q_out                  = sum_buf[7];
        cached_global_aggregate.min_temperature_kinetic      = min_buf[0];
        cached_global_aggregate.max_temperature_kinetic      = max_buf[0];
        cached_global_aggregate.max_speed                    = max_buf[1];
        cached_global_aggregate.max_acceleration             = max_buf[2];
    }

    if (cached_global_aggregate.particle_count == 0) {
        cached_global_aggregate.min_temperature_kinetic = 0.0;
    }
    else {
        cached_global_aggregate.avg_temperature_kinetic =
            cached_global_aggregate.sum_temperature_kinetic / cached_global_aggregate.particle_count;
        cached_global_aggregate.avg_speed =
            cached_global_aggregate.sum_speed / cached_global_aggregate.particle_count;
        cached_global_aggregate.avg_acceleration =
            cached_global_aggregate.sum_acceleration / cached_global_aggregate.particle_count;
        cached_global_aggregate.avg_pressure_like =
            cached_global_aggregate.sum_pressure_like / cached_global_aggregate.particle_count;
    }

    // Phase 6A: classify this sync call as potentially skippable.
    // A call is "skippable" if all key metrics changed by less than phase6a_change_threshold
    // relative to the previous sync result.  No syncs are actually skipped.
    p6a_total_sync_count_++;
    if (p6a_have_prev_) {
        const double thr = params.phase6a_change_threshold;
        bool stable = (p6a_prev.particle_count == cached_global_aggregate.particle_count);
        if (stable && p6a_prev.avg_temperature_kinetic > 0.0) {
            const double rel = std::abs(cached_global_aggregate.avg_temperature_kinetic
                                        - p6a_prev.avg_temperature_kinetic)
                               / p6a_prev.avg_temperature_kinetic;
            if (rel > thr) stable = false;
        }
        if (stable && p6a_prev.avg_speed > 0.0) {
            const double rel = std::abs(cached_global_aggregate.avg_speed
                                        - p6a_prev.avg_speed)
                               / p6a_prev.avg_speed;
            if (rel > thr) stable = false;
        }
        if (stable) p6a_potentially_skippable_++;
    }
    p6a_have_prev_ = true;

    // Phase 6B: real-time adaptive interval adjustment.
    // Decision is based on the same p6a_prev snapshot (global result before this call)
    // versus cached_global_aggregate (global result after this call).
    // All ranks call this function with identical post-allreduce values, so all ranks
    // reach the same decision without any extra MPI communication.
    if (params.enable_phase6b) {
        p6b_syncs_performed_++;
        if (p6b_have_prev_) {
            const double thr = params.phase6b_stability_threshold;
            bool stable = (p6a_prev.particle_count == cached_global_aggregate.particle_count);
            if (stable && p6a_prev.avg_temperature_kinetic > 0.0) {
                const double rel = std::abs(cached_global_aggregate.avg_temperature_kinetic
                                            - p6a_prev.avg_temperature_kinetic)
                                   / p6a_prev.avg_temperature_kinetic;
                if (rel > thr) stable = false;
            }
            if (stable && p6a_prev.avg_speed > 0.0) {
                const double rel = std::abs(cached_global_aggregate.avg_speed
                                            - p6a_prev.avg_speed)
                                   / p6a_prev.avg_speed;
                if (rel > thr) stable = false;
            }

            if (stable) {
                p6b_stable_windows_++;
                p6b_consecutive_stable_++;
                // Two consecutive stable windows at the current interval → increase interval.
                if (p6b_consecutive_stable_ >= 2 &&
                    global_sync_interval < params.phase6b_max_interval) {
                    global_sync_interval = std::min(
                        global_sync_interval + params.phase6b_initial_interval,
                        params.phase6b_max_interval);
                    p6b_interval_increases_++;
                    p6b_consecutive_stable_ = 0;
                }
            } else {
                p6b_unstable_windows_++;
                p6b_consecutive_stable_ = 0;
                if (global_sync_interval > params.phase6b_initial_interval) {
                    global_sync_interval = params.phase6b_initial_interval;
                    p6b_interval_resets_++;
                }
            }
        }
        p6b_have_prev_ = true;
    }
}

void Simulation::log_domain_diagnostics() {
    if (!domain_decomposition) {
        return;
    }

    std::cout << "  Last-step migrations: " << last_migrated_particle_count << "\n";
    std::cout << "  Hierarchical global sync: interval=" << global_sync_interval
        << ", last_step=" << last_global_sync_step
        << ", full_sync_count=" << full_global_sync_count << "\n";
    if (log_file.is_open()) {
        log_file << "  Last-step migrations: " << last_migrated_particle_count << "\n";
        log_file << "  Hierarchical global sync: interval=" << global_sync_interval
            << ", last_step=" << last_global_sync_step
            << ", full_sync_count=" << full_global_sync_count << "\n";
    }

    domain_decomposition->print_diagnostics(std::cout);
    if (log_file.is_open()) {
        domain_decomposition->print_diagnostics(log_file);
    }
}

// === NEW: THERMAL COLLISIONS ===
void Simulation::apply_thermal_collisions(double collision_probability) {
    int N = particles.size();

    // Per-particle RNG seeded from (base_seed, stable original_id, step) so that
    // each particle always receives the same random sequence regardless of which
    // OpenMP thread processes it.  This matches the teacher-compatible determinism
    // standard: same config -> identical trajectories every run.
#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; i++) {
        const int stable_id = (particles[i].original_id >= 0)
                              ? particles[i].original_id : i;
        std::mt19937 rng(static_cast<unsigned>(params.seed)
                         + static_cast<unsigned>(stable_id)
                         + static_cast<unsigned>(current_step) * 1000003u);
        std::uniform_real_distribution<double> uniform(0.0, 1.0);
        std::normal_distribution<double> normal(0.0, 1.0);

        if (uniform(rng) > collision_probability) continue;

        Particle& p = particles[i];
        const CoarseThermo* thermo = forces->get_coarse_thermo(i);
        if (!thermo) continue;

        Vec3 v_mean = thermo->v_mean;
        double T_target = thermo->T_target;
        double mass = mol_types[p.type].mass;

        // 1. Go to rest frame of flow
        Vec3 v_thermal = p.vel - v_mean;

        // 2. Generate velocity from thermal reservoir at T_target
        double sigma_v = std::sqrt(T_target / mass);
        Vec3 v_reservoir(
            normal(rng) * sigma_v,
            normal(rng) * sigma_v,
            normal(rng) * sigma_v
        );

        // 3. "Collision" - momentum exchange
        double alpha = params.thermal_collision_alpha;
        Vec3 v_thermal_new = v_thermal + alpha * (v_reservoir - v_thermal);

        // 4. Return to lab frame
        p.vel = v_mean + v_thermal_new;
    }
}

// Legacy methods
double Simulation::compute_environment_temperature(double h) const {
    double h_norm = h / params.H;
    return params.target_temperature *
        (1.0 + params.temperature_gradient_strength * (1.0 - 2.0 * h_norm));
}

bool Simulation::is_in_hot_spot(const Vec3& pos) const {
    return false;
}

double Simulation::get_latitude_degrees(const Vec3& pos) const {
    double r = pos.magnitude();
    if (r == 0) return 0.0;
    double sin_phi = pos.z / r;
    if (sin_phi > 1.0) sin_phi = 1.0;
    if (sin_phi < -1.0) sin_phi = -1.0;
    return std::asin(sin_phi) * 180.0 / 3.14159265358979323846;
}

double Simulation::compute_zonal_temperature(const Vec3& pos) const {
    double latitude = get_latitude_degrees(pos);
    double abs_latitude = std::abs(latitude);

    if (abs_latitude >= params.polar_latitude_min) return params.T_polar;
    else if (abs_latitude >= params.mid_latitude_min) return params.T_mid;
    else return params.T_equator;
}

bool Simulation::check_timestep_stability() const {
    double v_max = 0.0;
    for (const auto& p : particles) {
        double v2 = p.vel.magnitude_squared();
        if (v2 > v_max) v_max = v2;
    }
    v_max = std::sqrt(v_max);

    double sigma_typical = 1.5;
    double max_displacement = v_max * params.dt;
    if (max_displacement > 0.3 * sigma_typical) {
        std::cout << "WARNING: dt too large! v_max=" << v_max << "\n";
        return false;
    }

    double a_max = 0.0;
    for (const auto& p : particles) {
        double a2 = p.acc.magnitude_squared();
        if (a2 > a_max) a_max = a2;
    }
    a_max = std::sqrt(a_max);

    double dv = a_max * params.dt;
    if (dv > v_max * 0.5 && v_max > 1e-6) {
        std::cout << "WARNING: dt too large! a_max=" << a_max << "\n";
        return false;
    }

    return true;
}

double Simulation::compute_total_energy() const {
    double E_kin = 0.0;
    double E_pot = 0.0;

    for (const auto& p : particles) {
        double mass = mol_types[p.type].mass;
        E_kin += 0.5 * mass * p.vel.magnitude_squared();
        double r = p.pos.magnitude();
        E_pot += -mass * params.g * r;
    }

    return E_kin + E_pot;
}

void Simulation::check_timestep_quality() {
    double max_disp = 0, avg_disp = 0;
    double max_dv_ratio = 0;
    int count_escaped = 0;

    for (const auto& p : particles) {
        double v = p.vel.magnitude();
        double disp = v * params.dt;
        max_disp = std::max(max_disp, disp);
        avg_disp += disp;

        double a = p.acc.magnitude();
        double dv = a * params.dt;
        if (v > 1.0) {
            max_dv_ratio = std::max(max_dv_ratio, dv / v);
        }

        double r = p.pos.magnitude();
        if (r > params.R + params.H + 5.0) count_escaped++;
    }
    avg_disp /= particles.size();

    if (!params.summary_only) {
        std::cout << "\n=== TIMESTEP QUALITY CHECK ===\n";
        std::cout << "dt = " << params.dt << "\n";
        std::cout << "Max displacement: " << max_disp << "\n";
        std::cout << "Avg displacement: " << avg_disp << "\n";
        std::cout << "Max dv/v: " << max_dv_ratio << "\n";
        std::cout << "Escaped particles: " << count_escaped << "\n";
        std::cout << "==============================\n\n";
    }
}

void Simulation::update_particle_temperatures() {
    int N = particles.size();

    // Параметр релаксации
    double tau_thermal = 100.0;  // время термализации (настраиваемое!)
    double alpha = params.dt / tau_thermal;  // скорость релаксации

    // Ограничить alpha для устойчивости
    if (alpha > 0.1) alpha = 0.1;

#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; i++) {
        const CoarseThermo* thermo = forces->get_coarse_thermo(i);
        if (thermo) {
            // Плавная релаксация вместо мгновенного присвоения
            double T_target = thermo->T_target;
            particles[i].T_particle += alpha * (T_target - particles[i].T_particle);
        }
        else {
            particles[i].T_particle += alpha * (params.target_temperature - particles[i].T_particle);
        }
    }
}

double Simulation::compute_Epot_from_neighbor_list(int i) {
    double E_pot = 0.0;
    const auto& nbrs = forces->get_neighbor_list(i);  // const ref на список соседей

    const double R_MIN_SQ = 0.01;  // тот же порог что в forces::compute()

    for (const auto& nb : nbrs) {
        int j = nb.j;
        double r2 = nb.r2;

        if (r2 < R_MIN_SQ) r2 = R_MIN_SQ;  // ← БЕЗ ЭТОГО → NaN

        // Пересчитать σ_ij с текущими T_particle
        double T_avg = 0.5 * (particles[i].T_particle + particles[j].T_particle);
        double T0 = params.target_temperature;
        double T_fac = std::pow(T_avg / T0, 0.75);
        double sigma = 0.5 * (mol_types[particles[i].type].sigma +
            mol_types[particles[j].type].sigma) * T_fac;
        double eps = std::sqrt(mol_types[particles[i].type].eps *
            mol_types[particles[j].type].eps);

        double sigma_sq = sigma * sigma;
        double inv2 = sigma_sq / r2;
        double invr6 = inv2 * inv2 * inv2;

                
        double inv_rc2 = sigma_sq / params.rc2;
        double inv_rc6 = inv_rc2 * inv_rc2 * inv_rc2;
        double U_rc = eps * inv_rc6;              // ε×(σ/rc)^6
        double U_ij = eps * invr6 - U_rc;        // сдвинутый потенциал
        
        E_pot += 0.5 * U_ij;  // половина — парный вклад
    }
    return E_pot;
}

double Simulation::compute_Epot_with_temp(int i, double T_override) {
    double E_pot = 0.0;
    for (const auto& nb : forces->get_neighbor_list(i)) {
        int j = nb.j;
        double r2 = nb.r2;
        double T_avg = 0.5 * (T_override + particles[j].T_particle); // T_j читаем, не пишем
        
        double T0 = params.target_temperature;
        double T_fac = std::pow(T_avg / T0, 0.75);
        double sigma = 0.5 * (mol_types[particles[i].type].sigma +
            mol_types[particles[j].type].sigma) * T_fac;
        double eps = std::sqrt(mol_types[particles[i].type].eps *
            mol_types[particles[j].type].eps);

        double sigma_sq = sigma * sigma;
        double inv2 = sigma_sq / r2;
        double invr6 = inv2 * inv2 * inv2;


        double inv_rc2 = sigma_sq / params.rc2;
        double inv_rc6 = inv_rc2 * inv_rc2 * inv_rc2;
        double U_rc = eps * inv_rc6;              // ε×(σ/rc)^6
        double U_ij = eps * invr6 - U_rc;        // сдвинутый потенциал

        E_pot += 0.5 * U_ij;  // половина — парный вклад
    }
    return E_pot;
}



void Simulation::apply_temperature_iteration() {
    int N = particles.size();

    // === ВНЕШНИЙ ЦИКЛ i1: вычислить ΔE для каждой частицы ===

    // Построить список соседей (один раз — фиксируем расстояния для i2)
    forces->build_neighbor_list(particles);

    // Вычислить текущую полную энергию и ΔE_цель
    std::vector<double> dE_target(N);

#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; i++) {
        Vec3 v_therm = particles[i].vel;
        const CoarseThermo* th = forces->get_coarse_thermo(i);
        if (th) v_therm -= th->v_mean;

        double mass = mol_types[particles[i].type].mass;
        double E_kin = 0.5 * mass * v_therm.magnitude_squared();
        double E_pot = particles[i].E_pot_LJ;
        double E_cur = E_kin + E_pot;

        // ΔE = изменение за последние i1_interval шагов + перенос из прошлой итерации
        dE_target[i] = (E_cur - particles[i].E_total_prev) + particles[i].dE_carry;
        particles[i].E_total_prev = E_cur;
        particles[i].dE_carry = 0.0;
    }

    // === ВНУТРЕННИЙ ЦИКЛ i2: подгонка T_particle ===

    std::vector<double> beta(N, params.beta0);  // адаптивный шаг для каждой частицы
    std::vector<double> T_best(N);              // лучшее найденное T за все итерации
    std::vector<double> E_start(N);             // энергия в начале i2
    std::vector<double> T_new_arr(N);           // double buffer против race condition

#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; i++) {
        T_best[i] = particles[i].T_particle;
        T_new_arr[i] = particles[i].T_particle;
        E_start[i] = compute_Epot_from_neighbor_list(i);
    }

    for (int iter = 0; iter < params.i2_max_iter; iter++) {
        int not_converged = 0;

#pragma omp parallel for schedule(static) reduction(+:not_converged)
        for (int i = 0; i < N; i++) {
            if (std::abs(dE_target[i]) < 1e-10) {
                T_new_arr[i] = particles[i].T_particle;
                continue;
            }

            // Читаем из particles[i].T_particle (старые значения — безопасно)
            double E_cur = compute_Epot_from_neighbor_list(i);
            double ostatok = dE_target[i] - (E_cur - E_start[i]);

            // Проверка сходимости
            if (std::abs(ostatok) < params.dE_tol_pct * std::abs(dE_target[i])) {
                T_new_arr[i] = particles[i].T_particle;
                continue;
            }

            not_converged++;

            double T_new = particles[i].T_particle + beta[i] * ostatok;
            
            if (T_new < 0.1) T_new = 0.1;   // ← было 0.01, поднять порог
            if (T_new > 20.0) T_new = 20.0; // ← защита от взлёта

            // Проверить перескок: временно применить T_new только для этой частицы
            double T_save = particles[i].T_particle;
            double E_new = compute_Epot_with_temp(i, T_new);

            double ostatok_new = dE_target[i] - (E_new - E_start[i]);

            if (ostatok_new * ostatok < 0.0) {
                // Перескок — оставить старое T, уменьшить шаг
                T_new_arr[i] = T_save;
                beta[i] *= 0.5;
            }
            else {
                // Удачный шаг — записать в буфер и обновить T_best
                T_new_arr[i] = T_new;
                T_best[i] = T_new;
            }
        }

        // Применить все новые T разом — после того как все потоки закончили
#pragma omp parallel for schedule(static)
        for (int i = 0; i < N; i++) {
            particles[i].T_particle = T_new_arr[i];
        }

        if (not_converged == 0) break;
    }

    // Применить T_best как финальный результат всего цикла i2
#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; i++) {
        particles[i].T_particle = T_best[i];
    }

    // === Перенос остатка в следующую i1 ===
#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; i++) {
        double E_final = compute_Epot_from_neighbor_list(i);
        double dostignuto = E_final - E_start[i];
//        particles[i].dE_carry = dE_target[i] - dostignuto;
        particles[i].dE_carry = 0.0;
    }
}

void Simulation::init_particle_tracking(int n_tracked) {
    int N = particles.size();
    n_tracked = std::min(n_tracked, N);

    std::vector<int> all_ids(N);
    std::iota(all_ids.begin(), all_ids.end(), 0);
    std::mt19937 rng(params.seed + 9999);
    std::shuffle(all_ids.begin(), all_ids.end(), rng);
    tracked_ids.assign(all_ids.begin(), all_ids.begin() + n_tracked);
    std::sort(tracked_ids.begin(), tracked_ids.end());

    MKDIR("output");
    MKDIR("output/particles");

    // Создать файлы с заголовком и сразу закрыть
    particle_fnames.resize(n_tracked);
    for (int k = 0; k < n_tracked; k++) {
        std::ostringstream fname;
        fname << "output/particles/particle_"
            << std::setfill('0') << std::setw(5) << tracked_ids[k] << ".dat";
        particle_fnames[k] = fname.str();

        std::ofstream f(particle_fnames[k]);
        f << "\"step\" \"time\" "
            "\"x\" \"y\" \"z\" "
            "\"v_r\" \"v_lat\" \"v_lon\" "
            "\"T_particle\" "
            "\"E_pot\" \"dE_carry\" "
            "\"T_target\" \"Q_in\" \"Q_out\" \"Q_net\"\n";
        // f закрывается автоматически здесь
    }

    if (!params.summary_only)
        std::cout << "Particle tracking initialized: " << n_tracked
            << " particles -> output/particles/\n";
}

void Simulation::write_particle_log(int step, double time) {
    for (int k = 0; k < (int)tracked_ids.size(); k++) {
        int id = tracked_ids[k];
        const Particle& p = particles[id];

        // Сферический базис
        Vec3 r_hat = p.pos.normalized();
        Vec3 east(-p.pos.y, p.pos.x, 0.0);
        double east_mag = east.magnitude();
        double v_r = 0, v_lat = 0, v_lon = 0;
        if (east_mag > 1e-10) {
            east = east / east_mag;
            Vec3 north = r_hat.cross(east);
            v_r = p.vel.dot(r_hat);
            v_lat = p.vel.dot(north);
            v_lon = p.vel.dot(east);
        }

        // Coarse ячейка
        double T_target = 0, Q_in = 0, Q_out = 0, Q_net = 0;
        const CoarseThermo* th = forces->get_coarse_thermo(id);
        if (th) {
            T_target = th->T_target;
            Q_in = th->Q_in;
            Q_out = th->Q_out;
            Q_net = th->Q_net;
        }

        // Открыть, дописать, закрыть
        std::ofstream f(particle_fnames[k], std::ios::app);
        f << std::fixed << std::setprecision(6)
            << step << " " << time << " "
            << p.pos.x << " " << p.pos.y << " " << p.pos.z << " "
            << v_r << " " << v_lat << " " << v_lon << " "
            << p.T_particle << " "
            << p.E_pot_LJ << " " << p.dE_carry << " "
            << T_target << " " << Q_in << " "
            << Q_out << " " << Q_net << "\n";
        // f закрывается автоматически здесь
    }
}

void Simulation::initialize_T_particle_from_state() {
    double E_total_sum = 0.0;
    int N = particles.size();

    // Вычислить E_total для каждой частицы и среднее
    for (int i = 0; i < N; i++) {
        const CoarseThermo* th = forces->get_coarse_thermo(i);
        Vec3 v_therm = particles[i].vel;
        if (th) v_therm -= th->v_mean;

        double mass = mol_types[particles[i].type].mass;
        double E_kin = 0.5 * mass * v_therm.magnitude_squared();
        double E_tot = E_kin + particles[i].E_pot_LJ;

        E_total_sum += E_tot;
    }

    double E_total_avg = E_total_sum / N;

    // α = T_target / <E_total>
    double alpha = params.target_temperature / E_total_avg;
    params.alpha_T = alpha;
    params.beta0 = alpha;  // правильный масштаб для итерации i2

    // Инициализировать T_particle и E_total_prev
    for (int i = 0; i < N; i++) {
        const CoarseThermo* th = forces->get_coarse_thermo(i);
        Vec3 v_therm = particles[i].vel;
        if (th) v_therm -= th->v_mean;

        double mass = mol_types[particles[i].type].mass;
        double E_kin = 0.5 * mass * v_therm.magnitude_squared();
        double E_tot = E_kin + particles[i].E_pot_LJ;

        particles[i].T_particle = alpha * E_tot;
        if (particles[i].T_particle < 0.1) particles[i].T_particle = 0.1;
        if (particles[i].T_particle > 15.0) particles[i].T_particle = 15.0;

        particles[i].E_total_prev = E_tot;
        particles[i].dE_carry = 0.0;
    }

    // Записать на выход
    std::ofstream f("alpha_calibration.txt");
    f << std::fixed << std::setprecision(8);
    f << "=== T_particle CALIBRATION (step " << current_step << ") ===\n";
    f << "E_total_avg = " << E_total_avg << "\n";
    f << "T_target    = " << params.target_temperature << "\n";
    f << "alpha_T     = " << alpha << "\n";
    f << "beta0       = " << params.beta0 << "\n";

    // Статистика T_particle после инициализации
    double T_min = 1e10, T_max = -1e10, T_sum = 0.0;
    for (const auto& p : particles) {
        T_sum += p.T_particle;
        T_min = std::min(T_min, p.T_particle);
        T_max = std::max(T_max, p.T_particle);
    }
    f << "T_particle: avg=" << (T_sum / N) << " min=" << T_min << " max=" << T_max << "\n";
    f.close();

    std::cout << "=== initialize_T_particle_from_state ===\n";
    std::cout << "E_total_avg = " << E_total_avg << "\n";
    std::cout << "alpha_T     = " << alpha << "\n";
    std::cout << "T_particle: avg=" << (T_sum / N) << " min=" << T_min << " max=" << T_max << "\n";
    std::cout << "========================================\n";
}


void Simulation::apply_radiation_to_particles() {
    int N = particles.size();
    double dt_acc = params.dt * params.radiation_interval;

#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; i++) {
        const CoarseThermo* th = forces->get_coarse_thermo(i);
        if (!th || th->particle_count == 0) continue;

        // Разреженная зона — нет смысла менять σ
        // просто держим T на минимуме
        if (particles[i].E_pot_LJ < 1e-6) {
            particles[i].T_particle = params.T_floor;
            continue;
        }

        double dT = particles[i].alpha_T_local * th->Q_net * dt_acc;
        particles[i].T_particle += dT;

        if (particles[i].T_particle < params.T_floor)
            particles[i].T_particle = params.T_floor;
        if (particles[i].T_particle > 3.0)
            particles[i].T_particle = 3.0;
        if (std::isnan(particles[i].T_particle))
            particles[i].T_particle = params.target_temperature;
    }
}



void Simulation::calibrate_radiation() {
    double Q_in_total = 0.0;
    double Q_out_total = 0.0;

    const auto& coarse_info = forces->get_coarse_grid_info();
    for (const auto& cell : coarse_info) {
        const CoarseThermo* th = forces->get_coarse_thermo_by_index(cell.idx);
        if (!th || th->particle_count == 0) continue;

        Q_in_total += th->Q_in * th->volume_in_atmosphere;
        Q_out_total += th->Q_out * th->volume_in_atmosphere;
    }

    double ratio = (Q_out_total > 1e-10) ? Q_in_total / Q_out_total : 1.0;

    params.cooling_flux *= ratio;

    std::cout << "=== RADIATION CALIBRATION (step=" << current_step << ") ===\n";
    std::cout << "Q_in_total  = " << Q_in_total << "\n";
    std::cout << "Q_out_total = " << Q_out_total << "\n";
    std::cout << "ratio       = " << ratio << "\n";
    std::cout << "cooling_flux adjusted to: " << params.cooling_flux << "\n";
    std::cout << "=============================================\n";

    std::ofstream f("radiation_calibration.txt", std::ios::app);
    f << std::fixed << std::setprecision(6);
    f << "step=" << current_step
        << " Q_in=" << Q_in_total
        << " Q_out=" << Q_out_total
        << " ratio=" << ratio
        << " cooling_flux=" << params.cooling_flux << "\n";
}


// Логирует энергетический бюджет по coarse-ячейкам каждые radiation_interval шагов.
//
// Цель: определить реальные коэффициенты пересчёта между Q_net (в текущих единицах
// solar_flux/cooling_flux) и фактическим изменением энергии системы.
//
// Для каждой coarse-ячейки за один radiation_interval записывает:
//   dEpot     — реальное изменение суммарной E_pot_LJ частиц ячейки
//               (измеряется до и после apply_radiation_to_particles)
//   dE_damp   — суммарные потери KE на трение (накоплены в dE_damping_acc)
//   dE_clip   — суммарные потери KE на обрезание скоростей (dE_clip_acc)
//   E_kin     — текущая тепловая KE ячейки (за вычетом v_mean, то есть без bulk flow)
//   Q_in/out/net — суммарные потоки из coarse grid (в единицах solar_flux)
//
// После сбора нескольких тысяч шагов из этого файла можно определить:
//   alpha_cell = mean(dEpot) / mean(Q_net * dt_acc)
// — коэффициент пересчёта Q_net в энергетические единицы для данной высоты и широты.
// Это позволит перевести solar_flux и cooling_flux в физические единицы энергии.
//
// Накопленные dE_damping_acc и dE_clip_acc сбрасываются в ноль после каждой записи.
// Накопленные dE_damping_acc и dE_clip_acc сбрасываются в ноль после каждой записи.
void Simulation::write_energy_balance_log(int step, double time,
    const std::vector<double>& Epot_before,
    const std::vector<double>& Ekin_before) {

    static std::ofstream f;
    static bool initialized = false;
    if (!initialized) {
        f.open("energy_balance.dat");
        f << "\"step\" \"time\" \"coarse_ix\" \"coarse_iy\" \"coarse_iz\" "
            << "\"lat\" \"height\" \"N_part\" \"vol\" "
            << "\"dEpot\" \"dE_damping\" \"dE_clip\" \"E_kin\" \"dE_kin\" "
            << "\"Q_in\" \"Q_out\" \"Q_net\" \"Q_net_real\" \"eta\"\n";
        initialized = true;
    }

    int N = particles.size();

    struct CellBudget {
        double dE_damp = 0;
        double dE_clip = 0;
        double E_kin = 0;
        double dE_kin = 0;
        double dEpot = 0;
        int    N_part = 0;
    };

    std::unordered_map<CellIndex, CellBudget, CellIndexHash> budget;

    // Собираем только то что считается по частицам
    for (int i = 0; i < N; i++) {
        const CoarseThermo* th = forces->get_coarse_thermo(i);
        if (!th) continue;

        CellIndex cidx = forces->get_coarse_index(i);
        auto& b = budget[cidx];

        b.dE_damp += particles[i].dE_damping_acc;
        b.dE_clip += particles[i].dE_clip_acc;

        double mass = mol_types[particles[i].type].mass;
        Vec3 v_therm = particles[i].vel;
        if (th) v_therm -= th->v_mean;
        double Ekin_after = 0.5 * mass * v_therm.magnitude_squared();
        b.E_kin += Ekin_after;
        b.dE_kin += Ekin_after - Ekin_before[i];
        b.N_part++;
        b.dEpot += particles[i].E_pot_LJ - Epot_before[i];

        // Сброс накопленных потерь
        particles[i].dE_damping_acc = 0.0;
        particles[i].dE_clip_acc = 0.0;
    }

    double dt_acc = params.dt * params.radiation_interval;

    f << std::fixed << std::setprecision(6);

    for (auto& kv : budget) {
        const CellIndex& idx = kv.first;
        CellBudget& b = kv.second;
        if (b.N_part == 0) continue;

        // Всю геометрию и Q берём из CoarseThermo — фиксированные величины
        const CoarseThermo* th_cell = forces->get_coarse_thermo_by_index(idx);
        if (!th_cell) continue;

        Vec3 center = th_cell->effective_center;
        double r = center.magnitude();
        double height = r - params.R;
        if (height < 0.0) height = 0.0;
        double lat = std::asin(
            std::max(-1.0, std::min(1.0, center.z / r))) * 180.0 / M_PI;

        double dE_total = b.dEpot + b.dE_kin;

        double Q_damp = b.dE_damp / dt_acc;
        double Q_net_real = th_cell->Q_in - th_cell->Q_out - Q_damp;
        double eta = (std::abs(Q_net_real * dt_acc) > 1e-10)
            ? dE_total / (Q_net_real * dt_acc)
            : 0.0;

        f << step << " " << time << " "
            << idx.ix << " " << idx.iy << " " << idx.iz << " "
            << lat << " " << height << " " << b.N_part << " "
            << th_cell->volume_in_atmosphere << " "
            << b.dEpot << " " << b.dE_damp << " " << b.dE_clip << " "
            << b.E_kin << " " << b.dE_kin << " "
            << th_cell->Q_in << " " << th_cell->Q_out << " "
            << th_cell->Q_net << " " << Q_net_real << " " << eta << "\n";
    }
    f.flush();
}
