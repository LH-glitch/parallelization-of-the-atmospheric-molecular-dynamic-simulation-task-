// ==================== geometry.h ====================
#ifndef GEOMETRY_H
#define GEOMETRY_H

#include "vec3.h"
#include "particle.h"
#include "params.h"
#include <vector>
#include <string>

class Geometry {
public:
    Geometry(const Params& params);

    // Apply boundary conditions to a particle
    void apply_boundaries(Particle& p);

    // Initialize particle positions in spherical shell
    void initialize_positions(std::vector<Particle>& particles, unsigned seed);

    // Get inner and outer radii
    double get_inner_radius() const { return R; }
    double get_outer_radius() const { return R + H; }

private:
    double R;  // inner radius (planet)
    double H;  // atmosphere height

    // Phase 15: hotspot workload parameters (copied from Params at construction)
    std::string hotspot_type_;       // "standard"|"hotspot"|"storm"
    int         total_N_;            // params.N — used to partition original_ids
    double      hotspot_fraction_;   // fraction of N placed in cap
    double      hotspot_cap_cos_;    // cos of cap angular radius

    // Reflect particle off sphere (elastic collision)
    void reflect_off_sphere(Particle& p, double radius);
};

#endif