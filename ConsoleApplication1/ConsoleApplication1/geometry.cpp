// geometry.cpp - Implementation of spherical geometry
#include "geometry.h"
#include <random>
#include <cmath>

// Define M_PI if not available
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

Geometry::Geometry(const Params& params)
    : R(params.R), H(params.H),
      hotspot_type_(params.hotspot_workload_type),
      total_N_(params.N),
      hotspot_fraction_(params.hotspot_particle_fraction),
      hotspot_cap_cos_(params.hotspot_cap_cos_angle) {}

void Geometry::apply_boundaries(Particle& p) {
    double r = p.pos.magnitude();

    // Inner boundary (planet surface)
//    if (r < R) {
//        reflect_off_sphere(p, R);
//    }

    // Внутренняя граница — только страховка, LJ делает forces.cpp
    if (r < R) {
        Vec3 n = p.pos.normalized();
        p.pos = n * (R + 0.5);
        double vn = p.vel.dot(n);
        if (vn < 0) p.vel -= n * (2.0 * vn);
    }

    // Outer boundary (atmosphere edge)
    if (r > R + H) {
        reflect_off_sphere(p, R + H);
    }
}

void Geometry::reflect_off_sphere(Particle& p, double radius) {
    // Get position vector and normalize
    double r = p.pos.magnitude();
    if (r < 1e-6) return;

    Vec3 n = p.pos.normalized();

    // ===== ОТСТУП ОТ ГРАНИЦЫ =====
    double margin = 0.5;  // важно!

    if (r > radius) {
        // Внешняя граница - ставим внутрь
        p.pos = n * (radius - margin);
    }
    else {
        // Внутренняя граница - ставим снаружи
        p.pos = n * (radius + margin);
    }

    // Упругое отражение скорости
    double vn = p.vel.dot(n);
    p.vel -= n * (2.0 * vn);

    // ===== ДЕМПФИРОВАНИЕ при ударе =====
 //   p.vel *= 0.5;  // теряем 50% энергии при ударе
}

void Geometry::initialize_positions(std::vector<Particle>& particles, unsigned seed) {
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> uniform(0.0, 1.0);

    const bool is_hotspot = (hotspot_type_ == "hotspot" || hotspot_type_ == "storm");
    const int  hotspot_N  = is_hotspot ? static_cast<int>(total_N_ * hotspot_fraction_) : 0;
    // hotspot_cap_cos_ = cos(angular_radius); cap surface fraction = (1 - hotspot_cap_cos_) / 2
    // CDF for uniform-on-cap:  cos_theta = 1 - u*(1 - hotspot_cap_cos_)
    // CDF for complement:      cos_theta = hotspot_cap_cos_ - u*(1 + hotspot_cap_cos_)
    const double cos_R = hotspot_cap_cos_;

    const double r_min_cubed = R * R * R;
    const double r_max_cubed = (R + H) * (R + H) * (R + H);

    for (auto& p : particles) {
        // Radial position: uniform in shell volume (3 RNG calls per particle, always)
        const double r_cubed = r_min_cubed + uniform(rng) * (r_max_cubed - r_min_cubed);
        const double r       = std::cbrt(r_cubed);

        // Angular position — 2 RNG calls always
        const double u   = uniform(rng);
        const double phi = 2.0 * M_PI * uniform(rng);

        double cos_theta, sin_theta;
        if (is_hotspot && p.original_id < hotspot_N) {
            // Hotspot cap centered on (1,0,0): sample cos(theta) in [cos_R, 1]
            cos_theta = 1.0 - u * (1.0 - cos_R);
        } else if (is_hotspot) {
            // Cold complement: sample cos(theta) in [-1, cos_R)
            cos_theta = cos_R - u * (1.0 + cos_R);
        } else {
            // Standard uniform: cos(theta) in [-1, 1]
            cos_theta = 2.0 * u - 1.0;
        }
        cos_theta = std::max(-1.0, std::min(1.0, cos_theta));
        sin_theta = std::sqrt(1.0 - cos_theta * cos_theta);

        // In hotspot frame: cap-axis = x-axis, so cos_theta maps directly to x
        p.pos.x = r * cos_theta;
        p.pos.y = r * sin_theta * std::cos(phi);
        p.pos.z = r * sin_theta * std::sin(phi);
    }
}

