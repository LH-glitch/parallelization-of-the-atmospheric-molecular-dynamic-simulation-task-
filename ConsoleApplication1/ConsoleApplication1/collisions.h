// ==================== collisions.h ====================
#ifndef COLLISIONS_H
#define COLLISIONS_H

#include "particle.h"
#include "params.h"
#include <vector>
#include <random>

class Collisions {
public:
    Collisions(const Params& params, const std::vector<MoleculeType>& types);

    // Initialize collision timings for all particles
    void initialize(std::vector<Particle>& particles, unsigned seed);

    // Process collisions for current step
    void process(std::vector<Particle>& particles, int current_step);

private:
    const Params& params;
    const std::vector<MoleculeType>& mol_types;
    std::mt19937_64 rng;

    // Perform elastic collision with solvent molecule
    void elastic_collision_with_solvent(Particle& p);

    // Schedule next collision for a particle
    void schedule_next_collision(Particle& p, int current_step);
};

#endif
