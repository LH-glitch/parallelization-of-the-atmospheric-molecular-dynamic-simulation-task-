#pragma once
#ifndef RUNTIME_AI_MANAGER_H
#define RUNTIME_AI_MANAGER_H

// ============================================================
// RuntimeAIManager: single authoritative applier of runtime-controlled
// phase-enable flags and tunable parameters.
//
// Phase 33, Phase 34, Phase 36, Phase 37, and the legacy Phase 10 automation
// no longer write params.enable_phaseNN, the controlled tunable parameters,
// or the active combination mask directly. Each one instead builds a
// Recommendation and submits it here. RuntimeAIManager:
//   1. runs every recommendation through the existing shared decision gate
//      (ai_decision_gate.h -- rules are NOT duplicated here),
//   2. resolves conflicts between recommendations that touch the same phase
//      bit or parameter in the same window,
//   3. produces one deterministic DecisionPlan,
//   4. is the ONLY place that ever writes params.enable_phaseNN / the
//      controlled parameters / the active combo mask (see apply_decision_plan).
//
// MPI: rank 0's build_plan() result is authoritative. Callers (simulation.cpp)
// MPI_Bcast the serialized plan and MPI_Allreduce-validate that every rank
// received and will apply the identical plan -- see serialize_plan_ints/
// serialize_plan_doubles and simulation.cpp's sync_decision_plan().
// ============================================================

#include "ai_decision_gate.h"
#include <vector>
#include <array>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <algorithm>

// Phase16 is a distinct source from Phase10Legacy: Phase 16 is the strategy-
// conflict-resolution decision-maker (P12-vs-P14 arbitration) whose OUTCOME
// happens to be applied inside a Phase-10-gated block; Phase10Legacy is
// reserved for a phase's OWN net-benefit-driven automation of itself (e.g.
// Phase 14 tuning its own threshold, Phase 17/18 auto-disable). Keeping them
// separate preserves which decision-maker actually owns each recommendation
// in [RUNTIME_AI_RECOMMENDATION_RESULT]'s source= field.
enum class RecSource   { Phase33, Phase34, Phase36, Phase37, Phase10Legacy, Phase16 };
enum class RecCategory { PhaseToggle, ParameterChange, CombinationChange, Rollback, NoOp, LegacyAutomationRequest };
enum class RecAction   { None, Enable, Disable, SetValue, SwitchCombo, RollbackToLastGood };

inline const char* to_string(RecSource s) {
    switch (s) {
        case RecSource::Phase33:       return "phase33";
        case RecSource::Phase34:       return "phase34";
        case RecSource::Phase36:       return "phase36";
        case RecSource::Phase37:       return "phase37";
        case RecSource::Phase10Legacy: return "phase10_legacy";
        case RecSource::Phase16:       return "phase16";
    }
    return "unknown";
}
inline const char* to_string(RecCategory c) {
    switch (c) {
        case RecCategory::PhaseToggle:            return "PhaseToggle";
        case RecCategory::ParameterChange:         return "ParameterChange";
        case RecCategory::CombinationChange:       return "CombinationChange";
        case RecCategory::Rollback:                return "Rollback";
        case RecCategory::NoOp:                    return "NoOp";
        case RecCategory::LegacyAutomationRequest: return "LegacyAutomationRequest";
    }
    return "unknown";
}
inline const char* to_string(RecAction a) {
    switch (a) {
        case RecAction::None:               return "none";
        case RecAction::Enable:             return "enable";
        case RecAction::Disable:            return "disable";
        case RecAction::SetValue:           return "set_value";
        case RecAction::SwitchCombo:        return "switch_combo";
        case RecAction::RollbackToLastGood: return "rollback_to_last_good";
    }
    return "unknown";
}

// Fixed set of runtime-tunable parameter identifiers controlled by Phase 33
// (parameter-nudge actions 7-10), Phase 34 (16 learned candidates), and the
// legacy Phase 10/14/16/17/18 automation. This enum IS the authoritative
// allowlist the static audit (see runtime_write_audit.ps1) checks writes
// against -- any params.* write to one of these fields outside
// RuntimeAIManager::apply_decision_plan is flagged illegal. The audit script
// derives its parameter list directly from param_id_name() below rather than
// hardcoding a duplicate list, so a new ParamId is automatically covered.
enum class ParamId : int {
    Phase29MaxInterval = 0, Phase29MinInterval, Phase29SafetyFraction,
    Phase30ShrinkThreshold, Phase30ExpandThreshold, Phase30SafetyMargin, Phase30MinFractionMultiple,
    Phase31HorizonSteps, Phase31LatencyFraction,
    Phase31bConfidenceThreshold, Phase31bFeedbackInterval, Phase31bUseThreshold,
    Phase32CoarsenThreshold, Phase32CooldownWindows, Phase32RefineWindowsReq, Phase32ConfidenceMin,
    Phase32RefineThreshold,   // Phase 33 parameter-nudge actions 7/8
    Phase31bHorizonMax,       // Phase 33 parameter-nudge action 9
    Phase31bHorizonMin,       // Phase 33 parameter-nudge action 10
    // Legacy Phase 10 automation targets (phase17/phase18 enable flags). These
    // are NOT part of the Phase 36/37 10-bit combination mask (that mask's bit
    // layout is a fixed, backward-compatible format persisted to
    // ai_combo_table.csv -- see final report) so they ride the generic
    // param_ids/param_values channel instead, as boolean-valued (0.0/1.0)
    // "parameters" bound via ParamAccessor::bptr.
    Phase17Enabled,
    Phase18Enabled,
    // Phase 14's own trigger threshold. Previously written directly by two
    // separate legacy-automation sites: (1) Phase 16's P12-vs-P14 conflict
    // outcome (source=Phase16), (2) Phase 14's own net-benefit-driven Phase 10
    // automation (source=Phase10Legacy). See the RuntimeAIManager gap-closure
    // report for both write sites' history.
    Phase14LoadRatioThreshold,
    // Ghost-safety-forced-send improvement (see domain_decomposition.cpp
    // pack_outbound_ghosts / ghost_safety_ground_truth_needed). Bound so a future phase
    // MAY recommend it through the normal channel; no phase submits a recommendation for
    // it today — the controlled ghost-safety benchmark task keeps it fixed deliberately.
    GhostSafetyConfidenceSteps,
    Count
};
constexpr int PARAM_ID_COUNT = static_cast<int>(ParamId::Count);

inline const char* param_id_name(ParamId p) {
    static const char* const names[PARAM_ID_COUNT] = {
        "phase29_max_interval", "phase29_min_interval", "phase29_safety_fraction",
        "phase30_shrink_threshold", "phase30_expand_threshold", "phase30_safety_margin", "phase30_min_fraction_multiple",
        "phase31_horizon_steps", "phase31_latency_fraction",
        "phase31b_confidence_threshold", "phase31b_feedback_interval", "phase31b_use_threshold",
        "phase32_coarsen_threshold", "phase32_cooldown_windows", "phase32_refine_windows_req", "phase32_confidence_min",
        "phase32_refine_threshold", "phase31b_horizon_max", "phase31b_horizon_min",
        "phase17_enabled", "phase18_enabled",
        "phase14_load_ratio_threshold"
    };
    const int i = static_cast<int>(p);
    return (i >= 0 && i < PARAM_ID_COUNT) ? names[i] : "unknown";
}

struct Recommendation {
    int                   rec_id = -1;
    int                   window = 0;
    RecSource             source   = RecSource::Phase37;
    RecCategory           category = RecCategory::NoOp;
    RecAction             action   = RecAction::None;

    int                   target_phase_bit = -1;          // bit index 0-9 for PhaseToggle, -1 if n/a
    ParamId               target_param     = ParamId::Count;  // Count == n/a
    double                requested_value  = 0.0;
    double                previous_value   = 0.0;
    double                param_min = 0.0;
    double                param_max = 0.0;

    uint32_t              combo_mask      = 0;   // for CombinationChange: proposed final mask
    uint32_t              combo_prev_mask = 0;

    AIBottleneckCategory  selected_bottleneck    = AIBottleneckCategory::Unknown;
    double                classifier_confidence  = 0.0;
    double                expected_gain_raw        = 0.0;
    double                expected_gain_normalized = 0.0;
    AIExpectedGainUnit    expected_gain_unit       = AIExpectedGainUnit::Score;
    double                recommendation_confidence = 0.0;
    AIDecisionMode        decision_mode = AIDecisionMode::Exploitation;

    int   priority               = 0;      // lower value = resolved first / higher precedence at tie-break
    bool  dependencies_ok        = true;
    int   bottleneck_persistence = 0;      // snapshot at submission time
    bool  rollback_eligible      = false;
};

struct RecommendationResult {
    int               rec_id = -1;
    RecSource         source = RecSource::Phase37;
    RecCategory       category = RecCategory::NoOp;
    bool              accepted = false;
    AIRejectionReason gate_reason = AIRejectionReason::None;
    int               conflict_winner_id = -1;  // rec_id of the recommendation that won a conflict against this one (-1 = no conflict)
    double            expected_gain_normalized = 0.0;
    double            recommendation_confidence = 0.0;
    AIDecisionMode    decision_mode = AIDecisionMode::Exploitation;
    // Extra fields kept only so callers can still populate the Prompt-2
    // [AI_DECISION_GATE] per-window block from the manager's single gate
    // call, without evaluating the gate a second time.
    double            classifier_confidence  = 0.0;
    int               bottleneck_persistence = 0;
    int               cooldown_before        = 0;
    int               cooldown_after         = 0;
    // Also reporting-only (same rationale as above): lets callers distinguish
    // WHICH parameter/phase-bit/combo a result refers to without re-deriving
    // it from pending_snapshot by rec_id.
    ParamId           target_param     = ParamId::Count;
    int               target_phase_bit = -1;
};

static constexpr int RAI_MAX_RECS_PER_WINDOW = 16;

// Deterministic, fixed-layout final decision for one window. No owning
// strings; MPI-transportable via serialize_plan_ints()/serialize_plan_doubles().
struct DecisionPlan {
    int       window        = 0;
    long long plan_sequence = 0;

    int accepted_count = 0;
    int accepted_ids[RAI_MAX_RECS_PER_WINDOW]  = {0};
    int rejected_count = 0;
    int rejected_ids[RAI_MAX_RECS_PER_WINDOW]     = {0};
    int rejected_reasons[RAI_MAX_RECS_PER_WINDOW] = {0};  // AIRejectionReason as int, parallel to rejected_ids

    uint32_t final_combo_mask    = 0;
    uint32_t previous_combo_mask = 0;

    int    param_change_count = 0;
    int    param_ids[PARAM_ID_COUNT]    = {0};
    double param_values[PARAM_ID_COUNT] = {0.0};

    AIBottleneckCategory selected_bottleneck = AIBottleneckCategory::Unknown;
    AIDecisionMode        decision_mode        = AIDecisionMode::Exploitation;
    double    expected_gain  = 0.0;
    double    confidence     = 0.0;
    int       cooldown_after = 0;
    bool      rollback_target = false;
    uint64_t  decision_hash   = 0;
};

// ---- Fixed-size MPI payload -------------------------------------------------
constexpr int RAI_INT_PAYLOAD_SIZE =
    1 /*window*/ + 2 /*plan_sequence as 2x int32*/ +
    1 /*accepted_count*/ + RAI_MAX_RECS_PER_WINDOW /*accepted_ids*/ +
    1 /*rejected_count*/ + RAI_MAX_RECS_PER_WINDOW /*rejected_ids*/ + RAI_MAX_RECS_PER_WINDOW /*rejected_reasons*/ +
    1 /*final_combo_mask*/ + 1 /*previous_combo_mask*/ +
    1 /*param_change_count*/ + PARAM_ID_COUNT /*param_ids*/ +
    1 /*selected_bottleneck*/ + 1 /*decision_mode*/ + 1 /*cooldown_after*/ + 1 /*rollback_target*/ +
    2 /*decision_hash as 2x int32*/;
constexpr int RAI_DOUBLE_PAYLOAD_SIZE = PARAM_ID_COUNT /*param_values*/ + 1 /*expected_gain*/ + 1 /*confidence*/;

inline void serialize_plan_ints(const DecisionPlan& p, int64_t out[RAI_INT_PAYLOAD_SIZE]) {
    int k = 0;
    out[k++] = p.window;
    out[k++] = static_cast<int64_t>(p.plan_sequence >> 32);
    out[k++] = static_cast<int64_t>(p.plan_sequence & 0xFFFFFFFFLL);
    out[k++] = p.accepted_count;
    for (int i = 0; i < RAI_MAX_RECS_PER_WINDOW; ++i) out[k++] = p.accepted_ids[i];
    out[k++] = p.rejected_count;
    for (int i = 0; i < RAI_MAX_RECS_PER_WINDOW; ++i) out[k++] = p.rejected_ids[i];
    for (int i = 0; i < RAI_MAX_RECS_PER_WINDOW; ++i) out[k++] = p.rejected_reasons[i];
    out[k++] = static_cast<int64_t>(p.final_combo_mask);
    out[k++] = static_cast<int64_t>(p.previous_combo_mask);
    out[k++] = p.param_change_count;
    for (int i = 0; i < PARAM_ID_COUNT; ++i) out[k++] = p.param_ids[i];
    out[k++] = static_cast<int64_t>(p.selected_bottleneck);
    out[k++] = static_cast<int64_t>(p.decision_mode);
    out[k++] = p.cooldown_after;
    out[k++] = p.rollback_target ? 1 : 0;
    out[k++] = static_cast<int64_t>(p.decision_hash >> 32);
    out[k++] = static_cast<int64_t>(p.decision_hash & 0xFFFFFFFFULL);
}

inline void deserialize_plan_ints(const int64_t in[RAI_INT_PAYLOAD_SIZE], DecisionPlan& p) {
    int k = 0;
    p.window = static_cast<int>(in[k++]);
    const int64_t seq_hi = in[k++], seq_lo = in[k++];
    p.plan_sequence = (seq_hi << 32) | (seq_lo & 0xFFFFFFFFLL);
    p.accepted_count = static_cast<int>(in[k++]);
    for (int i = 0; i < RAI_MAX_RECS_PER_WINDOW; ++i) p.accepted_ids[i] = static_cast<int>(in[k++]);
    p.rejected_count = static_cast<int>(in[k++]);
    for (int i = 0; i < RAI_MAX_RECS_PER_WINDOW; ++i) p.rejected_ids[i] = static_cast<int>(in[k++]);
    for (int i = 0; i < RAI_MAX_RECS_PER_WINDOW; ++i) p.rejected_reasons[i] = static_cast<int>(in[k++]);
    p.final_combo_mask    = static_cast<uint32_t>(in[k++]);
    p.previous_combo_mask = static_cast<uint32_t>(in[k++]);
    p.param_change_count  = static_cast<int>(in[k++]);
    for (int i = 0; i < PARAM_ID_COUNT; ++i) p.param_ids[i] = static_cast<int>(in[k++]);
    p.selected_bottleneck = static_cast<AIBottleneckCategory>(in[k++]);
    p.decision_mode        = static_cast<AIDecisionMode>(in[k++]);
    p.cooldown_after       = static_cast<int>(in[k++]);
    p.rollback_target      = (in[k++] != 0);
    const int64_t hash_hi = in[k++], hash_lo = in[k++];
    p.decision_hash = (static_cast<uint64_t>(hash_hi) << 32) | (static_cast<uint64_t>(hash_lo) & 0xFFFFFFFFULL);
}

inline void serialize_plan_doubles(const DecisionPlan& p, double out[RAI_DOUBLE_PAYLOAD_SIZE]) {
    int k = 0;
    for (int i = 0; i < PARAM_ID_COUNT; ++i) out[k++] = p.param_values[i];
    out[k++] = p.expected_gain;
    out[k++] = p.confidence;
}
inline void deserialize_plan_doubles(const double in[RAI_DOUBLE_PAYLOAD_SIZE], DecisionPlan& p) {
    int k = 0;
    for (int i = 0; i < PARAM_ID_COUNT; ++i) p.param_values[i] = in[k++];
    p.expected_gain = in[k++];
    p.confidence    = in[k++];
}

// FNV-1a over the plan's fixed int payload -- deterministic, identical inputs
// on every rank (post-Bcast) always produce the identical hash, which is
// exactly what "decision hash identical across ranks" verifies.
inline uint64_t compute_decision_hash(const DecisionPlan& p) {
    int64_t ints[RAI_INT_PAYLOAD_SIZE];
    serialize_plan_ints(p, ints);
    // serialize_plan_ints() embeds p.decision_hash itself (so the plan's
    // already-computed hash travels along with everything else over
    // MPI_Bcast) -- but that means it must NOT feed into the hash currently
    // being computed, or the hash could never reproduce itself on recompute
    // (e.g. sync_decision_plan() recomputing a hash for comparison from a
    // plan that already has a decision_hash set from an earlier
    // compute_decision_hash() call would get a DIFFERENT value every time,
    // even for byte-identical content, permanently reporting a rank
    // mismatch). Zero the two decision_hash slots (always the last two
    // entries -- see serialize_plan_ints) before hashing so the result is a
    // pure function of the plan's actual decision content.
    ints[RAI_INT_PAYLOAD_SIZE - 2] = 0;
    ints[RAI_INT_PAYLOAD_SIZE - 1] = 0;
    uint64_t h = 1469598103934665603ULL;  // FNV offset basis
    const unsigned char* bytes = reinterpret_cast<const unsigned char*>(ints);
    for (size_t i = 0; i < sizeof(ints); ++i) {
        h ^= bytes[i];
        h *= 1099511628211ULL;  // FNV prime
    }
    return h;
}

// Maps a controlled parameter to the combo bit of the phase it tunes, so the
// shared gate's bottleneck-relevance check (relevant_phase_bits_for_bottleneck
// in ai_decision_gate.h) has something meaningful to compare against for
// ParameterChange recommendations -- without this, every ParameterChange's
// target_phase_bits would default to 0, and
// "(relevant_bits & target_phase_bits) == 0" would reject EVERY exploitation-
// mode ParameterChange regardless of bottleneck (see final report). Returns
// -1 for parameters with no natural single-phase owner (currently none, but
// kept for extensibility); callers should treat -1 as "no relevance
// constraint" rather than "never relevant".
inline int phase_bit_for_param(ParamId id) {
    switch (id) {
        case ParamId::Phase29MaxInterval:
        case ParamId::Phase29MinInterval:
        case ParamId::Phase29SafetyFraction:
            return 4;  // BIT29
        case ParamId::Phase30ShrinkThreshold:
        case ParamId::Phase30ExpandThreshold:
        case ParamId::Phase30SafetyMargin:
        case ParamId::Phase30MinFractionMultiple:
            return 5;  // BIT30
        case ParamId::Phase31HorizonSteps:
        case ParamId::Phase31LatencyFraction:
            return 6;  // BIT31
        case ParamId::Phase31bConfidenceThreshold:
        case ParamId::Phase31bFeedbackInterval:
        case ParamId::Phase31bUseThreshold:
        case ParamId::Phase31bHorizonMax:
        case ParamId::Phase31bHorizonMin:
            return 7;  // BIT31B
        case ParamId::Phase32CoarsenThreshold:
        case ParamId::Phase32CooldownWindows:
        case ParamId::Phase32RefineWindowsReq:
        case ParamId::Phase32ConfidenceMin:
        case ParamId::Phase32RefineThreshold:
            return 8;  // BIT32
        default:
            return -1;  // Phase17Enabled/Phase18Enabled: not part of the combo mask at all
    }
}

// ---- Source priority (final tie-breaker only; see RuntimeAIManager::resolve_conflicts) ----
// Lower number = higher priority. This is a STABLE, DOCUMENTED order used only
// after safety rollback / dependency / gain / exploration / confidence have
// all failed to distinguish two conflicting recommendations -- never used as
// the primary decision rule, and never influenced by array order or MPI rank.
inline int source_priority(RecSource s) {
    switch (s) {
        case RecSource::Phase37:       return 0;  // newest, most context (bottleneck+combo history)
        case RecSource::Phase33:       return 1;  // Q-learning, direct state/action mapping
        case RecSource::Phase10Legacy: return 2;  // legacy automation, narrowest scope
        case RecSource::Phase16:       return 3;  // legacy automation, narrowest scope (P12-vs-P14 conflict outcome)
        case RecSource::Phase34:       return 4;  // parameter-only, no phase-toggle authority
        case RecSource::Phase36:       return 5;  // advisory/cross-run only, never live in current architecture
    }
    return 99;
}

struct ManagerStats {
    long long plans_created   = 0;
    long long plans_broadcast = 0;
    long long plans_applied   = 0;
    long long rollbacks_created = 0;
    long long recommendations_received = 0;
    long long recommendations_accepted = 0;
    long long recommendations_rejected = 0;
    long long conflicts_detected = 0;
    long long conflicts_resolved = 0;
    long long illegal_runtime_flag_writes = 0;      // always 0 by construction; see report
    long long illegal_runtime_parameter_writes = 0; // always 0 by construction; see report
    long long duplicate_applications = 0;
    // Task 7 forensic audit: rank_consistency_failures now counts only REAL
    // synchronization defects -- a rank's RECEIVED broadcast plan hash failing
    // to reproduce on recompute (serialization/Bcast corruption), or a rank's
    // POST-APPLY controlled state (phase flags + parameters + combo mask)
    // failing to match rank 0's -- proven via reproduction + full pipeline
    // tracing ([RUNTIME_AI_CONSISTENCY_TRACE]) to be the only failure modes
    // that would actually indicate the manager is broken. It previously also
    // counted a rank's own LOCAL, pre-broadcast recommendation differing from
    // rank 0's -- proven (13/13 reproduced instances, zero exceptions) to be
    // an expected, benign consequence of per-rank timing-derived classifier
    // inputs (see local_recommendation_disagreement_count below), not a
    // correctness problem: the plan actually applied is always rank 0's
    // broadcast plan, identical on every rank regardless of this local
    // disagreement. See Task 7 report, Problem A.
    long long rank_consistency_failures = 0;
    // The two failure modes rank_consistency_failures is the union of, kept
    // separately so both can be reported independently (Task 7,
    // received_plan_consistency / applied_state_consistency markers).
    long long received_plan_consistency_failures = 0; // Bcast/serialization round-trip did not reproduce its own hash
    long long applied_state_consistency_failures = 0; // post-apply controlled state differed from rank 0's
    // Benign, non-gating: counts windows where THIS rank's own local,
    // pre-broadcast recommendation differed from rank 0's (see above). Does
    // NOT feed rai_validation/ai_gate_validation -- local timing-driven
    // disagreement is expected, not a defect.
    long long local_recommendation_disagreement_count = 0;
};

// One accessor per controlled parameter, bound to the owning Simulation's
// Params fields at construction time (type-erased raw pointers, same idiom
// Phase 34's pre-refactor code already used -- keeps this header decoupled
// from params.h).
struct ParamAccessor {
    ParamId id = ParamId::Count;
    bool    is_int  = false;
    bool    is_bool = false;   // legacy Phase 10 enable-flag targets (see ParamId::Phase17Enabled/Phase18Enabled)
    double* dptr = nullptr;
    int*    iptr = nullptr;
    bool*   bptr = nullptr;
    double  min_v = 0.0;
    double  max_v = 0.0;

    double read() const {
        if (is_bool) return *bptr ? 1.0 : 0.0;
        return is_int ? static_cast<double>(*iptr) : *dptr;
    }
    void   write(double v) const {
        if (is_bool)     *bptr = (v >= 0.5);
        else if (is_int) *iptr = static_cast<int>(std::lround(v));
        else              *dptr = v;
    }
};

class RuntimeAIManager {
public:
    void bind_phase_flag(int bit_index, bool* ptr) { phase_flag_ptrs_[bit_index] = ptr; }
    void bind_param(const ParamAccessor& acc)       { accessors_[static_cast<int>(acc.id)] = acc; }
    void bind_combo_state(uint32_t* ptr)             { combo_state_ptr_ = ptr; }

    // Exposes a bound parameter's [min,max] and current value so callers
    // building a Recommendation (e.g. Phase 34) don't have to re-derive or
    // duplicate the bounds already given to bind_param() at construction time.
    bool get_param_bounds(ParamId id, double& lo, double& hi) const {
        const int i = static_cast<int>(id);
        if (i < 0 || i >= PARAM_ID_COUNT || accessors_[i].id == ParamId::Count) return false;
        lo = accessors_[i].min_v; hi = accessors_[i].max_v;
        return true;
    }
    double get_param_value(ParamId id) const {
        const int i = static_cast<int>(id);
        if (i < 0 || i >= PARAM_ID_COUNT || accessors_[i].id == ParamId::Count) return 0.0;
        return accessors_[i].read();
    }

    int submit(Recommendation rec) {
        rec.rec_id = next_id_++;
        pending_.push_back(rec);
        ++stats.recommendations_received;
        return rec.rec_id;
    }
    bool has_pending() const { return !pending_.empty(); }
    void clear_pending() { pending_.clear(); }
    const std::vector<Recommendation>& pending() const { return pending_; }

    // Evaluates every pending recommendation through the shared gate, resolves
    // conflicts deterministically, and returns one final plan. Pure function
    // with respect to phase/parameter state (does not apply anything) --
    // apply_decision_plan() is the only mutator. Safe to call identically on
    // every rank (same gate rules, same deterministic tie-breaks); callers
    // still MPI_Bcast the result from rank 0 as the authoritative copy (see
    // simulation.cpp's sync_decision_plan()).
    DecisionPlan build_plan(int window, long long plan_sequence,
                             AIDecisionGateState& gate_state,
                             const AIDecisionGateConfig& gate_cfg) {
        DecisionPlan plan;
        plan.window        = window;
        plan.plan_sequence = plan_sequence;
        plan.previous_combo_mask = combo_state_ptr_ ? *combo_state_ptr_ : 0;
        plan.final_combo_mask    = plan.previous_combo_mask;

        last_results_.clear();
        ++stats.plans_created;

        // Deduplicate: recommendations with identical (category, target_phase_bit,
        // target_param, action, requested_value) are treated as one -- only the
        // first (lowest rec_id, i.e. earliest submitted) is evaluated.
        std::vector<const Recommendation*> unique_recs;
        for (const auto& r : pending_) {
            bool dup = false;
            for (const auto* u : unique_recs) {
                if (u->category == r.category && u->target_phase_bit == r.target_phase_bit &&
                    u->target_param == r.target_param && u->action == r.action &&
                    std::abs(u->requested_value - r.requested_value) < 1e-12) { dup = true; break; }
            }
            if (!dup) unique_recs.push_back(&r);
        }

        // Evaluate every unique recommendation through the shared gate first
        // (independent of conflicts), in a fixed, deterministic order (by
        // rec_id, i.e. submission order -- never MPI rank or array-storage
        // order, both of which are already deterministic here since all
        // ranks submit the same recommendations from the same global state).
        std::vector<const Recommendation*> ordered = unique_recs;
        std::sort(ordered.begin(), ordered.end(),
                  [](const Recommendation* a, const Recommendation* b) { return a->rec_id < b->rec_id; });

        // cooldown_remaining is snapshotted here and restored before EVERY
        // recommendation's gate call below. Without this, a batch of several
        // recommendations submitted in the SAME window (e.g. Phase 34 submits
        // up to 16 ParameterChange recommendations in one init-time batch)
        // would see the gate's own accept-side-effect
        // ("cooldown_remaining = switch_cooldown_windows" on an accepted
        // exploration/exploitation) from the FIRST recommendation leak into
        // the SECOND recommendation's check within the SAME build_plan() call,
        // rejecting almost the entire batch with CooldownActive even though
        // no real time has passed. Every recommendation in this window is
        // instead judged against the cooldown value AS OF THE START of this
        // window (fair, order-independent); the persisted cooldown_remaining
        // afterward is the MAX cooldown any single recommendation this window
        // would have produced, so a genuine switch-triggered cooldown still
        // takes effect for future windows exactly as before. Per-recommendation
        // counters (recommendations_evaluated, accepted_switches, etc.) still
        // update normally since evaluate_ai_decision_gate() is still called
        // once per recommendation, unmodified.
        const int cooldown_at_window_start = gate_state.cooldown_remaining;

        struct Evaluated { const Recommendation* rec; AIDecisionGateOutput out; bool gate_accept; };
        std::vector<Evaluated> evals;
        evals.reserve(ordered.size());
        int max_cooldown_after = cooldown_at_window_start;
        for (const auto* r : ordered) {
            AIDecisionGateInput gin;
            gin.source_phase      = AIDecisionSourcePhase::Phase37;  // gate only distinguishes Phase37 vs others internally for logging; category below carries the real source
            gin.decision_mode     = r->decision_mode;
            gin.is_noop           = (r->category == RecCategory::NoOp);
            gin.is_rollback       = (r->category == RecCategory::Rollback);
            gin.expected_gain_raw  = r->expected_gain_raw;
            gin.expected_gain_unit = r->expected_gain_unit;
            gin.recommendation_confidence = r->recommendation_confidence;
            gin.selected_bottleneck  = r->selected_bottleneck;
            gin.classifier_confidence = r->classifier_confidence;
            gin.classifier_validation = true;
            if (r->target_phase_bit >= 0) {
                gin.target_phase_bits = (1u << r->target_phase_bit);
            } else if (r->category == RecCategory::ParameterChange || r->category == RecCategory::LegacyAutomationRequest) {
                // See phase_bit_for_param(): a ParameterChange has no combo_mask/
                // combo_prev_mask of its own, so map it to its owning phase's
                // bit instead of defaulting to 0 (which would make it look
                // "irrelevant" to every bottleneck and block every exploitation-
                // mode parameter nudge). -1 (no natural owner) means "don't
                // constrain by bottleneck relevance" rather than "never relevant".
                const int pbit = phase_bit_for_param(r->target_param);
                gin.target_phase_bits = (pbit >= 0) ? (1u << pbit) : 0xFFFFFFFFu;
            } else {
                gin.target_phase_bits = r->combo_mask ^ r->combo_prev_mask;
            }
            gin.dependencies_ok   = r->dependencies_ok;

            gate_state.cooldown_remaining = cooldown_at_window_start;
            AIDecisionGateOutput gout = evaluate_ai_decision_gate(gin, gate_state, gate_cfg);
            evals.push_back({ r, gout, gout.gate_result == AIGateResult::Accept });
            max_cooldown_after = std::max(max_cooldown_after, gout.cooldown_after);
        }
        gate_state.cooldown_remaining = max_cooldown_after;

        // Conflict resolution: two evaluated, gate-accepted recommendations
        // conflict if they target the same phase bit or the same parameter.
        // Priority order (see task spec / final report):
        //   1. safety rollback / mandatory dependency correction
        //   2. accepted exploitation with the highest normalized expected gain
        //   3. accepted exploration
        //   4. higher recommendation_confidence
        //   5. source_priority() as the final, documented tie-breaker
        std::vector<bool> loses(evals.size(), false);
        std::vector<int>  winner_of(evals.size(), -1);
        for (size_t i = 0; i < evals.size(); ++i) {
            if (!evals[i].gate_accept || loses[i]) continue;
            for (size_t j = i + 1; j < evals.size(); ++j) {
                if (!evals[j].gate_accept || loses[j]) continue;
                const bool same_phase = (evals[i].rec->target_phase_bit >= 0 &&
                                          evals[i].rec->target_phase_bit == evals[j].rec->target_phase_bit);
                const bool same_param = (evals[i].rec->target_param != ParamId::Count &&
                                          evals[i].rec->target_param == evals[j].rec->target_param);
                if (!same_phase && !same_param) continue;

                ++stats.conflicts_detected;
                const Recommendation& a = *evals[i].rec;
                const Recommendation& b = *evals[j].rec;
                int winner = -1;  // index into evals: i or j
                if (a.category == RecCategory::Rollback && b.category != RecCategory::Rollback) winner = static_cast<int>(i);
                else if (b.category == RecCategory::Rollback && a.category != RecCategory::Rollback) winner = static_cast<int>(j);
                else if (!a.dependencies_ok && b.dependencies_ok) winner = static_cast<int>(j);
                else if (!b.dependencies_ok && a.dependencies_ok) winner = static_cast<int>(i);
                else if (a.decision_mode == AIDecisionMode::Exploitation && b.decision_mode != AIDecisionMode::Exploitation) winner = static_cast<int>(i);
                else if (b.decision_mode == AIDecisionMode::Exploitation && a.decision_mode != AIDecisionMode::Exploitation) winner = static_cast<int>(j);
                else if (a.decision_mode == AIDecisionMode::Exploitation && b.decision_mode == AIDecisionMode::Exploitation) {
                    // both exploitation: highest normalized expected gain wins
                    if (std::abs(evals[i].out.expected_gain_normalized - evals[j].out.expected_gain_normalized) > 1e-12)
                        winner = (evals[i].out.expected_gain_normalized > evals[j].out.expected_gain_normalized) ? static_cast<int>(i) : static_cast<int>(j);
                }
                if (winner < 0 && std::abs(a.recommendation_confidence - b.recommendation_confidence) > 1e-9)
                    winner = (a.recommendation_confidence > b.recommendation_confidence) ? static_cast<int>(i) : static_cast<int>(j);
                if (winner < 0)
                    winner = (source_priority(a.source) <= source_priority(b.source)) ? static_cast<int>(i) : static_cast<int>(j);

                const int loser = (winner == static_cast<int>(i)) ? static_cast<int>(j) : static_cast<int>(i);
                loses[loser] = true;
                winner_of[loser] = evals[winner].rec->rec_id;
                ++stats.conflicts_resolved;
            }
        }

        // Build results + plan contents from whatever survived (gate-accepted
        // AND did not lose a conflict).
        uint32_t working_combo = plan.previous_combo_mask;
        for (size_t i = 0; i < evals.size(); ++i) {
            const Recommendation& r = *evals[i].rec;
            RecommendationResult res;
            res.rec_id   = r.rec_id;
            res.source   = r.source;
            res.category = r.category;
            res.expected_gain_normalized = evals[i].out.expected_gain_normalized;
            res.recommendation_confidence = r.recommendation_confidence;
            res.decision_mode = r.decision_mode;
            res.classifier_confidence  = r.classifier_confidence;
            res.bottleneck_persistence = evals[i].out.bottleneck_persistence;
            res.cooldown_before        = evals[i].out.cooldown_before;
            res.cooldown_after         = evals[i].out.cooldown_after;
            res.target_param           = r.target_param;
            res.target_phase_bit       = r.target_phase_bit;

            const bool final_accept = evals[i].gate_accept && !loses[i];
            res.accepted    = final_accept;
            res.gate_reason = evals[i].out.rejection_reason;
            res.conflict_winner_id = loses[i] ? winner_of[i] : -1;

            if (final_accept) {
                ++stats.recommendations_accepted;
                if (plan.accepted_count < RAI_MAX_RECS_PER_WINDOW) plan.accepted_ids[plan.accepted_count++] = r.rec_id;

                if (r.category == RecCategory::PhaseToggle && r.target_phase_bit >= 0) {
                    if (r.action == RecAction::Enable)  working_combo |=  (1u << r.target_phase_bit);
                    if (r.action == RecAction::Disable) working_combo &= ~(1u << r.target_phase_bit);
                } else if (r.category == RecCategory::CombinationChange || r.category == RecCategory::Rollback) {
                    working_combo = r.combo_mask;
                    plan.rollback_target = (r.category == RecCategory::Rollback);
                } else if ((r.category == RecCategory::ParameterChange || r.category == RecCategory::LegacyAutomationRequest)
                           && r.target_param != ParamId::Count) {
                    // Legacy Phase 10 targets (phase17/phase18 enable flags) ride
                    // this same generic param_ids/param_values channel as
                    // boolean-valued (0.0/1.0) parameters -- see ParamId::Phase17Enabled
                    // /Phase18Enabled and ParamAccessor::is_bool. They are
                    // deliberately NOT folded into working_combo/final_combo_mask:
                    // that mask is the fixed, backward-compatible Phase 36/37
                    // 10-bit layout persisted to ai_combo_table.csv, and phase17/18
                    // were never part of it.
                    if (plan.param_change_count < PARAM_ID_COUNT) {
                        double bounded = r.requested_value;
                        if (bounded < r.param_min) bounded = r.param_min;
                        if (bounded > r.param_max) bounded = r.param_max;
                        plan.param_ids[plan.param_change_count]   = static_cast<int>(r.target_param);
                        plan.param_values[plan.param_change_count] = bounded;
                        ++plan.param_change_count;
                    }
                } else if (r.category == RecCategory::LegacyAutomationRequest && r.target_phase_bit >= 0) {
                    // Reserved fallback for any future legacy target that IS part
                    // of the 10-bit combo mask; unused by the current phase17/18
                    // conversion (both use target_param above instead).
                    if (r.action == RecAction::Enable)  working_combo |=  (1u << r.target_phase_bit);
                    if (r.action == RecAction::Disable) working_combo &= ~(1u << r.target_phase_bit);
                }
                if (evals[i].out.expected_gain_normalized > plan.expected_gain) {
                    plan.expected_gain = evals[i].out.expected_gain_normalized;
                    plan.confidence    = r.recommendation_confidence;
                    plan.decision_mode = r.decision_mode;
                }
                if (r.selected_bottleneck != AIBottleneckCategory::Unknown)
                    plan.selected_bottleneck = r.selected_bottleneck;
            } else {
                ++stats.recommendations_rejected;
                if (plan.rejected_count < RAI_MAX_RECS_PER_WINDOW) {
                    plan.rejected_ids[plan.rejected_count]     = r.rec_id;
                    plan.rejected_reasons[plan.rejected_count] = static_cast<int>(res.gate_reason);
                    ++plan.rejected_count;
                }
            }
            last_results_.push_back(res);
        }

        plan.final_combo_mask = working_combo;
        plan.cooldown_after   = gate_state.cooldown_remaining;
        plan.decision_hash    = compute_decision_hash(plan);
        return plan;
    }

    const std::vector<RecommendationResult>& last_results() const { return last_results_; }

    // ---- The ONLY function allowed to mutate runtime-controlled state. ----
    // Guards against re-applying the same plan_sequence twice (duplicate
    // application). Returns true if this call actually applied the plan.
    bool apply_decision_plan(const DecisionPlan& plan) {
        if (plan.plan_sequence == last_applied_sequence_) {
            ++stats.duplicate_applications;
            return false;
        }
        if (combo_state_ptr_) {
            *combo_state_ptr_ = plan.final_combo_mask;
            for (int bit = 0; bit < 10; ++bit)
                if (phase_flag_ptrs_[bit]) *phase_flag_ptrs_[bit] = (plan.final_combo_mask & (1u << bit)) != 0;
        }
        for (int i = 0; i < plan.param_change_count; ++i) {
            const int pid = plan.param_ids[i];
            if (pid >= 0 && pid < PARAM_ID_COUNT && accessors_[pid].id != ParamId::Count)
                accessors_[pid].write(plan.param_values[i]);
        }
        last_applied_sequence_ = plan.plan_sequence;
        ++stats.plans_applied;
        return true;
    }

    long long last_applied_sequence() const { return last_applied_sequence_; }

    ManagerStats stats;

private:
    std::vector<Recommendation> pending_;
    std::vector<RecommendationResult> last_results_;
    std::array<ParamAccessor, PARAM_ID_COUNT> accessors_{};
    std::array<bool*, 10> phase_flag_ptrs_{};
    uint32_t* combo_state_ptr_ = nullptr;
    int next_id_ = 0;
    long long last_applied_sequence_ = -1;
};

#endif // RUNTIME_AI_MANAGER_H
