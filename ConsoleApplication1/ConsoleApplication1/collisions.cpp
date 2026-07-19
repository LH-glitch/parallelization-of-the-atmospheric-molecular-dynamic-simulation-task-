// ==================== collisions.cpp ====================
#include "collisions.h"
#include <cmath>

Collisions::Collisions(const Params& params, const std::vector<MoleculeType>& types)
    : params(params), mol_types(types), rng(params.seed + 1000) {
}

void Collisions::initialize(std::vector<Particle>& particles, unsigned seed) {
    rng.seed(seed);

    for (auto& p : particles) {
        schedule_next_collision(p, 0);
    }
}

void Collisions::process(std::vector<Particle>& particles, int current_step) {
    for (auto& p : particles) {
        if (current_step >= p.next_collision) {
            elastic_collision_with_solvent(p);
            schedule_next_collision(p, current_step);
        }
    }
}

void Collisions::elastic_collision_with_solvent(Particle& p) {
    // Generate random solvent velocity direction
    std::normal_distribution<double> gauss(0.0, 1.0);
    Vec3 v_solvent(gauss(rng), gauss(rng), gauss(rng));
    v_solvent = v_solvent.normalized() * params.V_solvent;

    // Elastic collision: 1D collision along line connecting centers
    // Random collision direction
    Vec3 n(gauss(rng), gauss(rng), gauss(rng));
    n = n.normalized();

    // Project velocities onto collision axis
    double v1n = p.vel.dot(n);
    double v2n = v_solvent.dot(n);

    double m1 = mol_types[p.type].mass;
    double m2 = params.M_solvent;

    // Elastic collision formula (1D)
    double v1n_new = ((m1 - m2) * v1n + 2 * m2 * v2n) / (m1 + m2);
    double v2n_new = ((m2 - m1) * v2n + 2 * m1 * v1n) / (m1 + m2);

    // Update particle velocity
    p.vel += n * (v1n_new - v1n);
}

void Collisions::schedule_next_collision(Particle& p, int current_step) {
    std::uniform_int_distribution<int> spread_dist(-params.collision_interval_spread,
        params.collision_interval_spread);
    int interval = params.collision_interval_mean + spread_dist(rng);
    interval = std::max(1, interval); // at least 1 step
    p.next_collision = current_step + interval;
}

