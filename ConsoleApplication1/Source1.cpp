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

