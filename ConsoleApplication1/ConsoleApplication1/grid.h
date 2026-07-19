// ==================== grid.h (WITH COARSE THERMODYNAMICS) ====================
#ifndef GRID_H
#define GRID_H

#include "vec3.h"
#include "particle.h"
#include <vector>
#include <unordered_map>
#include <cmath>
#include <string>    
#include <fstream>   
#include <iomanip>
#include "params.h"

struct MoleculeType;

// 3D cell index
struct CellIndex {
    int ix, iy, iz;

    CellIndex() : ix(0), iy(0), iz(0) {}
    CellIndex(int x, int y, int z) : ix(x), iy(y), iz(z) {}

    bool operator==(const CellIndex& other) const {
        return ix == other.ix && iy == other.iy && iz == other.iz;
    }

    bool operator!=(const CellIndex& other) const {
        return ix != other.ix || iy != other.iy || iz != other.iz;
    }

    bool operator<(const CellIndex& other) const {
        if (ix != other.ix) return ix < other.ix;
        if (iy != other.iy) return iy < other.iy;
        return iz < other.iz;
    }
};

// Hash function for CellIndex
struct CellIndexHash {
    std::size_t operator()(const CellIndex& cell) const {
        std::size_t seed = 0;
        seed ^= std::hash<int>{}(cell.ix) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
        seed ^= std::hash<int>{}(cell.iy) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
        seed ^= std::hash<int>{}(cell.iz) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
        return seed;
    }
};

// Single grid cell (fine grid - for forces)
struct GridCell {
    std::vector<int> particle_indices;
    Vec3 center_pos;
    bool is_valid;

    GridCell() : is_valid(false) {
        particle_indices.reserve(20);
    }

    void clear_particles() {
        particle_indices.clear();
    }
};

// === NEW: Coarse cell thermodynamics ===

struct CoarseThermo {
    Vec3 v_mean;
    double T_kinetic_mean;    // только кинетика (E_kin)
    double T_particle_mean;   // ← НОВОЕ: полная энергия через alpha_T
    double T_target;
    int particle_count;
    double volume_in_atmosphere;
    double Q_in, Q_out, Q_net, dE_needed;
    Vec3 effective_center;

    double gamma_local;

    CoarseThermo()
        : v_mean(0, 0, 0), T_kinetic_mean(1.0), T_particle_mean(1.0),
        T_target(1.0), particle_count(0), volume_in_atmosphere(0),
        Q_in(0), Q_out(0), Q_net(0), dE_needed(0), effective_center(0, 0, 0),
        gamma_local(0) {
    }
};

class Grid {
public:
    Grid(double R, double H, double cell_size);

    // === PARTICLE MANAGEMENT ===
    void assign_particles(const std::vector<Particle>& particles,
        double time, double Omega);

    std::vector<int> get_neighbor_particles(int particle_idx) const;

    // === CELL ACCESS ===
    GridCell* get_cell(const CellIndex& idx);
    const GridCell* get_cell(const CellIndex& idx) const;
    CellIndex position_to_cell_index(const Vec3& pos) const;

    GridCell* get_particle_cell(int particle_idx);
    const GridCell* get_particle_cell(int particle_idx) const;

    // === COARSE GRID THERMODYNAMICS ===
    // Update mean flow velocities and kinetic temperatures in coarse cells
    void update_coarse_thermodynamics(const std::vector<Particle>& particles,
        const std::vector<MoleculeType>& mol_types, const Params& params);

    // Update target temperatures from solar heating (for coarse cells)
    void update_coarse_temperatures(double time, double Omega, const Params& params);

    // Get thermodynamics for particle's coarse cell
    const CoarseThermo* get_coarse_thermo(int particle_idx) const;

    // === STATISTICS ===
    int get_num_cells() const { return static_cast<int>(cell_map.size()); }
    int get_num_valid_cells() const { return num_valid_cells; }
    int get_max_particles_per_cell() const;
    double get_avg_particles_per_cell() const;

    // === ACCESS TO INTERNAL DATA ===
    const std::unordered_map<CellIndex, GridCell, CellIndexHash>& get_cell_map() const {
        return cell_map;
    }

    const std::vector<CellIndex>& get_valid_cell_indices() const {
        return valid_cell_indices;
    }

    // === OUTPUT ===
    struct CellInfo {
        CellIndex idx;
        Vec3 center_pos_rotating;
        int particle_count;
        double T_mean;
        double density;
    };

    std::vector<CellInfo> get_all_cell_info(
        const std::vector<Particle>& particles,
        const std::vector<MoleculeType>& mol_types) const;

    // === COARSE GRID FOR VISUALIZATION ===
    struct CoarseCellInfo {
        CellIndex idx;
        Vec3 center_pos;
        int particle_count;
        double T_mean;
        double density;
        int fine_cell_count;
    };

    void initialize_coarse_grid(int coarse_factor);
    std::vector<CoarseCellInfo> get_coarse_grid_info() const;
    int get_num_coarse_cells() const { return num_coarse_cells; }

    double get_coarse_cell_size() const {
        return coarse_cell_size;
    }
    
    const CoarseThermo* get_coarse_thermo_by_index(const CellIndex& idx) const {
        auto it = coarse_thermo_data.find(idx);
        return (it != coarse_thermo_data.end()) ? &(it->second) : nullptr;
    }

    void write_coarse_thermal_grid(const std::string& filename, double time) const;

    double compute_surface_temperature(double latitude_rad, double longitude_rad,
        double time, const Params& params) const;

    void compute_energy_balance_for_cell(
        CoarseThermo& thermo,
        const Params& params);

    // И публичный метод (для Forces::get_coarse_thermo):
    const CoarseThermo* get_coarse_thermo_rotating(int particle_idx) const;

    CellIndex get_coarse_index_for_particle(int particle_idx) const {
        if (particle_idx < 0 ||
            particle_idx >= (int)particle_to_coarse_thermal.size())
            return CellIndex(0, 0, 0);
        return particle_to_coarse_thermal[particle_idx];
    }

private:
    double R, H, cell_size;
    double R2, R_outer2;
    int num_valid_cells;

    double current_time = 0.0;  // для compute_energy_balance_for_cell

    // Fine grid (for forces)
    std::unordered_map<CellIndex, GridCell, CellIndexHash> cell_map;
    std::vector<CellIndex> particle_to_cell;
    std::vector<CellIndex> valid_cell_indices;

    // === COARSE GRID FOR THERMODYNAMICS ===
    int coarse_factor;
    double coarse_cell_size;
    int num_coarse_cells;
    std::vector<CellIndex> coarse_cell_indices;
    std::unordered_map<CellIndex, std::vector<CellIndex>, CellIndexHash> coarse_to_fine;

    // NEW: Thermodynamic data for coarse cells
    std::unordered_map<CellIndex, CoarseThermo, CellIndexHash> coarse_thermo_data;

    void initialize_grid_structure();
    bool is_in_atmosphere(const Vec3& pos) const;
    void get_neighbor_cell_indices(const CellIndex& center,
        std::vector<CellIndex>& neighbors) const;
    CellIndex fine_to_coarse_index(const CellIndex& fine_idx) const;

    std::vector<CellIndex> particle_to_coarse_thermal;  // планетная СО (rotating)
};

#endif