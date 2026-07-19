#pragma once
#ifndef BENCHMARK_IDENTITY_H
#define BENCHMARK_IDENTITY_H

#include "params.h"
#include "fixed_domain.h"
#include "ai_decision_gate.h"
#include <vector>
#include <string>
#include <fstream>
#include <sstream>
#include <cstring>

// ============================================================
// Controlled-benchmark identity checksums (Sections 6/7).
//
// Two configuration checksums, both FNV-1a (fixed_domain.h) over an
// explicit, ordered field list -- deterministic regardless of struct
// layout/padding/compiler, and independent of anything computed at runtime
// by the simulation itself:
//   - phase_configuration_checksum: every enable_phaseNN / enable_ai_*
//     flag (Section 7 "enabled phase flags").
//   - parameter_configuration_checksum: every RuntimeAIManager-controlled
//     tunable (see runtime_ai_manager.h ParamId), the shared decision
//     gate's default thresholds (ai_decision_gate.h), and the resolved
//     fixed-domain configuration (Section 7's "important optimization
//     parameters" / "RuntimeAIManager initial state" / "decision-gate
//     thresholds" / "fixed-domain configuration").
// Neither reads decision-gate or RuntimeAIManager RUNTIME state (there is
// none yet at the point this is computed -- before the simulation begins,
// per Section 7) -- only their fixed, compile-time-known configuration.
// ============================================================

inline uint64_t compute_phase_configuration_checksum(const Params& p) {
    std::vector<int64_t> v;
    auto add = [&](bool b) { v.push_back(b ? 1 : 0); };
    add(p.enable_hier_sync);
    add(p.enable_phase6b);
    add(p.enable_phase7);
    add(p.enable_phase8);
    add(p.enable_phase9);
    add(p.enable_phase10);
    add(p.enable_phase11);
    add(p.enable_phase12);
    add(p.enable_phase13);
    add(p.enable_phase14);
    add(p.enable_phase16);
    add(p.enable_phase17);
    add(p.enable_phase18);
    add(p.enable_phase18_prefetch);
    add(p.enable_phase18_budget);
    add(p.enable_phase18_compact);
    add(p.enable_phase18_reuse);
    add(p.enable_phase18_aggressiveness);
    add(p.enable_phase18_gate);
    add(p.enable_phase23);
    add(p.enable_phase24);
    add(p.enable_phase25);
    add(p.enable_phase26);
    add(p.enable_phase27);
    add(p.enable_phase29);
    add(p.enable_phase30);
    add(p.enable_phase31);
    add(p.enable_phase31b);
    add(p.enable_phase32);
    add(p.enable_phase33);
    add(p.enable_phase34);
    add(p.enable_phase35);
    add(p.enable_phase36);
    add(p.enable_phase37);
    add(p.enable_ai_memory);
    add(p.enable_ai_param_memory);
    return fnv1a_hash_i64(v);
}

inline uint64_t compute_parameter_configuration_checksum(const Params& p, const FixedDomainResolution& fd) {
    std::vector<int64_t> v;
    auto add_d = [&](double d) { int64_t bits; std::memcpy(&bits, &d, sizeof(bits)); v.push_back(bits); };
    auto add_i = [&](long long i) { v.push_back(static_cast<int64_t>(i)); };

    // RuntimeAIManager-controlled tunables (see runtime_ai_manager.h ParamId) --
    // same 22 fields the static write-audit (runtime_write_audit.ps1) tracks.
    add_i(p.phase29_max_interval);       add_i(p.phase29_min_interval);       add_d(p.phase29_safety_fraction);
    add_d(p.phase30_shrink_threshold);   add_d(p.phase30_expand_threshold);   add_d(p.phase30_safety_margin);
    add_d(p.phase30_min_fraction_multiple);
    add_i(p.phase31_horizon_steps);      add_d(p.phase31_latency_fraction);
    add_d(p.phase31b_confidence_threshold); add_i(p.phase31b_feedback_interval); add_d(p.phase31b_use_threshold);
    add_d(p.phase32_coarsen_threshold);  add_i(p.phase32_cooldown_windows);   add_i(p.phase32_refine_windows_req);
    add_d(p.phase32_confidence_min);     add_d(p.phase32_refine_threshold);
    add_i(p.phase31b_horizon_max);       add_i(p.phase31b_horizon_min);
    add_d(p.phase14_load_ratio_threshold);
    // Deliberately NOT included here: ParamId::Phase17Enabled/Phase18Enabled.
    // Although RuntimeAIManager routes them through the same generic
    // parameter channel as the tunables above (see runtime_ai_manager.h),
    // they are conceptually phase ENABLE FLAGS, not tuning values -- Section
    // 8 explicitly allows "AI phases enabled/disabled" to differ between a
    // baseline and an AI run, and enable_phase17/18 are already captured
    // (correctly, as an allowed-to-differ field) by
    // compute_phase_configuration_checksum() above. Including them here too
    // would make a baseline-vs-AI comparison spuriously fail on
    // parameter_configuration_checksum for a difference that is expected and
    // allowed, not a real physics/tuning-parameter mismatch.

    // Shared decision-gate default thresholds (ai_decision_gate.h) -- the
    // gate's fixed CONFIGURATION, not any per-run mutable state.
    AIDecisionGateConfig gate_cfg;
    add_d(gate_cfg.minimum_expected_gain);
    add_d(gate_cfg.minimum_recommendation_confidence);
    add_d(gate_cfg.minimum_classifier_confidence);
    add_i(gate_cfg.required_bottleneck_persistence);
    add_i(gate_cfg.switch_cooldown_windows);

    // Resolved fixed-domain configuration (Section 7).
    add_i(fd.valid ? 1 : 0);
    add_i(fd.requested_domains);
    add_i(fd.hex_q);
    add_i(fd.hex_r);
    add_i(fd.vertical_layers);

    return fnv1a_hash_i64(v);
}

// AI memory table checksum (Section 6): reads the CSV, strips a trailing \r
// per line (so identical logical content hashes the same regardless of
// platform line endings), and hashes only that normalized content -- never
// the file path or any timestamp (these CSVs have no timestamp column; the
// rule is enforced structurally by only ever hashing bytes read from the
// file itself, nothing else).
//
// Status is one of three CONTENT-derivable states:
//   absent     -- file does not exist.
//   cold_empty -- file exists but has no data rows past the header.
//   populated  -- file has at least one data row.
// The finer distinction Section 6 also asks for ("restored from snapshot"
// vs "learned from a prior run") is a WORKFLOW-level label -- both produce
// byte-identical "populated" files and are not distinguishable from content
// alone. The controlled-benchmark script (Section 11) tracks that
// distinction itself (by which pipeline stage produced/copied the file);
// this function honestly reports only what the bytes can prove.
enum class AiMemoryStatus { Absent, ColdEmpty, Populated };

inline const char* to_string(AiMemoryStatus s) {
    switch (s) {
        case AiMemoryStatus::Absent:    return "absent";
        case AiMemoryStatus::ColdEmpty: return "cold_empty";
        case AiMemoryStatus::Populated: return "populated";
    }
    return "unknown";
}

struct AiMemoryChecksum {
    AiMemoryStatus status    = AiMemoryStatus::Absent;
    uint64_t       checksum  = 0;
    int            data_rows = 0;
};

inline AiMemoryChecksum compute_ai_memory_checksum(const std::string& path) {
    AiMemoryChecksum out;
    std::ifstream f(path);
    if (!f.is_open()) {
        out.status = AiMemoryStatus::Absent;
        return out;
    }
    std::ostringstream normalized;
    std::string line;
    int line_no = 0;
    int rows = 0;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        normalized << line << '\n';
        if (line_no > 0 && !line.empty()) ++rows;  // line 0 is the CSV header
        ++line_no;
    }
    out.data_rows = rows;
    out.status    = (rows == 0) ? AiMemoryStatus::ColdEmpty : AiMemoryStatus::Populated;
    out.checksum  = fnv1a_hash_bytes(normalized.str());
    return out;
}

// Combines the three (or four, if a separate runtime-controller memory file
// exists) AI memory table checksums into the single
// ai_memory_snapshot_checksum= field CONTROLLED_BENCHMARK_IDENTITY reports.
inline uint64_t combine_ai_memory_checksums(const std::vector<AiMemoryChecksum>& parts) {
    std::vector<int64_t> v;
    for (const auto& c : parts) {
        v.push_back(static_cast<int64_t>(c.status));
        v.push_back(static_cast<int64_t>(c.checksum >> 32));
        v.push_back(static_cast<int64_t>(c.checksum & 0xFFFFFFFFULL));
    }
    return fnv1a_hash_i64(v);
}

#endif // BENCHMARK_IDENTITY_H
