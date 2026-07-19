// ==================== grid.cpp (WITH COARSE THERMODYNAMICS) ====================
#include "grid.h"
#include "params.h"
#include <cmath>
#include <algorithm>
#include <iostream>
#include <omp.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

Grid::Grid(double R, double H, double cell_size)
    : R(R), H(H), cell_size(cell_size), num_valid_cells(0),
    coarse_factor(1), coarse_cell_size(cell_size), num_coarse_cells(0) {

    if (cell_size <= 0) {
        throw std::invalid_argument("Grid cell_size must be positive");
    }

    R2 = R * R;
    double R_outer = R + H;
    R_outer2 = R_outer * R_outer;

    std::cout << "\n=== CREATING GRID STRUCTURE ===\n";
    std::cout << "Planet radius R = " << R << "\n";
    std::cout << "Atmosphere height H = " << H << "\n";
    std::cout << "Fine grid cell size = " << cell_size << "\n";

    initialize_grid_structure();

    std::cout << "Valid atmosphere cells: " << num_valid_cells << "\n";
    std::cout << "Memory for cells: ~" << (num_valid_cells * sizeof(GridCell) / 1024) << " KB\n";
    std::cout << "Grid co-rotates with planet\n";
    std::cout << "================================\n\n";
}

void Grid::initialize_grid_structure() {
    double R_outer = R + H;
    int n_cells = static_cast<int>(std::ceil(2.0 * R_outer / cell_size)) + 1;
    int half_n = n_cells / 2;

    std::cout << "Scanning " << n_cells << "^3 = " << (n_cells * n_cells * n_cells)
        << " potential cells...\n";

    for (int ix = -half_n; ix <= half_n; ++ix) {
        for (int iy = -half_n; iy <= half_n; ++iy) {
            for (int iz = -half_n; iz <= half_n; ++iz) {
                Vec3 center(
                    (ix + 0.5) * cell_size,
                    (iy + 0.5) * cell_size,
                    (iz + 0.5) * cell_size
                );

                double r = center.magnitude();
                double margin = cell_size * 0.5;

                if (r >= R - margin && r <= R_outer + margin) {
                    CellIndex idx(ix, iy, iz);
                    GridCell& cell = cell_map[idx];
                    cell.center_pos = center;
                    cell.is_valid = true;
                    cell.particle_indices.reserve(50);
                    valid_cell_indices.push_back(idx);
                    num_valid_cells++;
                }
            }
        }
    }

    cell_map.reserve(num_valid_cells * 1.2);
}

bool Grid::is_in_atmosphere(const Vec3& pos) const {
    double r2 = pos.magnitude_squared();
    return (r2 >= R2 * 0.95 && r2 <= R_outer2 * 1.05);
}

CellIndex Grid::position_to_cell_index(const Vec3& pos) const {
    int ix = static_cast<int>(std::floor(pos.x / cell_size));
    int iy = static_cast<int>(std::floor(pos.y / cell_size));
    int iz = static_cast<int>(std::floor(pos.z / cell_size));
    return CellIndex(ix, iy, iz);
}


void Grid::assign_particles(const std::vector<Particle>& particles,
    double time, double Omega) {
    int N = particles.size();

    if (particle_to_cell.size() != N)
        particle_to_cell.resize(N);

    if (particle_to_coarse_thermal.size() != N)   // ← ДОБАВИТЬ
        particle_to_coarse_thermal.resize(N);

    for (auto& pair : cell_map)
        pair.second.clear_particles();

    // Угол поворота планетной СО относительно инерциальной
    double angle = -Omega * time;          // минус: поворачиваем частицы "назад"
    double cos_a = std::cos(angle);
    double sin_a = std::sin(angle);

    for (int i = 0; i < N; ++i) {
        const Vec3& pos = particles[i].pos;  // инерциальная СО

        // --- FINE GRID (инерциальная СО) — для сил, без изменений ---
        CellIndex fine_idx = position_to_cell_index(pos);
        auto it = cell_map.find(fine_idx);
        if (it != cell_map.end()) {
            it->second.particle_indices.push_back(i);
        }
        else {
            GridCell& cell = cell_map[fine_idx];
            cell.center_pos = Vec3(
                (fine_idx.ix + 0.5) * cell_size,
                (fine_idx.iy + 0.5) * cell_size,
                (fine_idx.iz + 0.5) * cell_size);
            cell.is_valid = true;
            cell.particle_indices.push_back(i);
        }
        particle_to_cell[i] = fine_idx;

        // --- COARSE THERMAL GRID (планетная СО) — для нагрева ---
        // Поворачиваем позицию частицы в систему отсчёта планеты
        Vec3 pos_planet(
            pos.x * cos_a - pos.y * sin_a,
            pos.x * sin_a + pos.y * cos_a,
            pos.z                            // z не меняется (ось вращения = z)
        );
        CellIndex coarse_idx = fine_to_coarse_index(
            position_to_cell_index(pos_planet));
        particle_to_coarse_thermal[i] = coarse_idx;
    }
}

// === NEW: COARSE GRID THERMODYNAMICS ===


void Grid::update_coarse_thermodynamics(const std::vector<Particle>& particles,
    const std::vector<MoleculeType>& mol_types, const Params& params) {

    // Очистить счётчики (но НЕ удалять ячейки!)
    for (auto& kv : coarse_thermo_data) {
        CoarseThermo& th = kv.second;
        th.v_mean = Vec3(0, 0, 0);
        th.T_kinetic_mean = 0.0;
        th.T_particle_mean = 0.0;
        th.particle_count = 0;
    }

    // Разнести частицы по планетным коарс-ячейкам
    int N = (int)particles.size();
    for (int pid = 0; pid < N; ++pid) {
        if (pid >= (int)particle_to_coarse_thermal.size()) continue;
        const CellIndex& cidx = particle_to_coarse_thermal[pid];

        auto it = coarse_thermo_data.find(cidx);
        if (it == coarse_thermo_data.end()) continue;   // ячейка вне атмосферы

        CoarseThermo& th = it->second;
        const Particle& p = particles[pid];

        double mass = mol_types[p.type].mass;
        double v2 = p.vel.magnitude_squared();
        double T_kin = (2.0 / 3.0) * 0.5 * mass * v2;

        th.v_mean += p.vel;
        th.T_kinetic_mean += T_kin;
        th.T_particle_mean += p.T_particle;
        th.particle_count++;
    }

    // Усреднить
    for (auto& kv : coarse_thermo_data) {
        CoarseThermo& th = kv.second;
        if (th.particle_count > 0) {
            double inv = 1.0 / th.particle_count;
            th.v_mean *= inv;
            th.T_kinetic_mean *= inv;
            th.T_particle_mean *= inv;
        }
    }
}

void Grid::update_coarse_temperatures(double time, double Omega, const Params& params) {
    // === НОВАЯ МОДЕЛЬ ===
    current_time = time;
    for (const auto& idx : coarse_cell_indices) {
        auto it = coarse_thermo_data.find(idx);
        if (it != coarse_thermo_data.end()) {
            compute_energy_balance_for_cell(it->second, params);
        }
    }

}

const CoarseThermo* Grid::get_coarse_thermo(int particle_idx) const {
    if (particle_idx < 0 || particle_idx >= particle_to_cell.size()) {
        return nullptr;
    }

    const CellIndex& fine_idx = particle_to_cell[particle_idx];
    CellIndex coarse_idx = fine_to_coarse_index(fine_idx);

    auto it = coarse_thermo_data.find(coarse_idx);
    return (it != coarse_thermo_data.end()) ? &(it->second) : nullptr;
}

GridCell* Grid::get_particle_cell(int particle_idx) {
    if (particle_idx < 0 || particle_idx >= particle_to_cell.size()) {
        return nullptr;
    }
    const CellIndex& idx = particle_to_cell[particle_idx];
    auto it = cell_map.find(idx);
    return (it != cell_map.end()) ? &(it->second) : nullptr;
}

const GridCell* Grid::get_particle_cell(int particle_idx) const {
    if (particle_idx < 0 || particle_idx >= particle_to_cell.size()) {
        return nullptr;
    }
    const CellIndex& idx = particle_to_cell[particle_idx];
    auto it = cell_map.find(idx);
    return (it != cell_map.end()) ? &(it->second) : nullptr;
}

void Grid::get_neighbor_cell_indices(const CellIndex& center,
    std::vector<CellIndex>& neighbors) const {
    neighbors.clear();
    neighbors.reserve(27);

    for (int dx = -1; dx <= 1; ++dx) {
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dz = -1; dz <= 1; ++dz) {
                neighbors.emplace_back(center.ix + dx, center.iy + dy, center.iz + dz);
            }
        }
    }
}

std::vector<int> Grid::get_neighbor_particles(int particle_idx) const {
    std::vector<int> neighbors;

    if (particle_idx < 0 || particle_idx >= particle_to_cell.size()) {
        return neighbors;
    }

    const CellIndex& particle_cell = particle_to_cell[particle_idx];

    static thread_local std::vector<CellIndex> neighbor_cells;
    get_neighbor_cell_indices(particle_cell, neighbor_cells);

    for (const auto& cell_idx : neighbor_cells) {
        auto it = cell_map.find(cell_idx);
        if (it != cell_map.end()) {
            const GridCell& cell = it->second;
            neighbors.insert(neighbors.end(),
                cell.particle_indices.begin(),
                cell.particle_indices.end());
        }
    }

    return neighbors;
}

GridCell* Grid::get_cell(const CellIndex& idx) {
    auto it = cell_map.find(idx);
    return (it != cell_map.end()) ? &(it->second) : nullptr;
}

const GridCell* Grid::get_cell(const CellIndex& idx) const {
    auto it = cell_map.find(idx);
    return (it != cell_map.end()) ? &(it->second) : nullptr;
}

int Grid::get_max_particles_per_cell() const {
    int max_count = 0;
    for (const auto& pair : cell_map) {
        int count = pair.second.particle_indices.size();
        if (count > max_count) max_count = count;
    }
    return max_count;
}

double Grid::get_avg_particles_per_cell() const {
    if (cell_map.empty()) return 0.0;
    int total = 0, occupied = 0;
    for (const auto& pair : cell_map) {
        int count = pair.second.particle_indices.size();
        if (count > 0) {
            total += count;
            occupied++;
        }
    }
    return (occupied > 0) ? static_cast<double>(total) / occupied : 0.0;
}

std::vector<Grid::CellInfo> Grid::get_all_cell_info(
    const std::vector<Particle>& particles,
    const std::vector<MoleculeType>& mol_types) const {

    std::vector<CellInfo> result;
    result.reserve(valid_cell_indices.size());
    double cell_volume = cell_size * cell_size * cell_size;

    for (const auto& idx : valid_cell_indices) {
        auto it = cell_map.find(idx);
        if (it == cell_map.end()) continue;

        const GridCell& cell = it->second;

        CellInfo info;
        info.idx = idx;
        info.center_pos_rotating = cell.center_pos;
        info.particle_count = cell.particle_indices.size();
        info.T_mean = 1.0;
        info.density = info.particle_count / cell_volume;

        result.push_back(info);
    }

    return result;
}

CellIndex Grid::fine_to_coarse_index(const CellIndex& fine_idx) const {
    auto floor_div = [](int a, int b) -> int {
        return (a >= 0) ? (a / b) : ((a - b + 1) / b);
        };

    return CellIndex(
        floor_div(fine_idx.ix, coarse_factor),
        floor_div(fine_idx.iy, coarse_factor),
        floor_div(fine_idx.iz, coarse_factor)
    );
}

void Grid::initialize_coarse_grid(int factor) {
    coarse_factor = factor;
    coarse_cell_size = cell_size * factor;

    std::cout << "\n=== INITIALIZING COARSE GRID ===\n";
    std::cout << "Coarse factor: " << factor << "x\n";
    std::cout << "Coarse cell size: " << coarse_cell_size << "\n";

    coarse_to_fine.clear();

    for (const auto& fine_idx : valid_cell_indices) {
        CellIndex coarse_idx = fine_to_coarse_index(fine_idx);
        coarse_to_fine[coarse_idx].push_back(fine_idx);
    }

    coarse_cell_indices.clear();
    coarse_cell_indices.reserve(coarse_to_fine.size());

    for (const auto& pair : coarse_to_fine) {
        coarse_cell_indices.push_back(pair.first);
    }

    num_coarse_cells = coarse_cell_indices.size();

    // ✅ СОЗДАТЬ ЗАПИСИ ДЛЯ ВСЕХ ЯЧЕЕК!
    coarse_thermo_data.clear();
    double fine_volume = cell_size * cell_size * cell_size;

    for (const auto& idx : coarse_cell_indices) {
        CoarseThermo& thermo = coarse_thermo_data[idx];
        thermo.v_mean = Vec3(0, 0, 0);
        thermo.T_kinetic_mean = 1.0;
        thermo.T_target = 1.0;  // Будет обновлено в update_grid_temperatures
        thermo.particle_count = 0;

        // ✅ Вычислить объём в атмосфере
        auto it = coarse_to_fine.find(idx);
        if (it != coarse_to_fine.end()) {
            int num_fine_cells = it->second.size();
            thermo.volume_in_atmosphere = num_fine_cells * fine_volume;
            
            // ✅ ВЫЧИСЛИТЬ ЭФФЕКТИВНЫЙ ЦЕНТР
            Vec3 center_sum(0, 0, 0);
            for (const auto& fine_idx : it->second) {
                Vec3 fine_center(
                    (fine_idx.ix + 0.5) * cell_size,
                    (fine_idx.iy + 0.5) * cell_size,
                    (fine_idx.iz + 0.5) * cell_size
                );
                center_sum += fine_center;
            }
            thermo.effective_center = center_sum / num_fine_cells;
        }
        else {
            thermo.volume_in_atmosphere = 0.0;

            // Геометрический центр как fallback
            thermo.effective_center = Vec3(
                (idx.ix + 0.5) * coarse_cell_size,
                (idx.iy + 0.5) * coarse_cell_size,
                (idx.iz + 0.5) * coarse_cell_size
            );
        }
    }

    std::cout << "Fine cells: " << num_valid_cells << "\n";
    std::cout << "Coarse cells: " << num_coarse_cells << "\n";
    std::cout << "Reduction: " << (double)num_valid_cells / num_coarse_cells << "x\n";
    std::cout << "Coarse grid will be used for thermodynamics\n";
    std::cout << "================================\n\n";
}

std::vector<Grid::CoarseCellInfo> Grid::get_coarse_grid_info() const {
    std::vector<CoarseCellInfo> result;
    result.reserve(num_coarse_cells);

    double coarse_volume = coarse_cell_size * coarse_cell_size * coarse_cell_size;

    for (const auto& coarse_idx : coarse_cell_indices) {
        auto it = coarse_to_fine.find(coarse_idx);
        if (it == coarse_to_fine.end()) continue;

        const std::vector<CellIndex>& fine_cells = it->second;

        CoarseCellInfo info;
        info.idx = coarse_idx;
        info.fine_cell_count = fine_cells.size();
        info.center_pos = Vec3(
            (coarse_idx.ix + 0.5) * coarse_cell_size,
            (coarse_idx.iy + 0.5) * coarse_cell_size,
            (coarse_idx.iz + 0.5) * coarse_cell_size
        );

        double T_sum = 0.0;
        int particle_sum = 0;
        int valid_fine_cells = 0;

        for (const auto& fine_idx : fine_cells) {
            auto fine_it = cell_map.find(fine_idx);
            if (fine_it != cell_map.end()) {
                const GridCell& fine_cell = fine_it->second;
                particle_sum += fine_cell.particle_indices.size();
                valid_fine_cells++;
            }
        }

        // Get T_kinetic from thermo data
        auto thermo_it = coarse_thermo_data.find(coarse_idx);
        if (thermo_it != coarse_thermo_data.end()) {
            info.T_mean = thermo_it->second.T_kinetic_mean;
        }
        else {
            info.T_mean = 1.0;
        }

        info.particle_count = particle_sum;
        info.density = particle_sum / coarse_volume;

        result.push_back(info);
    }

    return result;
}

void Grid::write_coarse_thermal_grid(const std::string& filename, double time) const {
    std::ofstream file;

    // Если файл не существует - создать и записать заголовок
    bool file_exists = std::ifstream(filename).good();

    if (!file_exists) {
        file.open(filename);
                // ===== НОВЫЙ ЗАГОЛОВОК =====
        file << "\"time\" \"cell_num\" \"lon\" \"lat\" \"height\" "
            << "\"T_target\" \"T_kinetic\" \"N_part\" "
            << "\"vx\" \"vy\" \"vz\" "
            << "\"Q_in\" \"Q_out\" \"Q_net\" \"dE\"\n";
    }
    else {
        file.open(filename, std::ios::app);  // append mode
    }

    if (!file.is_open()) {
        std::cerr << "ERROR: Cannot open " << filename << "\n";
        return;
    }

    file << std::fixed << std::setprecision(6);

    int cell_number = 0;
    for (const auto& idx : coarse_cell_indices) {
        // Центр ячейки в декартовых координатах (вращающаяся система)
        Vec3 center_pos(
            (idx.ix + 0.5) * coarse_cell_size,
            (idx.iy + 0.5) * coarse_cell_size,
            (idx.iz + 0.5) * coarse_cell_size
        );

        double r = center_pos.magnitude();
        double height = r - R;

        // Сферические координаты
        double latitude = std::asin(center_pos.z / r) * 180.0 / M_PI;  // градусы
        double longitude = std::atan2(center_pos.y, center_pos.x) * 180.0 / M_PI;  // градусы

        // Получить термодинамику
        auto it = coarse_thermo_data.find(idx);

        if (it != coarse_thermo_data.end()) {
            const CoarseThermo& thermo = it->second;

            file << time << " "
                << cell_number << " "
                << longitude << " "
                << latitude << " "
                << height << " "
                << thermo.T_target << " "
                << thermo.T_kinetic_mean << " "
                << thermo.particle_count << " "
                << thermo.v_mean.x << " "
                << thermo.v_mean.y << " "
                << thermo.v_mean.z << " "
                << thermo.Q_in << " "      // ← НОВОЕ
                << thermo.Q_out << " "     // ← НОВОЕ
                << thermo.Q_net << " "     // ← НОВОЕ
                << thermo.dE_needed << "\n";  // ← НОВОЕ
        }
        else {
            // Ячейка без данных
            file << time << " "
                << cell_number << " "
                << longitude << " "
                << latitude << " "
                << height << " "
                << "0.0 0.0 0 0.0 0.0 0.0\n";
        }

        cell_number++;
    }

    file << "\n";  // пустая строка между временными снимками
    file.close();
}

double Grid::compute_surface_temperature(double latitude_rad, double longitude_rad,
    double time, const Params& params) const {
    // 1. Средняя температура по широте: T_mean = T_eq - ΔT * sin²(lat)
    double sin_lat = std::sin(latitude_rad);
    double T_mean = params.T_equator - params.T_pole_offset * sin_lat * sin_lat;

    // 2. Амплитуда суточного хода зависит от широты: ΔT_daily = ΔT_max * |cos(lat)|
    double cos_lat = std::cos(latitude_rad);
    double DT_daily = params.DT_daily_max * std::abs(cos_lat);

    // 3. Суточный цикл: cos(ω*t - φ)
    double omega = 2.0 * M_PI / params.daily_cycle_period;
    double phase = omega * time - longitude_rad;
    double daily_factor = std::cos(phase);

    // 4. Итоговая температура поверхности
    double T_surface = T_mean + DT_daily * daily_factor;

    // Защита от отрицательных температур
    if (T_surface < 0.1) T_surface = 0.1;

    return T_surface;
}


void Grid::compute_energy_balance_for_cell(
    CoarseThermo& thermo,
    const Params& params) {

    // Пустая ячейка — не считать баланс
    if (thermo.particle_count == 0) {
        thermo.Q_in = 0.0;
        thermo.Q_out = 0.0;
        thermo.Q_net = 0.0;
        return;
    }

    Vec3 center = thermo.effective_center;  // теперь в планетной СО
    double r = center.magnitude();
    if (r < 1e-6) return;

    double height = r - R;
    if (height < 0.0) height = 0.0;

    double h_norm = std::max(0.0, std::min(1.0, height / params.H));
    double latitude = std::asin(std::max(-1.0, std::min(1.0, center.z / r)));
    double longitude = std::atan2(center.y, center.x);  // планетная долгота!

    // ===== Q_in: солнечный нагрев =====
    double cos_lat = std::cos(latitude);

    // Солнце фиксировано в планетной СО при longitude_sun = 0
    // Никакого omega*t — он уже "внутри" планетной долготы
    //    double day_factor = std::max(0.0, std::cos(longitude));   // ← было: cos(omega*t - longitude)
    double day_factor;

    // Долговременная составляющая: среднее <max(0, cos(phase))> по полному циклу = 1/π
    double day_avg = 1.0 / M_PI;

    // Смешать: 50% мгновенное + 50% среднее (ночная сторона не обнуляется)
    double mixing = 0.5;

    if (!params.enable_rotation) {
        // До вращения: равномерно по долготе
        // <max(0, cos(lon))> по полному кругу = 1/π
        day_factor = 1.0 / M_PI;
    }
    else {
        // После вращения: суточный цикл
        double instantaneous = std::max(0.0, std::cos(longitude));
        day_factor = mixing * instantaneous + (1.0 - mixing) * day_avg;
    }

    double effective_day = day_factor;
    double solar_profile = std::exp(-height / params.H_absorption);

    double Q_in_solar = params.solar_flux
        * cos_lat * cos_lat
        * effective_day
        * solar_profile;

    double h_scale_surface = 2.0;  // характерная высота прогрева от поверхности
    double Q_surface = params.solar_flux * 0.5  // доля от solar_flux — подбирается
        * std::exp(-height / h_scale_surface);


	double Q_in = Q_in_solar + Q_surface;

    // ===== Q_out: охлаждение (без изменений) =====
    double emission_efficiency = params.emission_base
        + (1.0 - params.emission_base) * h_norm;

    double T_phys = thermo.T_particle_mean;
    if (T_phys < 0.1)  T_phys = 0.1;
    if (T_phys > 20.0 * params.target_temperature)
        T_phys = 20.0 * params.target_temperature;

    double Q_out = params.cooling_flux
        * emission_efficiency
        * (T_phys / params.target_temperature);

    // ===== Баланс =====
    thermo.Q_in = Q_in;
    thermo.Q_out = Q_out;
    thermo.Q_net = Q_in - Q_out;

    // gamma_local: только охлаждение через damping
// нужен новый параметр params.gamma_cooling_k
    if (thermo.Q_net >= 0.0) {
        thermo.gamma_local = 0.0;  // нагрев — трение не нужно
    }
    else {
        thermo.gamma_local = params.gamma_cooling_k * (-thermo.Q_net);
    }
}


const CoarseThermo* Grid::get_coarse_thermo_rotating(int particle_idx) const {
    if (particle_idx < 0 ||
        particle_idx >= (int)particle_to_coarse_thermal.size())
        return nullptr;

    const CellIndex& coarse_idx = particle_to_coarse_thermal[particle_idx];
    auto it = coarse_thermo_data.find(coarse_idx);
    return (it != coarse_thermo_data.end()) ? &(it->second) : nullptr;
}