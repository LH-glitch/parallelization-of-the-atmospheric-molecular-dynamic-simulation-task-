#include "flow_tracker.h"
#include "globals.h"
#include <random>
#include <cmath>
#include <iostream>
#include <iomanip>
#include <sstream>

// Для создания каталогов
#ifdef _WIN32
#include <direct.h>
#define MKDIR(dir) _mkdir(dir)
#else
#include <sys/stat.h>
#include <sys/types.h>
#define MKDIR(dir) mkdir(dir, 0755)
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

FlowTracker::FlowTracker() {}

FlowTracker::~FlowTracker() {
    finalize();
}

Vec3 FlowTracker::convert_to_spherical(const Vec3& cartesian) const {
    double r = cartesian.magnitude();
    double theta = std::acos(cartesian.z / r);  // коширота [0, π]
    double phi = std::atan2(cartesian.y, cartesian.x);  // долгота [-π, π]
    return Vec3(r, theta, phi);
}

void FlowTracker::create_output_directories() {
    // Создать каталоги последовательно
    MKDIR("output");
    MKDIR("output/trajectories");
    MKDIR("output/trajectories/cells");

    if (!g_summary_only) std::cout << "Created output directories\n";
}

std::string FlowTracker::format_cell_filename(const Vec3& sph_pos, int sample_id) const {
    // sph_pos = (r, theta, phi)
    // Конвертируем в удобные единицы
    int r_idx = (int)(sph_pos.x * 10);  // r с точностью 0.1
    int theta_deg = (int)(sph_pos.y * 180.0 / M_PI);  // θ в градусах
    int phi_deg = (int)(sph_pos.z * 180.0 / M_PI);    // φ в градусах

    std::ostringstream oss;
    oss << output_dir
        << "r" << std::setfill('0') << std::setw(3) << r_idx
        << "_theta" << std::setfill('0') << std::setw(3) << theta_deg
        << "_phi" << std::setfill('0') << std::setw(4) << (phi_deg + 180)  // сдвиг чтобы был [0,360]
        << "_pID" << sample_id << ".dat";

    return oss.str();
}

void FlowTracker::write_cell_header(std::ofstream& file, const CellInfo& cell, int n_particles) {
    file << std::setprecision(6) << std::fixed;
 //   file << "# Cell trajectory file\n";
 //   file << "# Initial position (spherical): r=" << cell.initial_center_spherical.x
 //       << ", theta=" << (cell.initial_center_spherical.y * 180.0 / M_PI) << "°"
 //       << ", phi=" << (cell.initial_center_spherical.z * 180.0 / M_PI) << "°\n";
 //   file << "# Number of particles: " << n_particles << "\n";
 //  file << "# Tracked particle ID: " << cell.sample_particle_id << "\n";
 //   file << "#\n";
 //   file << "# Format: time | [all particles] | [tracked particle]\n";
    file << "\"time\" \"x\" \"y\" \"z\" \"vx\" \"vy\" \"vz\" \"r\" \"theta\" \"phi\" \"T\" ";
    file << "\"x*\" \"y*\" \"z*\" \"vx*\" \"vy*\" \"vz*\" \"r*\" \"theta*\" \"phi*\" \"T*\"\n";
 //   file << "#\n";
}

void FlowTracker::initialize(const std::vector<Particle>& particles, const Grid* grid, int max_cells) {
    if (!g_summary_only) std::cout << "\n=== INITIALIZING FLOW TRACKING ===\n";

    create_output_directories();

    auto all_cells = grid->get_valid_cell_indices();
    if (!g_summary_only) std::cout << "Total valid cells: " << all_cells.size() << "\n";

    int step_size = std::max(1, (int)all_cells.size() / max_cells);

    std::mt19937 rng(12345);

    tracked_cells.clear();
    tracked_cells.reserve(max_cells);

    int successful_inits = 0;

    for (size_t i = 0; i < all_cells.size(); i += step_size) {
        if (tracked_cells.size() >= max_cells) break;

        const CellIndex& cell_idx = all_cells[i];
        const GridCell* cell = grid->get_cell(cell_idx);

        if (!cell || cell->particle_indices.empty()) continue;

        CellInfo info;
        info.initial_center_spherical = convert_to_spherical(cell->center_pos);
        info.particle_ids = cell->particle_indices;

        // Выбрать случайную частицу для детального отслеживания
        std::uniform_int_distribution<int> dist(0, info.particle_ids.size() - 1);
        int rand_idx = dist(rng);
        info.sample_particle_id = info.particle_ids[rand_idx];

        // Сформировать имя файла (НЕ открываем!)
        info.filename = format_cell_filename(info.initial_center_spherical,
            info.sample_particle_id);

        // Создать файл и записать заголовок
        std::ofstream file(info.filename);
        if (!file.is_open()) {
            std::cerr << "ERROR: cannot create " << info.filename << "\n";
            continue;
        }

        write_cell_header(file, info, info.particle_ids.size());
        file.close();  // СРАЗУ закрываем!

        successful_inits++;
        tracked_cells.push_back(std::move(info));
    }

    if (!g_summary_only) {
        std::cout << "Initialized " << successful_inits << " trajectory files\n";
        std::cout << "Output directory: " << output_dir << "\n";
    }

    if (successful_inits == 0) {
        std::cerr << "ERROR: Could not create ANY trajectory files!\n";
        is_initialized = false;
    }
    else {
        is_initialized = true;
        if (!g_summary_only) std::cout << "Flow tracking initialized (batch write mode)\n";
    }

    if (!g_summary_only) std::cout << "===================================\n\n";
}

void FlowTracker::record_step(const std::vector<Particle>& particles,
    int step, double time) {
    if (!is_initialized) return;

    // Открываем файлы по очереди, дописываем, закрываем
    for (auto& cell : tracked_cells) {
        // Открыть файл в режиме append
        std::ofstream file(cell.filename, std::ios::app);
        if (!file.is_open()) {
            std::cerr << "Warning: cannot open " << cell.filename << " for append\n";
            continue;
        }

        // Проверить валидность частиц
        std::vector<int> valid_particles;
        for (int id : cell.particle_ids) {
            if (id >= 0 && id < particles.size()) {
                valid_particles.push_back(id);
            }
        }

        if (valid_particles.empty()) {
            file.close();
            continue;
        }

        // Начать строку с временем
        file << std::setprecision(6) << std::fixed << time;

        // Записать данные всех частиц ячейки
        for (int id : valid_particles) {
            const auto& p = particles[id];
            Vec3 sph = convert_to_spherical(p.pos);

            file << " " << p.pos.x << " " << p.pos.y << " " << p.pos.z
                << " " << p.vel.x << " " << p.vel.y << " " << p.vel.z
                << " " << sph.x << " " << sph.y << " " << sph.z
                << " " << p.T_particle;
        }

        // Записать данные выбранной частицы в конце
        if (cell.sample_particle_id >= 0 &&
            cell.sample_particle_id < particles.size()) {
            const auto& p = particles[cell.sample_particle_id];
            Vec3 sph = convert_to_spherical(p.pos);

            file << " " << p.pos.x << " " << p.pos.y << " " << p.pos.z
                << " " << p.vel.x << " " << p.vel.y << " " << p.vel.z
                << " " << sph.x << " " << sph.y << " " << sph.z
                << " " << p.T_particle;
        }

        file << "\n";
        file.close();  // Закрываем сразу после записи!
    }
}

void FlowTracker::finalize() {
    if (!is_initialized) return;

    if (!g_summary_only) {
        std::cout << "\n=== FINALIZING FLOW TRACKING ===\n";
        std::cout << "Tracked " << tracked_cells.size() << " cells\n";
        std::cout << "Files are already closed (batch mode)\n";
        std::cout << "=================================\n\n";
    }

    tracked_cells.clear();
    is_initialized = false;
}