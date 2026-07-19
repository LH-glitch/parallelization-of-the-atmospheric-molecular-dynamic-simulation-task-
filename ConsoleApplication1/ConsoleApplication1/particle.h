// ==================== particle.h ====================
#ifndef PARTICLE_H
#define PARTICLE_H

#include "vec3.h"

struct Particle {
    Vec3 pos;
    Vec3 vel;
    Vec3 acc;
    int domain_id = -1;
    int type;              // molecule type index
    int next_collision;    // step number for next solvent collision
    double T_particle = 1.0;  // 
    double effective_sigma;  // эффективный размер
    double pressure_coeff;   // коэффициент давления

    // === НОВОЕ: энергетический учёт ===
    double E_pot_LJ = 0.0;  // потенциальная энергия LJ (накапливается в цикле сил)
    double E_total_prev = 0.0; // полная энергия на предыдущей итерации i1
    double E_debt = 0.0;  // тепловой долг (мониторинг глобального баланса)
    double dE_carry = 0.0;  // остаток ΔE из i2, переносится в следующую i1


    double dE_damping_acc = 0.0;   // потери на трение (накопленные)
    double dE_clip_acc = 0.0;   // потери на обрезание скорости

    double alpha_T_local = 1.0;  // локальный коэффициент для преобразования ΔE в ΔT

    int original_id = -1;  // stable particle index assigned at initialization, survives migration
};

#endif

