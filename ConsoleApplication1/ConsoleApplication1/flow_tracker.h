#ifndef FLOW_TRACKER_H
#define FLOW_TRACKER_H

#include "vec3.h"
#include "particle.h"
#include "grid.h"
#include <vector>
#include <fstream>
#include <map>

class FlowTracker {
public:
    struct CellInfo {
        Vec3 initial_center_spherical;  // (r, θ, φ) в радианах
        std::vector<int> particle_ids;
        int sample_particle_id;
        std::string filename;           // путь к файлу (не держим открытым!)
    };

    FlowTracker();
    ~FlowTracker();

    void initialize(const std::vector<Particle>& particles, const Grid* grid, int max_cells = 100);
    void record_step(const std::vector<Particle>& particles, int step, double time);
    void finalize();  // закрыть все файлы

private:
    std::vector<CellInfo> tracked_cells;
    bool is_initialized = false;
    std::string output_dir = "output/trajectories/cells/";

    Vec3 convert_to_spherical(const Vec3& cartesian) const;
    std::string format_cell_filename(const Vec3& sph_pos, int sample_id) const;
    void create_output_directories();
    void write_cell_header(std::ofstream& file, const CellInfo& cell, int n_particles);
};

#endif