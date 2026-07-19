// ==================== forces.cpp (WITH THERMAL GRID) ====================
// NOTE: C6993 is a code analysis warning indicating that static code analysis
// will ignore OpenMP parallelism and analyze as single-threaded code.
// This does NOT affect compilation or runtime parallelism.
// To suppress this warning for code analysis, you can use the following pragma:

#ifdef _MSC_VER
#pragma warning(disable: 6993)
#endif


#include "forces.h"
#include <cmath>
#include <iostream>
#include <algorithm>
#include <cassert>
#include <omp.h>

#define DEBUG_COMPARE_GLOBAL 0

namespace {
bool is_finite_vec3(const Vec3& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}
}

Forces::Forces(Params& params, const std::vector<MoleculeType>& types)
    : params(params), mol_types(types) {

    // Create small grid for quick calculation of the interactions (fixed structure, allocated once)
    grid = std::make_unique<Grid>(params.R, params.H, params.rc);

    num_threads = omp_get_max_threads();

    std::cout << "\n=== PARALLEL FORCES INITIALIZATION ===\n";
    std::cout << "OpenMP threads: " << num_threads << "\n";
    std::cout << "Grid cell size: " << params.rc << "\n";

    local_forces.resize(num_threads);
    for (int t = 0; t < num_threads; t++) {
        local_forces[t].resize(params.N, Vec3(0, 0, 0));
    }

    neighbor_list.resize(params.N);

    local_Epot.resize(num_threads);
    for (int t = 0; t < num_threads; t++) {
        local_Epot[t].resize(params.N, 0.0);
    }

    size_t memory_mb = (num_threads * params.N * sizeof(Vec3)) / (1024 * 1024);
    std::cout << "Local force arrays memory: " << memory_mb << " MB\n";
    std::cout << "======================================\n\n";
}

void Forces::set_num_threads(int n) {
    if (n > 0 && n <= omp_get_max_threads()) {
        num_threads = n;
        omp_set_num_threads(n);

        if ((int)local_forces.size() != n) {
            local_forces.resize(n);
            for (int t = 0; t < n; t++) {
                if (local_forces[t].size() != params.N) {
                    local_forces[t].resize(params.N, Vec3(0, 0, 0));
                }
            }
        }
        std::cout << "Using " << n << " OpenMP threads\n";
    }
}

void Forces::assign_particles_to_grid(const std::vector<Particle>& particles,
    double time, double Omega) {
    grid->assign_particles(particles, time, Omega);
}

void Forces::update_grid_temperatures(double time, double Omega) {
    grid->update_coarse_temperatures(time, Omega, params);
}

void Forces::print_grid_stats() const {
    std::cout << "  Grid cells: " << grid->get_num_valid_cells()
        << ", max particles/cell: " << grid->get_max_particles_per_cell()
        << ", avg: " << grid->get_avg_particles_per_cell() << "\n";
}

void Forces::compute(std::vector<Particle>& particles,
    const DomainDecomposition& domain_decomposition,
    int current_step) {
    int N = particles.size();

    bool need_Epot = (current_step % params.radiation_interval == 0);

#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; ++i) {
        particles[i].acc = Vec3(0, 0, 0);
        if (need_Epot) {
            particles[i].E_pot_LJ = 0.0;
        }
    }

    const std::vector<Subdomain>& domains = domain_decomposition.get_domains();

    // Domain-local pair interactions only.
    // Each OpenMP iteration owns one subdomain, so only the particles listed in
    // domain.particle_indices are mutated. Ghost particles are read-only copies.
#pragma omp parallel for schedule(static)
    for (int domain_index = 0; domain_index < static_cast<int>(domains.size()); ++domain_index) {
        const Subdomain& domain = domains[domain_index];
        const std::vector<int>& real_indices = domain.particle_indices;

        for (int local_i = 0; local_i < static_cast<int>(real_indices.size()); ++local_i) {
            const int i = real_indices[local_i];
            if (i < 0 || i >= N) {
                continue;
            }

            for (int local_j = local_i + 1; local_j < static_cast<int>(real_indices.size()); ++local_j) {
                const int j = real_indices[local_j];
                if (j < 0 || j >= N) {
                    continue;
                }

                Vec3 dr = particles[i].pos - particles[j].pos;
                const double r2 = dr.magnitude_squared();
                if (!std::isfinite(r2) || r2 <= 0.0 || r2 >= params.rc2) {
                    continue;
                }

                const LJPair pair = compute_repulsive_pair(particles[i], particles[j], dr, r2, need_Epot);
                if (!is_finite_vec3(pair.force) || (need_Epot && !std::isfinite(pair.U))) {
                    std::cerr << "Non-finite real-real force in domain " << domain.domain_id
                        << " for particles " << i << " and " << j << "\n";
                    assert(false && "Non-finite domain-local real-real interaction");
                }

                particles[i].acc += pair.force;
                particles[j].acc -= pair.force;
                if (need_Epot) {
                    particles[i].E_pot_LJ += 0.5 * pair.U;
                    particles[j].E_pot_LJ += 0.5 * pair.U;
                }
            }
        }

        // Ghost forces: use pre-computed speculative contribution if the prediction
        // error for this domain was below threshold; otherwise use real ghost data.
        if (spec_override_active_ &&
            domain_index < static_cast<int>(spec_domain_accepted_.size()) &&
            spec_domain_accepted_[domain_index]) {
            // Inject speculative ghost forces (avoids recompute with real ghost data).
            const int spec_N = static_cast<int>(spec_ghost_acc_.size());
            for (int i : real_indices) {
                if (i >= 0 && i < spec_N) {
                    particles[i].acc += spec_ghost_acc_[i];
                }
            }
        } else {
            compute_ghost_forces(particles, real_indices, domain.ghost_particles, need_Epot);
        }
    }

#if DEBUG_COMPARE_GLOBAL
    {
        std::vector<Vec3> reference_forces(N, Vec3(0, 0, 0));
        const auto& cell_map = grid->get_cell_map();
        std::vector<std::pair<CellIndex, const GridCell*>> active_cells;
        active_cells.reserve(cell_map.size());
        for (const auto& pair : cell_map) {
            if (!pair.second.particle_indices.empty()) {
                active_cells.push_back({ pair.first, &pair.second });
            }
        }

        for (const auto& active_cell : active_cells) {
            const CellIndex& center_idx = active_cell.first;
            const GridCell* cell = active_cell.second;
            const auto& cell_particles = cell->particle_indices;

            for (int dx = -1; dx <= 1; ++dx) {
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dz = -1; dz <= 1; ++dz) {
                        CellIndex neighbor_idx(center_idx.ix + dx, center_idx.iy + dy, center_idx.iz + dz);
                        auto it = cell_map.find(neighbor_idx);
                        if (it == cell_map.end()) {
                            continue;
                        }

                        for (int i : cell_particles) {
                            for (int j : it->second.particle_indices) {
                                if (j <= i) {
                                    continue;
                                }

                                Vec3 dr = particles[i].pos - particles[j].pos;
                                const double r2 = dr.magnitude_squared();
                                if (!std::isfinite(r2) || r2 <= 0.0 || r2 >= params.rc2) {
                                    continue;
                                }

                                const LJPair pair = compute_repulsive_pair(particles[i], particles[j], dr, r2, need_Epot);
                                reference_forces[i] += pair.force;
                                reference_forces[j] -= pair.force;
                            }
                        }
                    }
                }
            }
        }

        const int compare_count = std::min(5, N);
        for (int i = 0; i < compare_count; ++i) {
            const Vec3 delta = particles[i].acc - reference_forces[i];
            std::cout << "DEBUG_COMPARE_GLOBAL particle=" << i
                << " local_force=(" << particles[i].acc.x << "," << particles[i].acc.y << "," << particles[i].acc.z << ")"
                << " global_force=(" << reference_forces[i].x << "," << reference_forces[i].y << "," << reference_forces[i].z << ")"
                << " delta_norm=" << std::sqrt(delta.magnitude_squared()) << "\n";
        }
    }
#endif

    // PHASE 2: REDUCTION + gravity + damping
    double E_kin_avg = compute_kinetic_energy(particles);
//  double gamma = compute_adaptive_gamma(E_kin_avg);

#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; ++i) {
        Vec3 total_force = particles[i].acc;

        double r = particles[i].pos.magnitude();
        double d = r - params.R;
        if (d < params.rc) {
            double T = particles[i].T_particle;
            double T0 = params.target_temperature;
            double sigma = mol_types[particles[i].type].sigma
                * std::pow(T / T0, 0.75);
            double r_soft_wall = 0.5 * sigma;
            double F_wall;
            double U_wall = 0.0;
            double eps = mol_types[particles[i].type].eps;

            if (d < r_soft_wall) {
                double inv_soft = sigma / r_soft_wall;
                double inv6_soft = inv_soft * inv_soft * inv_soft
                    * inv_soft * inv_soft * inv_soft;
                F_wall = 6.0 * eps * inv6_soft / r_soft_wall;

                if (need_Epot) {
                    double inv_rc = sigma / params.rc;
                    double inv_rc6 = inv_rc * inv_rc * inv_rc
                        * inv_rc * inv_rc * inv_rc;
                    U_wall = eps * inv6_soft - eps * inv_rc6
                        + F_wall * (r_soft_wall - d);
                }
            }
            else {
                double inv = sigma / d;
                double inv6 = inv * inv * inv * inv * inv * inv;
                F_wall = 6.0 * eps * inv6 / d;

                if (need_Epot) {
                    double inv_rc = sigma / params.rc;
                    double inv_rc6 = inv_rc * inv_rc * inv_rc
                        * inv_rc * inv_rc * inv_rc;
                    U_wall = eps * inv6 - eps * inv_rc6;
                }
            }

            total_force += particles[i].pos.normalized() * F_wall;
            if (need_Epot) {
                particles[i].E_pot_LJ += U_wall;
            }
        }

        double mass = mol_types[particles[i].type].mass;
        particles[i].acc = total_force / mass;
        particles[i].acc += compute_gravity(particles[i].pos);

//      double gamma_safe = std::min(gamma, 0.5 * mass / params.dt);

        // Стало: берём gamma из ячейки + глобальный минимум
        const CoarseThermo* th = grid->get_coarse_thermo_rotating(i);
        double gamma_cell = (th ? th->gamma_local : 0.0);
        double gamma_eff = params.gamma_min + gamma_cell;
        double gamma_safe = std::min(gamma_eff, 0.5 * mass / params.dt);

        if (params.enable_rotation) {
            Vec3 omega_vec(0, 0, params.Omega);
            Vec3 v_rotation = omega_vec.cross(particles[i].pos);
            Vec3 v_relative = particles[i].vel - v_rotation;
            particles[i].acc -= v_relative * (gamma_safe / mass);

            double v_rel2_before = v_relative.magnitude_squared();
			Vec3 v_relative_after = v_relative * (1.0 - gamma_safe * params.dt / mass);
            double v_rel2_after = v_relative_after.magnitude_squared();
            double dE_damping = 0.5 * mass * (v_rel2_before - v_rel2_after);
			particles[i].dE_damping_acc += dE_damping;
        }
        else {
            particles[i].acc -= particles[i].vel * (gamma_safe / mass);

			double v2_before = particles[i].vel.magnitude_squared();
            Vec3 v_after = particles[i].vel * (1.0 - gamma_safe * params.dt / mass);
            double v2_after = v_after.magnitude_squared();
			double dE_damping = 0.5 * mass * (v2_before - v2_after);
			particles[i].dE_damping_acc += dE_damping;
        }
    }

    // Acceleration limiter
#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; ++i) {
        double a2 = particles[i].acc.magnitude_squared();
        const double a_max = 12000.0;

        if (!std::isfinite(a2)) {
            std::cerr << "Non-finite acceleration at particle " << i << "\n";
            assert(false && "Non-finite acceleration after domain-local force computation");
        }

        if (a2 > a_max * a_max) {
            particles[i].acc *= (a_max / std::sqrt(a2));
        }
    }
}

Vec3 Forces::compute_gravity(const Vec3& pos) {
    double r = pos.magnitude();
    if (r == 0) return Vec3(0, 0, 0);
    Vec3 r_norm = pos.normalized();
    return r_norm * (-params.g);
}

Vec3 Forces::compute_repulsive_force(const Particle& p1, const Particle& p2,
    const Vec3& dr, double r2) {

    const auto& type1 = mol_types[p1.type];
    const auto& type2 = mol_types[p2.type];

    // Use particle's own temperature
    double T1 = p1.T_particle;
    double T2 = p2.T_particle;
 //   double T1 = 1.0;
 //   double T2 = 1.0;
    double T_avg = 0.5 * (T1 + T2);  // average temperature between particles

    double T_floor = 0.3 * params.target_temperature;
    if (T_avg < T_floor) T_avg = T_floor;

    double T0 = params.target_temperature;
//  double T0 = 1.0;

    // Effective σ grows with temperature (thermal pressure)
    // σ_eff ~ T^0.75 - stronger temperature dependence
    double T_factor = std::pow(T_avg / T0, 0.75);

    double sigma1 = type1.sigma * T_factor;
    double sigma2 = type2.sigma * T_factor;

    // Combine σ (arithmetic mean)
    double sigma = 0.5 * (sigma1 + sigma2);

    // Combine ε (geometric mean)
    double eps = std::sqrt(type1.eps * type2.eps);

    // SOFT REPULSION: U = ε*(σ/r)^6
    // F = -dU/dr = 6*ε*(σ^6/r^7) = 6*ε/r^2 * (σ/r)^6

    double sigma_sq = sigma * sigma;
    double invr2 = sigma_sq / r2;     // (σ/r)^2
    double invr6 = invr2 * invr2 * invr2;  // (σ/r)^6

    // Scalar force magnitude
    double force_scalar = 6.0 * eps * invr2 * invr6;

    return dr * force_scalar;

    //////////////////////////////////////////////////////////////////////////////////
    /*
    const double sigma = 2.0;
    const double sigma2 = 4.0;
    const double k = 200.0;
    const double force_max = 100.0;

    if (r2 > sigma2) return Vec3(0, 0, 0);

    const double r2_min = 1.0;
    if (r2 < r2_min) r2 = r2_min;

    double overlap2 = sigma2 - r2;
    double force_scalar = k * overlap2;

    if (force_scalar > force_max) {
        force_scalar = force_max;
    }

    double r = std::sqrt(r2);
    return dr * (force_scalar / r);
    */
}

LJPair Forces::compute_repulsive_pair(const Particle& p1, const Particle& p2,
    const Vec3& dr, double r2, bool need_Epot) {

    const auto& type1 = mol_types[p1.type];
    const auto& type2 = mol_types[p2.type];

    // Use particle's own temperature
    double T1 = p1.T_particle;
    double T2 = p2.T_particle;
    //   double T1 = 1.0;
    //   double T2 = 1.0;
    double T_avg = 0.5 * (T1 + T2);  // average temperature between particles

    double T_floor = 0.3 * params.target_temperature;  
    if (T_avg < T_floor) T_avg = T_floor;              

    double T0 = params.target_temperature;
    //  double T0 = 1.0;

        // Effective σ grows with temperature (thermal pressure)
        // σ_eff ~ T^0.75 - stronger temperature dependence
    double T_factor = std::pow(T_avg / T0, 0.75);

    double sigma1 = type1.sigma * T_factor;
    double sigma2 = type2.sigma * T_factor;

    // Combine σ (arithmetic mean)
    double sigma = 0.5 * (sigma1 + sigma2);

    // Combine ε (geometric mean)
    double eps = std::sqrt(type1.eps * type2.eps);

    // SOFT REPULSION: U = ε*(σ/r)^6
    // F = -dU/dr = 6*ε*(σ^6/r^7) = 6*ε/r^2 * (σ/r)^6

    double sigma_sq = sigma * sigma;
    double invr2 = sigma_sq / r2;     // (σ/r)^2
    double invr6 = invr2 * invr2 * invr2;  // (σ/r)^6

    // Scalar force magnitude
    double r_soft = 0.5 * sigma;
    double r_soft_sq = r_soft * r_soft;

    double force_scalar;
    double U_ij = 0.0;

    if (r2 < r_soft_sq) {
        // r < r_soft: сила константная = F(r_soft)
        double invr2_soft = sigma_sq / r_soft_sq;
        double invr6_soft = invr2_soft * invr2_soft * invr2_soft;
        force_scalar = 6.0 * eps * invr2_soft * invr6_soft;

        if (need_Epot) {
            double r = std::sqrt(r2);
            double inv_rc2 = sigma_sq / params.rc2;
            double inv_rc6 = inv_rc2 * inv_rc2 * inv_rc2;
            double U_rc = eps * inv_rc6;
            U_ij = eps * invr6_soft - U_rc
                + force_scalar * (r_soft - r);
        }
    }
    else {
        double invr2 = sigma_sq / r2;
        double invr6 = invr2 * invr2 * invr2;
        force_scalar = 6.0 * eps * invr2 * invr6;

        if (need_Epot) {
            double inv_rc2 = sigma_sq / params.rc2;
            double inv_rc6 = inv_rc2 * inv_rc2 * inv_rc2;
            U_ij = eps * invr6 - eps * inv_rc6;
        }
    }

    return { dr * force_scalar, U_ij };
   
}

double Forces::compute_kinetic_energy(const std::vector<Particle>& particles) const {
    double E_kin_total = 0.0;

#pragma omp parallel for reduction(+:E_kin_total) schedule(static)
    for (int i = 0; i < (int)particles.size(); i++) {
        const auto& p = particles[i];
        double mass = mol_types[p.type].mass;
        double v2 = p.vel.magnitude_squared();
        E_kin_total += 0.5 * mass * v2;
    }

    return E_kin_total / particles.size();
}

double Forces::compute_adaptive_gamma(double E_kin_avg) const {
    double E_target = 1.5 * params.target_temperature;
    double ratio = E_kin_avg / E_target;

    double gamma = params.gamma_min +
        (params.gamma_max - params.gamma_min) *
        std::pow(ratio, params.damping_power);

    if (gamma < params.gamma_min) gamma = params.gamma_min;
    if (gamma > params.gamma_max) gamma = params.gamma_max;

    // Постепенное отключение
    if (params.damping_fadeout_time > 0) {
        double t = current_simulation_time;
        double t_fade = params.damping_fadeout_time;

        if (t < t_fade) {
            double fade_factor = 1.0 - (t / t_fade);
            gamma *= fade_factor;
        }
        else {
            gamma = 0.0;
        }
    }

    
    
    return gamma;
}

void Forces::build_neighbor_list(const std::vector<Particle>& particles) {
    int N = particles.size();
    double rc2 = params.rc * params.rc;

    neighbor_list.assign(N, {});

    const auto& cell_map = grid->get_cell_map();

#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; ++i) {
        // ← правильно: получаем ячейку частицы i
        CellIndex cell_idx = grid->position_to_cell_index(particles[i].pos);

        for (int dx = -1; dx <= 1; ++dx) {
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dz = -1; dz <= 1; ++dz) {
                    CellIndex nb(cell_idx.ix + dx, cell_idx.iy + dy, cell_idx.iz + dz);
                    auto it = cell_map.find(nb);
                    if (it == cell_map.end()) continue;

                    for (int j : it->second.particle_indices) {
                        if (j == i) continue;
                        Vec3 dr = particles[i].pos - particles[j].pos;
                        double r2 = dr.magnitude_squared();
                        if (r2 < params.rc2) {
                            neighbor_list[i].push_back({ j, r2, dr });
                        }
                    }
                }
            }
        }
    }
}

void Forces::compute_Epot_only(std::vector<Particle>&particles) {
    int N = particles.size();

    // Обнулить E_pot_LJ
#pragma omp parallel for schedule(static)
    for (int i = 0; i < N; ++i)
        particles[i].E_pot_LJ = 0.0;

    // Build active_cells with a deterministically sorted key order so that
    // schedule(static) assigns the same cells to the same thread every run.
    const auto& cell_map = grid->get_cell_map();
    std::vector<CellIndex> sorted_keys;
    sorted_keys.reserve(cell_map.size());
    for (const auto& kv : cell_map)
        if (!kv.second.particle_indices.empty())
            sorted_keys.push_back(kv.first);
    std::sort(sorted_keys.begin(), sorted_keys.end());  // requires CellIndex::operator<

    std::vector<std::pair<CellIndex, const GridCell*>> active_cells;
    active_cells.reserve(sorted_keys.size());
    for (const CellIndex& key : sorted_keys)
        active_cells.push_back({ key, &cell_map.at(key) });

    // Ensure thread-local Epot arrays are large enough and zeroed.
    for (int t = 0; t < num_threads; ++t) {
        if ((int)local_Epot[t].size() < N)
            local_Epot[t].assign(N, 0.0);
        else
            std::fill(local_Epot[t].begin(), local_Epot[t].begin() + N, 0.0);
    }

    // Static scheduling: thread k always processes the same chunk of cells,
    // so local_Epot[k][i] accumulates the same values across identical runs.
#pragma omp parallel for schedule(static) num_threads(num_threads)
    for (int c = 0; c < (int)active_cells.size(); ++c) {
        const int tid = omp_get_thread_num();
        const CellIndex& center_idx = active_cells[c].first;
        const auto& cell_particles = active_cells[c].second->particle_indices;

        for (int dx = -1; dx <= 1; ++dx)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dz = -1; dz <= 1; ++dz) {
                    CellIndex nb(center_idx.ix + dx, center_idx.iy + dy, center_idx.iz + dz);
                    auto it = cell_map.find(nb);
                    if (it == cell_map.end()) continue;

                    for (int i : cell_particles)
                        for (int j : it->second.particle_indices) {
                            if (j <= i) continue;
                            Vec3 dr = particles[i].pos - particles[j].pos;
                            double r2 = dr.magnitude_squared();
                            if (r2 >= params.rc2 || r2 <= 0) continue;

                            LJPair lj = compute_repulsive_pair(particles[i], particles[j],
                                dr, r2, true);
                            local_Epot[tid][i] += 0.5 * lj.U;
                            local_Epot[tid][j] += 0.5 * lj.U;
                        }
                }
    }

    // Merge thread-local arrays into particles in a deterministic order.
    for (int t = 0; t < num_threads; ++t) {
#pragma omp parallel for schedule(static)
        for (int i = 0; i < N; ++i)
            particles[i].E_pot_LJ += local_Epot[t][i];
    }

    // Wall LJ — тот же блок что в compute()
    for (int i = 0; i < N; ++i) {
        double r = particles[i].pos.magnitude();
        double d = r - params.R;
//        if (d < 0.1) d = 0.1;

        if (d < params.rc) {
            double T = particles[i].T_particle;
            double T0 = params.target_temperature;
            double sigma = mol_types[particles[i].type].sigma
                * std::pow(T / T0, 0.75);

            double inv = sigma / d;
            double inv6 = inv * inv * inv * inv * inv * inv;
            double inv_rc = sigma / params.rc;
            double inv_rc6 = inv_rc * inv_rc * inv_rc * inv_rc * inv_rc * inv_rc;

            // Сдвинутый потенциал
            double r_soft_wall = 0.5 * sigma;

            double F_wall;
            double U_wall = 0.0;
            double eps = mol_types[particles[i].type].eps;

            if (d < r_soft_wall) {
                // d < r_soft: сила константная = F(r_soft_wall)
                double inv_soft = sigma / r_soft_wall;
                double inv6_soft = inv_soft * inv_soft * inv_soft
                    * inv_soft * inv_soft * inv_soft;
                F_wall = 6.0 * eps * inv6_soft / r_soft_wall;


                double inv_rc = sigma / params.rc;
                double inv_rc6 = inv_rc * inv_rc * inv_rc
                        * inv_rc * inv_rc * inv_rc;
                U_wall = eps * inv6_soft - eps * inv_rc6
                   + F_wall * (r_soft_wall - d);
            }
            else {
                double inv = sigma / d;
                double inv6 = inv * inv * inv * inv * inv * inv;
                F_wall = 6.0 * eps * inv6 / d;

                double inv_rc = sigma / params.rc;
                double inv_rc6 = inv_rc * inv_rc * inv_rc
                        * inv_rc * inv_rc * inv_rc;
                U_wall = eps * inv6 - eps * inv_rc6;
            }

            particles[i].E_pot_LJ += U_wall;
        }
    }
}

// =============================================================================
// Step 2 — Ghost force hook
// =============================================================================
// This is a deliberately inert placeholder for the single-machine build.
// It documents the exact interface that the distributed version will use.
//
// Why it is a no-op here:
//   Forces::compute() already iterates ALL real particles via the global uniform
//   grid.  Every (real_i, real_j) pair—including cross-domain pairs—is handled
//   there.  Calling this function alongside compute() would double-count every
//   ghost interaction and corrupt the physics.
//
// What the distributed version will do here (Step 4+):
//   1. Forces::compute() covers only locally-owned particles (no global grid).
//   2. This function covers (owned_i, ghost_j) pairs where ghost_j was received
//      from a neighbour rank via MPI_Sendrecv halo exchange.
//   3. Force is accumulated ONLY onto owned particles (real_indices).
//      ghost_data is strictly read-only.
// =============================================================================
void Forces::compute_ghost_forces(
    std::vector<Particle>& particles,
    const std::vector<int>& real_indices,
    const std::vector<GhostParticle>& ghost_data,
    bool need_Epot)
{
    for (int i : real_indices) {
        if (i < 0 || i >= static_cast<int>(particles.size())) {
            continue;
        }

        for (const GhostParticle& ghost : ghost_data) {
            const Particle& ghost_particle = ghost.data;
            Vec3 dr = particles[i].pos - ghost_particle.pos;
            const double r2 = dr.magnitude_squared();
            if (!std::isfinite(r2) || r2 <= 0.0 || r2 >= params.rc2) {
                continue;
            }

            const LJPair pair = compute_repulsive_pair(particles[i], ghost_particle, dr, r2, need_Epot);
            if (!is_finite_vec3(pair.force) || (need_Epot && !std::isfinite(pair.U))) {
                std::cerr << "Non-finite real-ghost force for particle " << i
                    << " from ghost source particle " << ghost.source_particle_idx
                    << " in domain " << ghost.source_domain_id << "\n";
                assert(false && "Non-finite domain-local real-ghost interaction");
            }

            particles[i].acc += pair.force;
            if (need_Epot) {
                particles[i].E_pot_LJ += 0.5 * pair.U;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// compute_ghost_forces_buffered
// Same LJ calculation as compute_ghost_forces() but accumulates results into
// out_acc_buffer[i] instead of particles[i].acc so it can be called before
// real ghost data arrives (speculative pre-computation).
// ---------------------------------------------------------------------------
void Forces::compute_ghost_forces_buffered(
    const std::vector<Particle>& particles,
    const std::vector<int>& real_indices,
    const std::vector<GhostParticle>& ghost_data,
    std::vector<Vec3>& out_acc_buffer)
{
    const int N = static_cast<int>(particles.size());
    for (int i : real_indices) {
        if (i < 0 || i >= N) continue;
        for (const GhostParticle& ghost : ghost_data) {
            const Particle& gp = ghost.data;
            Vec3 dr = particles[i].pos - gp.pos;
            const double r2 = dr.magnitude_squared();
            if (!std::isfinite(r2) || r2 <= 0.0 || r2 >= params.rc2) continue;

            const LJPair pair = compute_repulsive_pair(particles[i], gp, dr, r2, false);
            if (!is_finite_vec3(pair.force)) continue;
            out_acc_buffer[i] += pair.force;
        }
    }
}

void Forces::set_speculative_ghost_override(std::vector<Vec3> spec_acc,
                                             std::vector<bool> domain_accepted) {
    spec_ghost_acc_     = std::move(spec_acc);
    spec_domain_accepted_ = std::move(domain_accepted);
    spec_override_active_ = true;
}

void Forces::clear_speculative_ghost_override() {
    spec_override_active_ = false;
    spec_ghost_acc_.clear();
    spec_domain_accepted_.clear();
}
