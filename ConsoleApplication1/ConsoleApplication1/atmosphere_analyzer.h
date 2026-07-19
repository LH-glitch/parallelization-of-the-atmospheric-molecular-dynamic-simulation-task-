#ifndef ATMOSPHERE_ANALYZER_H
#define ATMOSPHERE_ANALYZER_H

#include "vec3.h"
#include "particle.h"
#include "grid.h"
#include "params.h"
#include <vector>
#include <fstream>
#include <string>
#include <map>
#include <array>

class AtmosphereAnalyzer {
public:
    AtmosphereAnalyzer(const Params& params);
    ~AtmosphereAnalyzer();

    void initialize();
    void analyze_and_write_step(const std::vector<Particle>& particles,
        const std::vector<MoleculeType>& mol_types,
        const Grid* grid, int step, double time);
    void finalize();

private:
    const Params& params;

    // === ПАРАМЕТРЫ СФЕРИЧЕСКОЙ СЕТКИ (для анализа циркуляции) ===
    int n_lat_bins;        // широта φ для streamfunction
    int n_height_bins;     // высота z (радиус r)
    int n_latitude_bins;   // для старых профилей (НЕ _old!)
    int n_longitude_bins;
    double lat_min, lat_max;
    double height_max;
    double height_actual;

    // Открытые файлы для записи
    std::map<std::string, std::ofstream> profile_files;
    std::ofstream global_file;
    std::ofstream streamfunction_file;

    // === СЕКТОРЫ: 4×4×2 = 32 сектора ===
    enum LatBand {
        LAT_SOUTH_FAR = 0,   // -90° до -45°
        LAT_SOUTH_NEAR,      // -45° до 0°
        LAT_NORTH_NEAR,      // 0° до 45°
        LAT_NORTH_FAR,       // 45° до 90°
        NUM_LAT_BANDS = 4
    };

    enum LonSector {
        LON_WEST_FAR = 0,    // -180° до -90°
        LON_WEST_NEAR,       // -90° до 0°
        LON_EAST_NEAR,       // 0° до 90°
        LON_EAST_FAR,        // 90° до 180°
        NUM_LON_SECTORS = 4
    };

    enum HeightLayer {
        LAYER_LOWER = 0,     // h < H/2
        LAYER_UPPER,         // h >= H/2
        NUM_LAYERS = 2
    };

    static const int NUM_SECTORS = NUM_LAT_BANDS * NUM_LON_SECTORS * NUM_LAYERS; // 32

    struct SectorID {
        LatBand lat;
        LonSector lon;
        HeightLayer layer;

        bool operator<(const SectorID& other) const {
            if (lat != other.lat) return lat < other.lat;
            if (lon != other.lon) return lon < other.lon;
            return layer < other.layer;
        }
    };

    std::map<SectorID, std::ofstream> sector_files;

    std::string profiles_dir = "output/profiles/";
    std::string global_dir = "output/global/";
    std::string sectors_dir = "output/sectors/";

    // === НОВЫЕ СТРУКТУРЫ ДЛЯ АНАЛИЗА ЦИРКУЛЯЦИИ ===
    struct SphericalGridCell {
        double lat;
        double lon;
        double height;
        double v_meridional;
        double v_vertical;
        double v_zonal;
        double density;
        double temperature;
        int count;

        // Конструктор - инициализация нулями
        SphericalGridCell()
            : lat(0), lon(0), height(0),
            v_meridional(0), v_vertical(0), v_zonal(0),
            density(0), temperature(0), count(0) {
        }
    };

    struct StreamfunctionData {
        std::vector<std::vector<double>> psi;  // [lat][height]
        std::vector<double> lat_bins;          // широты (радианы)
        std::vector<double> height_bins;       // высоты (метры)
        double psi_max;
        double psi_min;
    };

    // Вспомогательные структуры (временные, не хранятся)
    struct HeightProfile {
        std::vector<double> height_bins;
        std::vector<double> temperature;
        std::vector<double> density;
        std::vector<double> v_radial;
        std::vector<double> v_tangential;
        std::vector<double> v_meridional;
        std::vector<int> particle_count;
    };

    struct LatitudeProfile {
        std::vector<double> latitude_bins;
        std::vector<double> temperature;
        std::vector<double> density;
        std::vector<double> v_zonal;
        std::vector<double> v_meridional;
        std::vector<int> particle_count;
    };

    struct LongitudeProfile {
        std::vector<double> longitude_bins;
        std::vector<double> temperature;
        std::vector<double> v_zonal;
        std::vector<int> particle_count;
    };

    struct GlobalStats {
        double total_kinetic_energy;
        double total_potential_energy;
        double angular_momentum_z;
        double temperature_min, temperature_max, temperature_avg;
        double velocity_max, velocity_avg;
        int total_particles;
    };

    // === Статистика по секторам ===
    struct SectorStats {
        double temperature;
        double density;
        double v_radial;
        double v_meridional;
        double v_zonal;
        int particle_count;
    };

    void create_output_directories();
    void open_profile_files();
    void write_profile_headers();
    void write_global_header();
    void write_sector_headers();
    void write_streamfunction_header();

    Vec3 convert_to_spherical(const Vec3& cartesian) const;
    double get_latitude_degrees(const Vec3& pos) const;
    double get_longitude_degrees(const Vec3& pos) const;

    // === Функции для секторов ===
    SectorID get_sector(const Vec3& pos) const;
    std::string get_sector_name(const SectorID& s) const;
    std::string get_lat_name(LatBand lat) const;
    std::string get_lon_name(LonSector lon) const;
    std::string get_layer_name(HeightLayer layer) const;

    // === НОВЫЕ МЕТОДЫ ДЛЯ АНАЛИЗА С COARSE GRID ===
    std::vector<std::vector<SphericalGridCell>>
        compute_spherical_grid_from_coarse(const Grid* grid);

    // === ПРЯМОЕ ЗАПОЛНЕНИЕ ИЗ ЧАСТИЦ (новый метод) ===
    std::vector<std::vector<std::vector<SphericalGridCell>>>
        compute_spherical_grid_direct(const std::vector<Particle>& particles);

    std::vector<std::vector<SphericalGridCell>>
        zonal_average(const std::vector<std::vector<std::vector<SphericalGridCell>>>& grid_3d);

    void write_3d_profiles(double time,
        const std::vector<std::vector<std::vector<SphericalGridCell>>>& grid);

    StreamfunctionData compute_streamfunction(
        const std::vector<std::vector<SphericalGridCell>>& spherical_grid) const;

    void write_streamfunction(double time, const StreamfunctionData& data);

    // Старые методы (оставляем для совместимости)
    HeightProfile compute_height_profile(const std::vector<Particle>& particles,
        const std::vector<MoleculeType>& mol_types) const;
    LatitudeProfile compute_latitude_profile(const std::vector<Particle>& particles,
        const std::vector<MoleculeType>& mol_types) const;
    LongitudeProfile compute_longitude_profile(const std::vector<Particle>& particles,
        const std::vector<MoleculeType>& mol_types) const;
    GlobalStats compute_global_stats(const std::vector<Particle>& particles,
        const std::vector<MoleculeType>& mol_types) const;
    std::map<SectorID, SectorStats> compute_sector_stats(
        const std::vector<Particle>& particles,
        const std::vector<MoleculeType>& mol_types) const;

    void write_height_profiles(double time, const HeightProfile& profile);
    void write_latitude_profiles(double time, const LatitudeProfile& profile);
    void write_longitude_profiles(double time, const LongitudeProfile& profile);
    void write_global_stats(double time, const GlobalStats& stats);
    void write_sector_stats(double time, const std::map<SectorID, SectorStats>& stats);

    std::vector<std::vector<SphericalGridCell>> accumulated_grid;
    int n_snapshots_accumulated;
    int averaging_window;  // число снимков для усреднения
    bool accumulation_initialized;
};

#endif