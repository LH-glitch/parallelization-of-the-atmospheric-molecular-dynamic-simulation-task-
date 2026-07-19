// ==================== forces.h (WITH COARSE THERMODYNAMICS) ====================
#ifndef FORCES_H
#define FORCES_H

#include "domain_decomposition.h"
#include "particle.h"
#include "params.h"
#include "grid.h"
#include <vector>
#include <memory>


struct NeighborEntry {
    int j;          // индекс соседа
    double r2;      // r² в момент построения списка
    Vec3 dr;        // вектор r_i - r_j
};


struct LJPair { Vec3 force; double U; };

class Forces {
public:
    Forces(Params& params, const std::vector<MoleculeType>& types);

    void compute(std::vector<Particle>& particles,
        const DomainDecomposition& domain_decomposition,
        int current_step);

    // Step 2 — Ghost force hook (preparation for distributed execution).
    // Computes LJ force contributions from ghost (halo) particles onto the real
    // particles listed in real_indices.
    //
    // Correctness rule: forces are accumulated ONLY onto real_indices entries.
    // ghost_data entries are read-only and are NEVER modified.
    //
    // On a single machine this is a documented no-op: Forces::compute() already
    // covers every real-real pair via the global uniform grid, so calling this
    // function alongside compute() would double-count interactions.
    //
    // In the distributed version (Step 4+):
    //   - Forces::compute() will cover only locally-owned particles.
    //   - This function will cover (real x ghost) cross-domain pairs.
    //   - ghost_data will be the Particle copies received via MPI halo exchange.
    //
    // ghost_data: produced by the staged ghost exchange path
    //             prepare_ghost_exchange() -> pack_outbound_ghosts() ->
    //             pack_predictive_outbound_ghosts() -> finalize_ghost_exchange().
    // real_indices: particle indices in particles[] that belong to the local domain.
    void compute_ghost_forces(std::vector<Particle>& particles,
        const std::vector<int>& real_indices,
        const std::vector<GhostParticle>& ghost_data,
        bool need_Epot);

    // === GRID MANAGEMENT ===
    void assign_particles_to_grid(const std::vector<Particle>& particles,
        double time, double Omega);

    // === COARSE GRID THERMODYNAMICS ===
    // Update mean flows and kinetic temperatures
    void update_coarse_thermodynamics(const std::vector<Particle>& particles) {
        grid->update_coarse_thermodynamics(particles, mol_types, params);
    }

    // Update target temperatures from solar heating
    void update_grid_temperatures(double time, double Omega);

    // Get coarse cell thermodynamics for particle

    const CoarseThermo* get_coarse_thermo(int particle_idx) const {
        return grid->get_coarse_thermo_rotating(particle_idx);  // ← было: get_coarse_thermo
    }

    // === STATISTICS ===
    void print_grid_stats() const;

    void set_num_threads(int n);

    // For output
    std::vector<Grid::CellInfo> get_grid_cell_info(
        const std::vector<Particle>& particles) const {
        return grid->get_all_cell_info(particles, mol_types);
    }

    // === COARSE GRID FOR VISUALIZATION ===
    void initialize_coarse_grid(int coarse_factor) {
        grid->initialize_coarse_grid(coarse_factor);
    }

    std::vector<Grid::CoarseCellInfo> get_coarse_grid_info() const {
        return grid->get_coarse_grid_info();
    }

    double get_coarse_cell_size() const {
        return params.rc * coarse_factor;
    }

    int coarse_factor = 5;

    const Grid* get_grid() const { return grid.get(); }

    void set_simulation_time(double time) { current_simulation_time = time; }

    void write_thermal_grid_log(const std::string& filename, double time) const {
        grid->write_coarse_thermal_grid(filename, time);
    }

    // Функция построения списка соседей (вызывается один раз перед циклом i2):
    void build_neighbor_list(const std::vector<Particle>& particles);

    const std::vector<NeighborEntry>& get_neighbor_list(int i) const {
        return neighbor_list[i];
    }

    const CoarseThermo* get_coarse_thermo_by_index(const CellIndex& idx) const {
        return grid->get_coarse_thermo_by_index(idx);
    }


    CellIndex get_coarse_index(int particle_idx) const {
        return grid->get_coarse_index_for_particle(particle_idx);
    }


    void compute_Epot_only(std::vector<Particle>& particles);

    // Speculative ghost force prediction support.
    // compute_ghost_forces_buffered() computes ghost LJ contributions into out_acc_buffer
    // without touching particles[i].acc, allowing pre-computation before real ghosts arrive.
    void compute_ghost_forces_buffered(
        const std::vector<Particle>& particles,
        const std::vector<int>& real_indices,
        const std::vector<GhostParticle>& ghost_data,
        std::vector<Vec3>& out_acc_buffer);

    // When set, compute() will use pre-computed speculative ghost contributions for
    // accepted domains instead of calling compute_ghost_forces().
    void set_speculative_ghost_override(std::vector<Vec3> spec_acc,
                                        std::vector<bool> domain_accepted);
    void clear_speculative_ghost_override();

private:
    const Params& params;
    const std::vector<MoleculeType>& mol_types;

    std::unique_ptr<Grid> grid;

    int num_threads;
    std::vector<std::vector<Vec3>> local_forces;
    std::vector<std::vector<double>> local_Epot;

    Vec3 compute_gravity(const Vec3& pos);
    Vec3 compute_repulsive_force(const Particle& p1, const Particle& p2,
        const Vec3& dr, double r2);
    LJPair compute_repulsive_pair(const Particle& p1, const Particle& p2,
        const Vec3& dr, double r2, bool);
    double compute_kinetic_energy(const std::vector<Particle>& particles) const;
    double compute_adaptive_gamma(double E_kin_avg) const;

    double current_simulation_time = 0.0;

    // Speculative ghost override state
    bool spec_override_active_ = false;
    std::vector<Vec3>  spec_ghost_acc_;
    std::vector<bool>  spec_domain_accepted_;

    std::vector<std::vector<NeighborEntry>> neighbor_list;  // [N]
};

#endif