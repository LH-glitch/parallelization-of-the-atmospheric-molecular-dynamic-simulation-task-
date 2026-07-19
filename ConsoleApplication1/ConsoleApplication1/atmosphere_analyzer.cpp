#include "atmosphere_analyzer.h"
#include "globals.h"
#include <cmath>
#include <algorithm>
#include <iostream>
#include <iomanip>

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

AtmosphereAnalyzer::AtmosphereAnalyzer(const Params& params)
    : params(params), n_snapshots_accumulated(0),
    averaging_window(20), accumulation_initialized(false) {

    n_latitude_bins = 36;  // ✅ было 18 → стало 36 (5° вместо 10°)
    n_longitude_bins = 36; // ✅ было 18 → стало 36
    n_height_bins = 20;    // ✅ было 10 → стало 20 (1 км вместо 2 км)
    height_max = params.H;
    height_actual = params.H;

    n_lat_bins = n_latitude_bins;
    lat_min = -M_PI / 2.0;
    lat_max = M_PI / 2.0;

    averaging_window = 20;  // 20 снимков
}

AtmosphereAnalyzer::~AtmosphereAnalyzer() {
    finalize();
}

void AtmosphereAnalyzer::create_output_directories() {
    MKDIR("output");
    MKDIR("output/profiles");
    MKDIR("output/global");
    MKDIR("output/sectors");
    if (!g_summary_only) std::cout << "Created analysis directories\n";
}

std::string AtmosphereAnalyzer::get_lat_name(LatBand lat) const {
    switch (lat) {
    case LAT_SOUTH_FAR: return "S_Far";    // -90 до -45
    case LAT_SOUTH_NEAR: return "S_Near";  // -45 до 0
    case LAT_NORTH_NEAR: return "N_Near";  // 0 до 45
    case LAT_NORTH_FAR: return "N_Far";    // 45 до 90
    default: return "Unknown";
    }
}

std::string AtmosphereAnalyzer::get_lon_name(LonSector lon) const {
    switch (lon) {
    case LON_WEST_FAR: return "W_Far";     // -180 до -90
    case LON_WEST_NEAR: return "W_Near";   // -90 до 0
    case LON_EAST_NEAR: return "E_Near";   // 0 до 90
    case LON_EAST_FAR: return "E_Far";     // 90 до 180
    default: return "Unknown";
    }
}

std::string AtmosphereAnalyzer::get_layer_name(HeightLayer layer) const {
    return (layer == LAYER_LOWER) ? "Lower" : "Upper";
}

std::string AtmosphereAnalyzer::get_sector_name(const SectorID& s) const {
    return get_lat_name(s.lat) + "_" + get_lon_name(s.lon) + "_" + get_layer_name(s.layer);
}

void AtmosphereAnalyzer::open_profile_files() {
    // Файлы для профилей по высоте
    profile_files["Temperature_H"].open(profiles_dir + "Temperature_H.dat");
    profile_files["Density_H"].open(profiles_dir + "Density_H.dat");
    profile_files["Vr_H"].open(profiles_dir + "Vr_H.dat");
    profile_files["Vtheta_H"].open(profiles_dir + "Vtheta_H.dat");
    profile_files["Vphi_H"].open(profiles_dir + "Vphi_H.dat");

    // Файлы для профилей по широте
    profile_files["Temperature_lat"].open(profiles_dir + "Temperature_lat.dat");
    profile_files["Density_lat"].open(profiles_dir + "Density_lat.dat");
    profile_files["Vtheta_lat"].open(profiles_dir + "Vtheta_lat.dat");
    profile_files["Vphi_lat"].open(profiles_dir + "Vphi_lat.dat");

    // Файлы для профилей по долготе
    profile_files["Temperature_lon"].open(profiles_dir + "Temperature_lon.dat");
    profile_files["Vphi_lon"].open(profiles_dir + "Vphi_lon.dat");

    // Глобальные средние
    global_file.open(global_dir + "atmosphere_averages.dat");

    // Секторные файлы - все 32 комбинации
    for (int lat = 0; lat < NUM_LAT_BANDS; lat++) {
        for (int lon = 0; lon < NUM_LON_SECTORS; lon++) {
            for (int layer = 0; layer < NUM_LAYERS; layer++) {
                SectorID sid;
                sid.lat = static_cast<LatBand>(lat);
                sid.lon = static_cast<LonSector>(lon);
                sid.layer = static_cast<HeightLayer>(layer);

                std::string filename = sectors_dir + "sector_" + get_sector_name(sid) + ".dat";
                sector_files[sid].open(filename);
            }
        }
    }
}

void AtmosphereAnalyzer::write_profile_headers() {
    // Высотные профили - сначала список высот
    double dh = height_actual / n_height_bins;

    profile_files["Temperature_H"] << "\"time\"";
    for (int i = 0; i < n_height_bins; i++) {
        double r = params.R + (i + 0.5) * dh;
        profile_files["Temperature_H"] << ", \"r=" << std::fixed << std::setprecision(2) << r << "\"";
    }
    profile_files["Temperature_H"] << "\n";

    profile_files["Density_H"] << "\"time\"";
    for (int i = 0; i < n_height_bins; i++) {
        double r = params.R + (i + 0.5) * dh;
        profile_files["Density_H"] << ", \"r=" << std::fixed << std::setprecision(2) << r << "\"";
    }
    profile_files["Density_H"] << "\n";

    profile_files["Vr_H"] << "\"time\"";
    for (int i = 0; i < n_height_bins; i++) {
        double r = params.R + (i + 0.5) * dh;
        profile_files["Vr_H"] << ", \"r=" << std::fixed << std::setprecision(2) << r << "\"";
    }
    profile_files["Vr_H"] << "\n";

    profile_files["Vtheta_H"] << "\"time\"";
    for (int i = 0; i < n_height_bins; i++) {
        double r = params.R + (i + 0.5) * dh;
        profile_files["Vtheta_H"] << ", \"r=" << std::fixed << std::setprecision(2) << r << "\"";
    }
    profile_files["Vtheta_H"] << "\n";

    profile_files["Vphi_H"] << "\"time\"";
    for (int i = 0; i < n_height_bins; i++) {
        double r = params.R + (i + 0.5) * dh;
        profile_files["Vphi_H"] << ", \"r=" << std::fixed << std::setprecision(2) << r << "\"";
    }
    profile_files["Vphi_H"] << "\n";

    // Широтные профили - список широт
    double dlat = 180.0 / n_latitude_bins;

    profile_files["Temperature_lat"] << "\"time\"";
    for (int i = 0; i < n_latitude_bins; i++) {
        double lat = -90.0 + (i + 0.5) * dlat;
        profile_files["Temperature_lat"] << ", \"lat=" << std::fixed << std::setprecision(1) << lat << "\"";
    }
    profile_files["Temperature_lat"] << "\n";

    profile_files["Density_lat"] << "\"time\"";
    for (int i = 0; i < n_latitude_bins; i++) {
        double lat = -90.0 + (i + 0.5) * dlat;
        profile_files["Density_lat"] << ", \"lat=" << std::fixed << std::setprecision(1) << lat << "\"";
    }
    profile_files["Density_lat"] << "\n";

    profile_files["Vtheta_lat"] << "\"time\"";
    for (int i = 0; i < n_latitude_bins; i++) {
        double lat = -90.0 + (i + 0.5) * dlat;
        profile_files["Vtheta_lat"] << ", \"lat=" << std::fixed << std::setprecision(1) << lat << "\"";
    }
    profile_files["Vtheta_lat"] << "\n";

    profile_files["Vphi_lat"] << "\"time\"";
    for (int i = 0; i < n_latitude_bins; i++) {
        double lat = -90.0 + (i + 0.5) * dlat;
        profile_files["Vphi_lat"] << ", \"lat=" << std::fixed << std::setprecision(1) << lat << "\"";
    }
    profile_files["Vphi_lat"] << "\n";

    // Долготные профили - список долгот
    double dlon = 360.0 / n_longitude_bins;

    profile_files["Temperature_lon"] << "\"time\"";
    for (int i = 0; i < n_longitude_bins; i++) {
        double lon = -180.0 + (i + 0.5) * dlon;
        profile_files["Temperature_lon"] << ", \"lon=" << std::fixed << std::setprecision(1) << lon << "\"";
    }
    profile_files["Temperature_lon"] << "\n";

    profile_files["Vphi_lon"] << "\"time\"";
    for (int i = 0; i < n_longitude_bins; i++) {
        double lon = -180.0 + (i + 0.5) * dlon;
        profile_files["Vphi_lon"] << ", \"lon=" << std::fixed << std::setprecision(1) << lon << "\"";
    }
    profile_files["Vphi_lon"] << "\n";
}

void AtmosphereAnalyzer::write_global_header() {
    global_file << "\"time\", \"E_kinetic\", \"E_potential\", \"L_z\", \"T_avg\", \"T_min\", \"T_max\", \"v_avg\", \"v_max\", \"N_particles\"\n";
}

void AtmosphereAnalyzer::write_sector_headers() {
    for (auto& file_pair : sector_files) {
        file_pair.second << "\"time\", \"T_avg\", \"density\", \"v_radial\", \"v_meridional\", \"v_zonal\", \"N_particles\"\n";
    }
}

void AtmosphereAnalyzer::initialize() {
    if (!g_summary_only) std::cout << "\n=== INITIALIZING ATMOSPHERE ANALYZER ===\n";

    create_output_directories();
    open_profile_files();
    write_profile_headers();
    write_global_header();
    write_sector_headers();
    write_streamfunction_header();  // <- ДОБАВИТЬ

    if (!g_summary_only) {
        std::cout << "Initialized atmosphere analysis\n";
        std::cout << "Height bins: " << n_height_bins << "\n";
        std::cout << "Latitude bins: " << n_latitude_bins << "\n";
        std::cout << "Longitude bins: " << n_longitude_bins << "\n";
        std::cout << "Sectors: " << NUM_SECTORS << " (4 lat × 4 lon × 2 layers)\n";
        std::cout << "========================================\n\n";
    }
}

Vec3 AtmosphereAnalyzer::convert_to_spherical(const Vec3& cartesian) const {
    double r = cartesian.magnitude();
    double theta = std::acos(cartesian.z / r);  // коширота [0, π]
    double phi = std::atan2(cartesian.y, cartesian.x);  // долгота [-π, π]
    return Vec3(r, theta, phi);
}

double AtmosphereAnalyzer::get_latitude_degrees(const Vec3& pos) const {
    double r = pos.magnitude();
    if (r == 0) return 0.0;
    double sin_phi = pos.z / r;
    if (sin_phi > 1.0) sin_phi = 1.0;
    if (sin_phi < -1.0) sin_phi = -1.0;
    return std::asin(sin_phi) * 180.0 / M_PI;
}

double AtmosphereAnalyzer::get_longitude_degrees(const Vec3& pos) const {
    double phi = std::atan2(pos.y, pos.x);
    return phi * 180.0 / M_PI;  // [-180, 180]
}

AtmosphereAnalyzer::SectorID AtmosphereAnalyzer::get_sector(const Vec3& pos) const {
    double lat = get_latitude_degrees(pos);
    double lon = get_longitude_degrees(pos);
    double r = pos.magnitude();
    double height = r - params.R;

    SectorID sid;

    // Определить широтную полосу
    if (lat < -45.0) sid.lat = LAT_SOUTH_FAR;
    else if (lat < 0.0) sid.lat = LAT_SOUTH_NEAR;
    else if (lat < 45.0) sid.lat = LAT_NORTH_NEAR;
    else sid.lat = LAT_NORTH_FAR;

    // Определить долготный сектор
    if (lon < -90.0) sid.lon = LON_WEST_FAR;
    else if (lon < 0.0) sid.lon = LON_WEST_NEAR;
    else if (lon < 90.0) sid.lon = LON_EAST_NEAR;
    else sid.lon = LON_EAST_FAR;

    // Определить слой по высоте
    sid.layer = (height < params.H / 2.0) ? LAYER_LOWER : LAYER_UPPER;

    return sid;
}

AtmosphereAnalyzer::HeightProfile
AtmosphereAnalyzer::compute_height_profile(const std::vector<Particle>& particles,
    const std::vector<MoleculeType>& mol_types) const {
    HeightProfile profile;

    profile.height_bins.resize(n_height_bins);
    profile.temperature.resize(n_height_bins, 0.0);
    profile.density.resize(n_height_bins, 0.0);
    profile.v_radial.resize(n_height_bins, 0.0);
    profile.v_tangential.resize(n_height_bins, 0.0);
    profile.v_meridional.resize(n_height_bins, 0.0);
    profile.particle_count.resize(n_height_bins, 0);

    double dh = height_actual / n_height_bins;
    for (int i = 0; i < n_height_bins; i++) {
        profile.height_bins[i] = params.R + (i + 0.5) * dh;
    }

    for (const auto& p : particles) {
        double r = p.pos.magnitude();
        double height = r - params.R;

        if (height < 0 || height > height_actual) continue;

        int bin = std::min((int)(height / dh), n_height_bins - 1);

        Vec3 r_hat = p.pos.normalized();
        double v_r = p.vel.dot(r_hat);

        Vec3 east(-p.pos.y, p.pos.x, 0);
        east = east.normalized();
        double v_zonal = p.vel.dot(east);

        Vec3 north = r_hat.cross(east);
        double v_meridional = p.vel.dot(north);

        profile.temperature[bin] += p.T_particle;
        profile.v_radial[bin] += v_r;
        profile.v_tangential[bin] += v_zonal;
        profile.v_meridional[bin] += v_meridional;
        profile.particle_count[bin]++;
    }

    double total_volume = (4.0 / 3.0) * M_PI *
        (std::pow(params.R + height_actual, 3) - std::pow(params.R, 3));
    double volume_per_bin = total_volume / n_height_bins;

    for (int i = 0; i < n_height_bins; i++) {
        if (profile.particle_count[i] > 0) {
            profile.temperature[i] /= profile.particle_count[i];
            profile.v_radial[i] /= profile.particle_count[i];
            profile.v_tangential[i] /= profile.particle_count[i];
            profile.v_meridional[i] /= profile.particle_count[i];
        }
        profile.density[i] = profile.particle_count[i] / volume_per_bin;
    }

    return profile;
}

AtmosphereAnalyzer::LatitudeProfile
AtmosphereAnalyzer::compute_latitude_profile(const std::vector<Particle>& particles,
    const std::vector<MoleculeType>& mol_types) const {
    LatitudeProfile profile;

    profile.latitude_bins.resize(n_latitude_bins);
    profile.temperature.resize(n_latitude_bins, 0.0);
    profile.density.resize(n_latitude_bins, 0.0);
    profile.v_zonal.resize(n_latitude_bins, 0.0);
    profile.v_meridional.resize(n_latitude_bins, 0.0);
    profile.particle_count.resize(n_latitude_bins, 0);

    double dlat = 180.0 / n_latitude_bins;
    for (int i = 0; i < n_latitude_bins; i++) {
        profile.latitude_bins[i] = -90.0 + (i + 0.5) * dlat;
    }

    for (const auto& p : particles) {
        double latitude = get_latitude_degrees(p.pos);
        int bin = std::min((int)((latitude + 90.0) / dlat), n_latitude_bins - 1);
        if (bin < 0) bin = 0;

        Vec3 east(-p.pos.y, p.pos.x, 0);
        east = east.normalized();
        double v_zonal = p.vel.dot(east);

        Vec3 r_hat = p.pos.normalized();
        Vec3 north = r_hat.cross(east);
        double v_meridional = p.vel.dot(north);

        profile.temperature[bin] += p.T_particle;
        profile.v_zonal[bin] += v_zonal;
        profile.v_meridional[bin] += v_meridional;
        profile.particle_count[bin]++;
    }

    for (int i = 0; i < n_latitude_bins; i++) {
        if (profile.particle_count[i] > 0) {
            profile.temperature[i] /= profile.particle_count[i];
            profile.v_zonal[i] /= profile.particle_count[i];
            profile.v_meridional[i] /= profile.particle_count[i];
            profile.density[i] = profile.particle_count[i] / 1000.0;
        }
    }

    return profile;
}

AtmosphereAnalyzer::LongitudeProfile
AtmosphereAnalyzer::compute_longitude_profile(const std::vector<Particle>& particles,
    const std::vector<MoleculeType>& mol_types) const {
    LongitudeProfile profile;

    profile.longitude_bins.resize(n_longitude_bins);
    profile.temperature.resize(n_longitude_bins, 0.0);
    profile.v_zonal.resize(n_longitude_bins, 0.0);
    profile.particle_count.resize(n_longitude_bins, 0);

    double dlon = 360.0 / n_longitude_bins;
    for (int i = 0; i < n_longitude_bins; i++) {
        profile.longitude_bins[i] = -180.0 + (i + 0.5) * dlon;
    }

    for (const auto& p : particles) {
        double longitude = get_longitude_degrees(p.pos);
        int bin = std::min((int)((longitude + 180.0) / dlon), n_longitude_bins - 1);
        if (bin < 0) bin = 0;

        Vec3 east(-p.pos.y, p.pos.x, 0);
        east = east.normalized();
        double v_zonal = p.vel.dot(east);

        profile.temperature[bin] += p.T_particle;
        profile.v_zonal[bin] += v_zonal;
        profile.particle_count[bin]++;
    }

    for (int i = 0; i < n_longitude_bins; i++) {
        if (profile.particle_count[i] > 0) {
            profile.temperature[i] /= profile.particle_count[i];
            profile.v_zonal[i] /= profile.particle_count[i];
        }
    }

    return profile;
}

AtmosphereAnalyzer::GlobalStats
AtmosphereAnalyzer::compute_global_stats(const std::vector<Particle>& particles,
    const std::vector<MoleculeType>& mol_types) const {
    GlobalStats stats = {};

    stats.temperature_min = 1e10;
    stats.temperature_max = -1e10;

    for (const auto& p : particles) {
        double mass = mol_types[p.type].mass;
        double v2 = p.vel.magnitude_squared();
        double r = p.pos.magnitude();

        stats.total_kinetic_energy += 0.5 * mass * v2;
        stats.total_potential_energy += -mass * params.g * r;

        Vec3 L = p.pos.cross(p.vel * mass);
        stats.angular_momentum_z += L.z;

        stats.temperature_min = std::min(stats.temperature_min, p.T_particle);
        stats.temperature_max = std::max(stats.temperature_max, p.T_particle);
        stats.temperature_avg += p.T_particle;

        double v = std::sqrt(v2);
        stats.velocity_max = std::max(stats.velocity_max, v);
        stats.velocity_avg += v;
    }

    stats.total_particles = particles.size();
    if (stats.total_particles > 0) {
        stats.temperature_avg /= stats.total_particles;
        stats.velocity_avg /= stats.total_particles;
    }

    return stats;
}

std::map<AtmosphereAnalyzer::SectorID, AtmosphereAnalyzer::SectorStats>
AtmosphereAnalyzer::compute_sector_stats(const std::vector<Particle>& particles,
    const std::vector<MoleculeType>& mol_types) const {
    std::map<SectorID, SectorStats> sector_stats;

    // Инициализация всех секторов
    for (int lat = 0; lat < NUM_LAT_BANDS; lat++) {
        for (int lon = 0; lon < NUM_LON_SECTORS; lon++) {
            for (int layer = 0; layer < NUM_LAYERS; layer++) {
                SectorID sid;
                sid.lat = static_cast<LatBand>(lat);
                sid.lon = static_cast<LonSector>(lon);
                sid.layer = static_cast<HeightLayer>(layer);
                sector_stats[sid] = {};
            }
        }
    }

    // Накопление
    for (const auto& p : particles) {
        SectorID sid = get_sector(p.pos);

        Vec3 r_hat = p.pos.normalized();
        double v_r = p.vel.dot(r_hat);

        Vec3 east(-p.pos.y, p.pos.x, 0);
        east = east.normalized();
        double v_zonal = p.vel.dot(east);

        Vec3 north = r_hat.cross(east);
        double v_meridional = p.vel.dot(north);

        sector_stats[sid].temperature += p.T_particle;
        sector_stats[sid].v_radial += v_r;
        sector_stats[sid].v_meridional += v_meridional;
        sector_stats[sid].v_zonal += v_zonal;
        sector_stats[sid].particle_count++;
    }

    // Усреднение и плотность
    // Объём одного сектора = (1/32) * объёма атмосферы
    double total_volume = (4.0 / 3.0) * M_PI *
        (std::pow(params.R + params.H, 3) - std::pow(params.R, 3));
    double sector_volume = total_volume / NUM_SECTORS;

    for (auto& pair : sector_stats) {
        auto& st = pair.second;
        if (st.particle_count > 0) {
            int n = st.particle_count;
            st.temperature /= n;
            st.v_radial /= n;
            st.v_meridional /= n;
            st.v_zonal /= n;
            st.density = n / sector_volume;
        }
    }

    return sector_stats;
}

void AtmosphereAnalyzer::write_height_profiles(double time, const HeightProfile& profile) {
    // Каждый файл - одна строка со временем и всеми значениями
    profile_files["Temperature_H"] << std::setprecision(6) << std::fixed << time;
    for (int i = 0; i < n_height_bins; i++) {
        profile_files["Temperature_H"] << " " << profile.temperature[i];
    }
    profile_files["Temperature_H"] << "\n";

    profile_files["Density_H"] << time;
    for (int i = 0; i < n_height_bins; i++) {
        profile_files["Density_H"] << " " << profile.density[i];
    }
    profile_files["Density_H"] << "\n";

    profile_files["Vr_H"] << time;
    for (int i = 0; i < n_height_bins; i++) {
        profile_files["Vr_H"] << " " << profile.v_radial[i];
    }
    profile_files["Vr_H"] << "\n";

    profile_files["Vtheta_H"] << time;
    for (int i = 0; i < n_height_bins; i++) {
        profile_files["Vtheta_H"] << " " << profile.v_meridional[i];
    }
    profile_files["Vtheta_H"] << "\n";

    profile_files["Vphi_H"] << time;
    for (int i = 0; i < n_height_bins; i++) {
        profile_files["Vphi_H"] << " " << profile.v_tangential[i];
    }
    profile_files["Vphi_H"] << "\n";
}

void AtmosphereAnalyzer::write_latitude_profiles(double time, const LatitudeProfile& profile) {
    profile_files["Temperature_lat"] << std::setprecision(6) << std::fixed << time;
    for (int i = 0; i < n_latitude_bins; i++) {
        profile_files["Temperature_lat"] << " " << profile.temperature[i];
    }
    profile_files["Temperature_lat"] << "\n";

    profile_files["Density_lat"] << time;
    for (int i = 0; i < n_latitude_bins; i++) {
        profile_files["Density_lat"] << " " << profile.density[i];
    }
    profile_files["Density_lat"] << "\n";

    profile_files["Vtheta_lat"] << time;
    for (int i = 0; i < n_latitude_bins; i++) {
        profile_files["Vtheta_lat"] << " " << profile.v_meridional[i];
    }
    profile_files["Vtheta_lat"] << "\n";

    profile_files["Vphi_lat"] << time;
    for (int i = 0; i < n_latitude_bins; i++) {
        profile_files["Vphi_lat"] << " " << profile.v_zonal[i];
    }
    profile_files["Vphi_lat"] << "\n";
}

void AtmosphereAnalyzer::write_longitude_profiles(double time, const LongitudeProfile& profile) {
    profile_files["Temperature_lon"] << std::setprecision(6) << std::fixed << time;
    for (int i = 0; i < n_longitude_bins; i++) {
        profile_files["Temperature_lon"] << " " << profile.temperature[i];
    }
    profile_files["Temperature_lon"] << "\n";

    profile_files["Vphi_lon"] << time;
    for (int i = 0; i < n_longitude_bins; i++) {
        profile_files["Vphi_lon"] << " " << profile.v_zonal[i];
    }
    profile_files["Vphi_lon"] << "\n";
}

void AtmosphereAnalyzer::write_global_stats(double time, const GlobalStats& stats) {
    global_file << time << " "
        << stats.total_kinetic_energy << " "
        << stats.total_potential_energy << " "
        << stats.angular_momentum_z << " "
        << stats.temperature_avg << " "
        << stats.temperature_min << " "
        << stats.temperature_max << " "
        << stats.velocity_avg << " "
        << stats.velocity_max << " "
        << stats.total_particles << "\n";
}

void AtmosphereAnalyzer::write_sector_stats(double time,
    const std::map<SectorID, SectorStats>& stats) {
    for (const auto& pair : stats) {
        const SectorID& sid = pair.first;
        const SectorStats& st = pair.second;

        sector_files[sid] << std::setprecision(6) << std::fixed
            << time << " "
            << st.temperature << " "
            << st.density << " "
            << st.v_radial << " "
            << st.v_meridional << " "
            << st.v_zonal << " "
            << st.particle_count << "\n";
    }
}

void AtmosphereAnalyzer::analyze_and_write_step(
    const std::vector<Particle>& particles,
    const std::vector<MoleculeType>& mol_types,
    const Grid* grid, int step, double time) {

    // === 1. ПРЯМОЕ ЗАПОЛНЕНИЕ 3D СЕТКИ ИЗ ЧАСТИЦ ===
    auto grid_3d = compute_spherical_grid_direct(particles);

    // === 2. ЗАПИСАТЬ ВСЕ ПРОФИЛИ (T, ρ, v_r, v_θ, v_φ) ===
    write_3d_profiles(time, grid_3d);

    // === 3. ЗОНАЛЬНОЕ УСРЕДНЕНИЕ ДЛЯ STREAMFUNCTION ===
    auto grid_2d = zonal_average(grid_3d);

    // === 4. TEMPORAL ACCUMULATION ДЛЯ STREAMFUNCTION ===
    if (!accumulation_initialized) {
        accumulated_grid = grid_2d;
        for (int i = 0; i < n_lat_bins; i++) {
            for (int j = 0; j < n_height_bins; j++) {
                accumulated_grid[i][j].count = 0;
                accumulated_grid[i][j].v_meridional = 0;
                accumulated_grid[i][j].v_vertical = 0;
                accumulated_grid[i][j].density = 0;
                accumulated_grid[i][j].temperature = 0;
            }
        }
        accumulation_initialized = true;
    }

    // Накопить текущий снимок
    for (int i = 0; i < n_lat_bins; i++) {
        for (int j = 0; j < n_height_bins; j++) {
            if (grid_2d[i][j].count > 0) {
                accumulated_grid[i][j].v_meridional += grid_2d[i][j].v_meridional;
                accumulated_grid[i][j].v_vertical += grid_2d[i][j].v_vertical;
                accumulated_grid[i][j].density += grid_2d[i][j].density;
                accumulated_grid[i][j].temperature += grid_2d[i][j].temperature;
                accumulated_grid[i][j].count++;
            }
        }
    }
    n_snapshots_accumulated++;

    // Если накопили достаточно - вычислить и записать streamfunction
    if (n_snapshots_accumulated >= averaging_window) {
        std::cout << "  === Temporal averaging " << n_snapshots_accumulated
            << " snapshots ===\n";

        // Усреднить накопленные данные
        auto averaged_grid = accumulated_grid;
        for (int i = 0; i < n_lat_bins; i++) {
            for (int j = 0; j < n_height_bins; j++) {
                if (averaged_grid[i][j].count > 0) {
                    int n = averaged_grid[i][j].count;
                    averaged_grid[i][j].v_meridional /= n;
                    averaged_grid[i][j].v_vertical /= n;
                    averaged_grid[i][j].density /= n;
                    averaged_grid[i][j].temperature /= n;
                }
            }
        }

        // Вычислить streamfunction из усредненных скоростей
        auto streamfunction = compute_streamfunction(averaged_grid);
        write_streamfunction(time, streamfunction);

        std::cout << "  Streamfunction (time-averaged): Ψ_max=" << streamfunction.psi_max
            << ", Ψ_min=" << streamfunction.psi_min << "\n";

        // Сбросить накопление
        for (int i = 0; i < n_lat_bins; i++) {
            for (int j = 0; j < n_height_bins; j++) {
                accumulated_grid[i][j].v_meridional = 0;
                accumulated_grid[i][j].v_vertical = 0;
                accumulated_grid[i][j].density = 0;
                accumulated_grid[i][j].temperature = 0;
                accumulated_grid[i][j].count = 0;
            }
        }
        n_snapshots_accumulated = 0;
    }

    // === 5. ГЛОБАЛЬНЫЕ СТАТИСТИКИ И СЕКТОРЫ (КАК БЫЛО) ===
    auto global_stats = compute_global_stats(particles, mol_types);
    auto sector_stats = compute_sector_stats(particles, mol_types);

    write_global_stats(time, global_stats);
    write_sector_stats(time, sector_stats);

    // Flush
    for (auto& file_pair : profile_files) {
        file_pair.second.flush();
    }
    global_file.flush();
    for (auto& file_pair : sector_files) {
        file_pair.second.flush();
    }
}

void AtmosphereAnalyzer::finalize() {
    if (!g_summary_only) std::cout << "\n=== FINALIZING ATMOSPHERE ANALYZER ===\n";

    for (auto& file_pair : profile_files) {
        if (file_pair.second.is_open()) {
            file_pair.second.close();
        }
    }

    if (global_file.is_open()) {
        global_file.close();
    }

    for (auto& file_pair : sector_files) {
        if (file_pair.second.is_open()) {
            file_pair.second.close();
        }
    }

    if (!g_summary_only) {
        std::cout << "All analysis files closed\n";
        std::cout << "======================================\n\n";
    }
}

// === НОВЫЕ МЕТОДЫ ДЛЯ РАБОТЫ С COARSE GRID ===

void AtmosphereAnalyzer::write_streamfunction_header() {
    streamfunction_file.open(profiles_dir + "streamfunction.dat");

    streamfunction_file << "# Meridional streamfunction Ψ(φ, z)\n";
    streamfunction_file << "# φ - latitude (degrees), z - height (m)\n";
    streamfunction_file << "# Format: time φ z Ψ(φ,z)\n";
    streamfunction_file << "\"time\" \"latitude\" \"height\" \"psi\"\n";
}

std::vector<std::vector<AtmosphereAnalyzer::SphericalGridCell>>
AtmosphereAnalyzer::compute_spherical_grid_from_coarse(const Grid* grid) {

    auto coarse_info = grid->get_coarse_grid_info();
    double coarse_cell_size = grid->get_coarse_cell_size();

    // ✅ ФИКСИРОВАННЫЕ ГРАНИЦЫ из параметров задачи
    double r_min = params.R;           // 50.0
    double r_max = params.R + params.H; // 50.0 + 20.0 = 70.0
    double r_range = params.H;          // 20.0

    height_actual = r_range;

    std::cout << "\n=== DEBUG compute_spherical_grid_from_coarse ===\n";
    std::cout << "Using full atmosphere from params:\n";
    std::cout << "  r = [" << r_min << ", " << r_max << "] (R to R+H)\n";
    std::cout << "  Thickness: " << r_range << "\n";
    std::cout << "coarse_info.size() = " << coarse_info.size() << "\n";
    std::cout << "n_lat_bins = " << n_lat_bins << ", n_height_bins = " << n_height_bins << "\n";

    // Создать сетку
    std::vector<std::vector<SphericalGridCell>> spherical_grid(n_lat_bins);
    for (int i = 0; i < n_lat_bins; i++) {
        spherical_grid[i].resize(n_height_bins);

        for (int j = 0; j < n_height_bins; j++) {
            spherical_grid[i][j].lat = lat_min + (i + 0.5) * (lat_max - lat_min) / n_lat_bins;
            double r = r_min + (j + 0.5) * r_range / n_height_bins;
            spherical_grid[i][j].height = r - params.R;
        }
    }

    // Заполнить бины (весь код как был)
    int cells_with_particles = 0;
    int cells_processed = 0;
    int cells_no_thermo = 0;
    int cells_out_of_bounds = 0;

    for (const auto& cell : coarse_info) {
        if (cell.particle_count == 0) continue;

        cells_with_particles++;

        Vec3 pos = cell.center_pos;
        double r = pos.magnitude();
        double lat = std::asin(pos.z / r);

        int i_lat = (int)((lat - lat_min) / (lat_max - lat_min) * n_lat_bins);
        int i_r = (int)((r - r_min) / r_range * n_height_bins);

        if (i_lat < 0 || i_lat >= n_lat_bins) {
            cells_out_of_bounds++;
            continue;
        }
        if (i_r < 0 || i_r >= n_height_bins) {
            cells_out_of_bounds++;
            continue;
        }

        CellIndex coarse_idx(
            (int)std::floor(pos.x / coarse_cell_size),
            (int)std::floor(pos.y / coarse_cell_size),
            (int)std::floor(pos.z / coarse_cell_size)
        );

        const CoarseThermo* thermo = grid->get_coarse_thermo_by_index(coarse_idx);
        if (!thermo) {
            cells_no_thermo++;
            continue;
        }

        Vec3 r_hat = pos.normalized();
        Vec3 east(-pos.y, pos.x, 0.0);
        double east_mag = east.magnitude();
        if (east_mag < 1e-10) continue;
        east = east / east_mag;

        Vec3 north = r_hat.cross(east);

        double v_r = thermo->v_mean.dot(r_hat);
        double v_merid = thermo->v_mean.dot(north);

        SphericalGridCell& bin = spherical_grid[i_lat][i_r];
        bin.v_vertical += v_r;
        bin.v_meridional += v_merid;
        bin.density += cell.density;
        bin.temperature += thermo->T_target;
        bin.count++;

        cells_processed++;
    }

    std::cout << "Cells with particles: " << cells_with_particles << "\n";
    std::cout << "Cells processed: " << cells_processed << "\n";
    std::cout << "Cells no thermo: " << cells_no_thermo << "\n";
    std::cout << "Cells out of bounds: " << cells_out_of_bounds << "\n";

    int filled_bins = 0;

    for (int i = 0; i < n_lat_bins; i++) {
        for (int j = 0; j < n_height_bins; j++) {
            if (spherical_grid[i][j].count > 0) {
                int n = spherical_grid[i][j].count;
                spherical_grid[i][j].v_vertical /= n;
                spherical_grid[i][j].v_meridional /= n;
                spherical_grid[i][j].density /= n;
                spherical_grid[i][j].temperature /= n;
                filled_bins++;
            }
        }
    }

    std::cout << "Filled spherical bins: " << filled_bins << " / "
        << (n_lat_bins * n_height_bins) << "\n";
    std::cout << "=========================\n\n";

    return spherical_grid;
}

AtmosphereAnalyzer::StreamfunctionData
AtmosphereAnalyzer::compute_streamfunction(
    const std::vector<std::vector<SphericalGridCell>>& spherical_grid) const {

    StreamfunctionData data;

    data.psi.resize(n_lat_bins);
    data.lat_bins.resize(n_lat_bins);
    data.height_bins.resize(n_height_bins);

    for (int i = 0; i < n_lat_bins; i++) {
        data.psi[i].resize(n_height_bins, 0.0);
        data.lat_bins[i] = lat_min + (i + 0.5) * (lat_max - lat_min) / n_lat_bins;
    }

    for (int j = 0; j < n_height_bins; j++) {
        data.height_bins[j] = (j + 0.5) * height_actual / n_height_bins;
    }

    double dr = height_actual / n_height_bins;

    for (int i = 0; i < n_lat_bins; i++) {
        double lat = data.lat_bins[i];
        double cos_lat = std::cos(lat);

        data.psi[i][0] = 0.0;

        for (int j = 1; j < n_height_bins; j++) {
            // ✅ ИСПРАВЛЕНИЕ: r растет с высотой
            double h_prev = data.height_bins[j - 1];
            double h_curr = data.height_bins[j];
            double r_prev = params.R + h_prev;
            double r_curr = params.R + h_curr;

            double rho_prev = spherical_grid[i][j - 1].density;
            double rho_curr = spherical_grid[i][j].density;
            double v_prev = spherical_grid[i][j - 1].v_meridional;
            double v_curr = spherical_grid[i][j].v_meridional;

            if (spherical_grid[i][j - 1].count == 0) {
                rho_prev = 0.0;
                v_prev = 0.0;
            }
            if (spherical_grid[i][j].count == 0) {
                rho_curr = 0.0;
                v_curr = 0.0;
            }

            // ✅ ИСПРАВЛЕНИЕ: включаем r в интегранд
            double integrand_prev = rho_prev * v_prev * r_prev;
            double integrand_curr = rho_curr * v_curr * r_curr;
            double integrand_avg = 0.5 * (integrand_prev + integrand_curr);

            data.psi[i][j] = data.psi[i][j - 1] +
                2.0 * M_PI * cos_lat * integrand_avg * dr;
        }
    }

    data.psi_max = -1e30;
    data.psi_min = 1e30;
    for (int i = 0; i < n_lat_bins; i++) {
        for (int j = 0; j < n_height_bins; j++) {
            data.psi_max = std::max(data.psi_max, data.psi[i][j]);
            data.psi_min = std::min(data.psi_min, data.psi[i][j]);
        }
    }

    return data;
}

void AtmosphereAnalyzer::write_streamfunction(double time, const StreamfunctionData& data) {
    // Записать в формате: time lat_deg height psi
    for (int i = 0; i < n_lat_bins; i++) {
        double lat_deg = data.lat_bins[i] * 180.0 / M_PI;
        for (int j = 0; j < n_height_bins; j++) {
            double height = data.height_bins[j];
            double psi = data.psi[i][j];

            streamfunction_file << std::setprecision(6) << std::fixed
                << time << " " << lat_deg << " " << height << " " << psi << "\n";
        }
    }
    streamfunction_file << "\n";  // пустая строка между временными снимками
    streamfunction_file.flush();
}


std::vector<std::vector<std::vector<AtmosphereAnalyzer::SphericalGridCell>>>
AtmosphereAnalyzer::compute_spherical_grid_direct(
    const std::vector<Particle>& particles) {

//    std::cout << "\n=== compute_spherical_grid_direct ===\n";

    // 3D сетка: [lat][lon][height]
    std::vector<std::vector<std::vector<SphericalGridCell>>> grid(n_lat_bins);
    for (int i = 0; i < n_lat_bins; i++) {
        grid[i].resize(n_longitude_bins);
        for (int j = 0; j < n_longitude_bins; j++) {
            grid[i][j].resize(n_height_bins);
        }
    }

    // Границы атмосферы
    double r_min = params.R;
    double r_max = params.R + params.H;

    // Шаги сетки
    double d_lat = (lat_max - lat_min) / n_lat_bins;
    double d_lon = 2.0 * M_PI / n_longitude_bins;
    double d_r = params.H / n_height_bins;

//    std::cout << "Grid parameters:\n";
//    std::cout << "  Latitude bins: " << n_lat_bins << " (Δlat = " << (d_lat * 180 / M_PI) << "°)\n";
//    std::cout << "  Longitude bins: " << n_longitude_bins << " (Δlon = " << (d_lon * 180 / M_PI) << "°)\n";
//    std::cout << "  Height bins: " << n_height_bins << " (Δh = " << d_r << " m)\n";
//   std::cout << "  r_range: [" << r_min << ", " << r_max << "]\n";

    int particles_processed = 0;
    int particles_outside = 0;

    // Проход по частицам
    for (const auto& p : particles) {
        Vec3 pos = p.pos;
        double r = pos.magnitude();

        // Пропустить частицы вне атмосферы
        if (r < r_min || r > r_max) {
            particles_outside++;
            continue;
        }

        // Сферические координаты
        double lat = std::asin(pos.z / r);  // [-π/2, π/2]
        double lon = std::atan2(pos.y, pos.x);  // [-π, π]
        double height = r - params.R;

        // Индексы бинов
        int i_lat = (int)((lat - lat_min) / d_lat);
        int i_lon = (int)((lon + M_PI) / d_lon);  // сдвиг на π для [0, 2π]
        int i_r = (int)(height / d_r);

        // Проверка границ
        if (i_lat < 0) i_lat = 0;
        if (i_lat >= n_lat_bins) i_lat = n_lat_bins - 1;
        if (i_lon < 0) i_lon = 0;
        if (i_lon >= n_longitude_bins) i_lon = n_longitude_bins - 1;
        if (i_r < 0) i_r = 0;
        if (i_r >= n_height_bins) i_r = n_height_bins - 1;

        // Локальный базис
        Vec3 r_hat = pos.normalized();
        Vec3 east(-pos.y, pos.x, 0.0);
        double east_mag = east.magnitude();
        if (east_mag < 1e-10) continue;
        east = east / east_mag;
        Vec3 north = r_hat.cross(east);

        // Компоненты скорости
        double v_r = p.vel.dot(r_hat);
        double v_meridional = p.vel.dot(north);
        double v_zonal = p.vel.dot(east);

        // Накопление
        SphericalGridCell& cell = grid[i_lat][i_lon][i_r];
        cell.v_vertical += v_r;
        cell.v_meridional += v_meridional;
        cell.v_zonal += v_zonal;
        cell.temperature += p.T_particle;
        cell.count++;

        particles_processed++;
    }

//    std::cout << "Particles processed: " << particles_processed << "\n";
//    std::cout << "Particles outside: " << particles_outside << "\n";

    // Усреднение и плотность
    int filled_cells = 0;
    for (int i = 0; i < n_lat_bins; i++) {
        double lat = lat_min + (i + 0.5) * d_lat;

        for (int j = 0; j < n_longitude_bins; j++) {
            double lon = -M_PI + (j + 0.5) * d_lon;

            for (int k = 0; k < n_height_bins; k++) {
                SphericalGridCell& cell = grid[i][j][k];

                // Сохранить координаты центра бина
                cell.lat = lat;
                cell.lon = lon;
                cell.height = (k + 0.5) * d_r;

                if (cell.count > 0) {
                    int n = cell.count;
                    cell.v_vertical /= n;
                    cell.v_meridional /= n;
                    cell.v_zonal /= n;
                    cell.temperature /= n;

                    // Объём бина (сферический сегмент)
                    double r_inner = params.R + k * d_r;
                    double r_outer = params.R + (k + 1) * d_r;
                    double lat_lower = lat - d_lat / 2;
                    double lat_upper = lat + d_lat / 2;

                    double volume = (1.0 / 3.0) * d_lon *
                        (r_outer * r_outer * r_outer - r_inner * r_inner * r_inner) *
                        (std::sin(lat_upper) - std::sin(lat_lower));

                    cell.density = cell.count / volume;
                    filled_cells++;
                }
            }
        }
    }

    int total_cells = n_lat_bins * n_longitude_bins * n_height_bins;
 //   std::cout << "Filled cells: " << filled_cells << " / " << total_cells
  //      << " (" << (100.0 * filled_cells / total_cells) << "%)\n";
  //  std::cout << "=====================================\n\n";

    return grid;
}

std::vector<std::vector<AtmosphereAnalyzer::SphericalGridCell>>
AtmosphereAnalyzer::zonal_average(
    const std::vector<std::vector<std::vector<SphericalGridCell>>>& grid_3d) {

    // Усреднить по долготе → [lat][height]
    std::vector<std::vector<SphericalGridCell>> grid_2d(n_lat_bins);

    for (int i = 0; i < n_lat_bins; i++) {
        grid_2d[i].resize(n_height_bins);

        for (int k = 0; k < n_height_bins; k++) {
            SphericalGridCell& avg = grid_2d[i][k];
            int total_count = 0;

            // Усреднить все долготы
            for (int j = 0; j < n_longitude_bins; j++) {
                const auto& cell = grid_3d[i][j][k];
                if (cell.count > 0) {
                    avg.v_meridional += cell.v_meridional * cell.count;
                    avg.v_vertical += cell.v_vertical * cell.count;
                    avg.temperature += cell.temperature * cell.count;
                    avg.density += cell.density * cell.count;
                    avg.v_zonal += cell.v_zonal * cell.count;
                    total_count += cell.count;
                }
            }

            if (total_count > 0) {
                avg.v_meridional /= total_count;
                avg.v_vertical /= total_count;
                avg.temperature /= total_count;
                avg.density /= total_count;
                avg.v_zonal /= total_count;
                avg.count = total_count;
            }

            avg.lat = grid_3d[i][0][k].lat;
            avg.height = grid_3d[i][0][k].height;
        }
    }

    return grid_2d;
}

void AtmosphereAnalyzer::write_3d_profiles(double time,
    const std::vector<std::vector<std::vector<SphericalGridCell>>>& grid) {

    // === ПРОВЕРКА ДАННЫХ ===
    int cells_with_vtheta = 0, cells_with_vphi = 0;
    double sum_vtheta = 0, sum_vphi = 0;

    for (int i = 0; i < n_lat_bins; i++) {
        for (int j = 0; j < n_longitude_bins; j++) {
            for (int k = 0; k < n_height_bins; k++) {
                if (grid[i][j][k].count > 0) {
                    if (std::abs(grid[i][j][k].v_meridional) > 1e-10) {
                        cells_with_vtheta++;
                        sum_vtheta += grid[i][j][k].v_meridional;
                    }
                    if (std::abs(grid[i][j][k].v_zonal) > 1e-10) {
                        cells_with_vphi++;
                        sum_vphi += grid[i][j][k].v_zonal;
                    }
                }
            }
        }
    }

    std::cout << "write_3d_profiles DEBUG:\n";
    std::cout << "  Cells with v_meridional ≠ 0: " << cells_with_vtheta
        << ", avg = " << (sum_vtheta / std::max(1, cells_with_vtheta)) << "\n";
    std::cout << "  Cells with v_zonal ≠ 0: " << cells_with_vphi
        << ", avg = " << (sum_vphi / std::max(1, cells_with_vphi)) << "\n";
    // === КОНЕЦ ПРОВЕРКИ ===
    
    // === УСТАНОВИТЬ PRECISION ДЛЯ ВСЕХ ПОТОКОВ ===
    for (auto& fp : profile_files) {
        fp.second << std::setprecision(8) << std::fixed;
    }

    // === ПРОФИЛИ ПО ВЫСОТЕ (усредненные по широте и долготе) ===
    profile_files["Temperature_H"] << time;
    profile_files["Density_H"] << time;
    profile_files["Vr_H"] << time;
    profile_files["Vtheta_H"] << time;
    profile_files["Vphi_H"] << time;

    for (int k = 0; k < n_height_bins; k++) {
        double T_sum = 0, rho_sum = 0, vr_sum = 0, vtheta_sum = 0, vphi_sum = 0;
        int total_count = 0;

        for (int i = 0; i < n_lat_bins; i++) {
            for (int j = 0; j < n_longitude_bins; j++) {
                const auto& cell = grid[i][j][k];
                if (cell.count > 0) {
                    T_sum += cell.temperature * cell.count;
                    rho_sum += cell.density * cell.count;
                    vr_sum += cell.v_vertical * cell.count;
                    vtheta_sum += cell.v_meridional * cell.count;
                    vphi_sum += cell.v_zonal * cell.count;
                    total_count += cell.count;
                }
            }
        }

        if (total_count > 0) {
            profile_files["Temperature_H"] << " " << (T_sum / total_count);
            profile_files["Density_H"] << " " << (rho_sum / total_count);
            profile_files["Vr_H"] << " " << (vr_sum / total_count);
            profile_files["Vtheta_H"] << " " << (vtheta_sum / total_count);
            profile_files["Vphi_H"] << " " << (vphi_sum / total_count);
        }
        else {
            profile_files["Temperature_H"] << " 0";
            profile_files["Density_H"] << " 0";
            profile_files["Vr_H"] << " 0";
            profile_files["Vtheta_H"] << " 0";
            profile_files["Vphi_H"] << " 0";
        }
    }

    profile_files["Temperature_H"] << "\n";
    profile_files["Density_H"] << "\n";
    profile_files["Vr_H"] << "\n";
    profile_files["Vtheta_H"] << "\n";
    profile_files["Vphi_H"] << "\n";

    // === ПРОФИЛИ ПО ШИРОТЕ (усредненные по долготе и высоте) ===
    profile_files["Temperature_lat"] << time;
    profile_files["Density_lat"] << time;
    profile_files["Vtheta_lat"] << time;
    profile_files["Vphi_lat"] << time;

    for (int i = 0; i < n_lat_bins; i++) {
        double T_sum = 0, rho_sum = 0, vtheta_sum = 0, vphi_sum = 0;
        int total_count = 0;

        for (int j = 0; j < n_longitude_bins; j++) {
            for (int k = 0; k < n_height_bins; k++) {
                const auto& cell = grid[i][j][k];
                if (cell.count > 0) {
                    T_sum += cell.temperature * cell.count;
                    rho_sum += cell.density * cell.count;
                    vtheta_sum += cell.v_meridional * cell.count;
                    vphi_sum += cell.v_zonal * cell.count;
                    total_count += cell.count;
                }
            }
        }

        if (total_count > 0) {
            profile_files["Temperature_lat"] << " " << (T_sum / total_count);
            profile_files["Density_lat"] << " " << (rho_sum / total_count);
            profile_files["Vtheta_lat"] << " " << (vtheta_sum / total_count);
            profile_files["Vphi_lat"] << " " << (vphi_sum / total_count);
        }
        else {
            profile_files["Temperature_lat"] << " 0";
            profile_files["Density_lat"] << " 0";
            profile_files["Vtheta_lat"] << " 0";
            profile_files["Vphi_lat"] << " 0";
        }
    }

    profile_files["Temperature_lat"] << "\n";
    profile_files["Density_lat"] << "\n";
    profile_files["Vtheta_lat"] << "\n";
    profile_files["Vphi_lat"] << "\n";

    // === ПРОФИЛИ ПО ДОЛГОТЕ (усредненные по широте и высоте) ===
    profile_files["Temperature_lon"] << time;
    profile_files["Vphi_lon"] << time;

    for (int j = 0; j < n_longitude_bins; j++) {
        double T_sum = 0, vphi_sum = 0;
        int total_count = 0;

        for (int i = 0; i < n_lat_bins; i++) {
            for (int k = 0; k < n_height_bins; k++) {
                const auto& cell = grid[i][j][k];
                if (cell.count > 0) {
                    T_sum += cell.temperature * cell.count;
                    vphi_sum += cell.v_zonal * cell.count;
                    total_count += cell.count;
                }
            }
        }

        if (total_count > 0) {
            profile_files["Temperature_lon"] << " " << (T_sum / total_count);
            profile_files["Vphi_lon"] << " " << (vphi_sum / total_count);
        }
        else {
            profile_files["Temperature_lon"] << " 0";
            profile_files["Vphi_lon"] << " 0";
        }
    }

    profile_files["Temperature_lon"] << "\n";
    profile_files["Vphi_lon"] << "\n";
}


