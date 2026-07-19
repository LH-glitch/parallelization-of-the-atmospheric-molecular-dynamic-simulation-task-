// ==================== io.h ====================
// ==================== io.h (WITH COARSE GRID) ====================
#ifndef IO_H
#define IO_H

#include "particle.h"
#include "params.h"
#include "grid.h"
#include <vector>
#include <string>

class IO {
public:
    IO(const Params& params, const std::vector<MoleculeType>& types);

    // Frame output
    void write_frame(const std::vector<Particle>& particles,
        int frame_number, double time);

    // Checkpoint output
    void write_checkpoint(const std::vector<Particle>& particles,
        int step, double time, const std::string& filename);

    // Restart from checkpoint
    bool read_checkpoint(std::vector<Particle>& particles,
        int& step, double& time, const std::string& filename);

    // Grid output methods (fine grid - original)
    void write_grid_structure(const std::vector<Grid::CellInfo>& cells);
    void write_grid_data(const std::vector<Grid::CellInfo>& cells,
        int frame_number, double time);

    // === COARSE GRID OUTPUT (for visualization) ===
    void write_coarse_grid_structure(const std::vector<Grid::CoarseCellInfo>& cells,
        double coarse_cell_size);
    void write_coarse_grid_data(const std::vector<Grid::CoarseCellInfo>& cells,
        int frame_number, double time);

    void write_frame_rotating(const std::vector<Particle>& particles,
        int frame_number, double time,
        double rotation_angle, double Omega);

private:
    const Params& params;
    const std::vector<MoleculeType>& mol_types;

    bool grid_structure_written = false;
    bool coarse_grid_structure_written = false;
};

#endif