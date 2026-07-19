#pragma once
#ifndef AI_DECISION_GATE_H
#define AI_DECISION_GATE_H

// ============================================================
// Shared AI Decision Safety Gate
//
// One reusable gate, evaluated by every runtime AI decision point that can
// apply a phase-enable/disable or combination change (currently: Phase 33's
// Q-learning actions and Phase 37's SWITCH_COMBO), before that change is
// actually written to params.enable_phaseNN. This gate is READ-ONLY with
// respect to reward formulas, Q-values, and physics: it only decides whether
// an ALREADY-COMPUTED recommendation may be applied. It never changes how
// that recommendation was derived.
//
// Root problem this fixes: Phase 37 could apply SWITCH_COMBO purely because
// its own combo-table lookup found a historically-better average reward, with
// no check that expected_gain was actually positive, that the recommendation
// or classifier confidence was high enough, that the bottleneck it would
// address had persisted, or that a switch hadn't just happened. Phase 33 had
// the analogous gap for its own enable/disable actions.
// ============================================================

#include <string>
#include <cstdint>
#include <algorithm>
#include <cmath>

enum class AIDecisionSourcePhase { Phase33, Phase36, Phase37 };
enum class AIDecisionMode        { Exploration, Exploitation };
enum class AIExpectedGainUnit    { Fraction, Percent, Seconds, Score };
enum class AIBottleneckCategory  { GhostComm, Migration, Synchronization, Computation, LoadImbalance, Balanced, Unknown };
enum class AIGateResult          { Accept, Reject };
enum class AIRejectionReason {
    None = 0,
    NonPositiveExpectedGain,
    BelowMinimumGain,
    LowRecommendationConfidence,
    LowClassifierConfidence,
    InsufficientBottleneckPersistence,
    CooldownActive,
    DependencyNotSatisfied,
    StrategyNotRelevantToBottleneck
};

inline const char* to_string(AIDecisionSourcePhase p) {
    switch (p) {
        case AIDecisionSourcePhase::Phase33: return "phase33";
        case AIDecisionSourcePhase::Phase36: return "phase36";
        case AIDecisionSourcePhase::Phase37: return "phase37";
    }
    return "unknown";
}
inline const char* to_string(AIDecisionMode m) {
    return (m == AIDecisionMode::Exploration) ? "exploration" : "exploitation";
}
inline const char* to_string(AIExpectedGainUnit u) {
    switch (u) {
        case AIExpectedGainUnit::Fraction: return "fraction";
        case AIExpectedGainUnit::Percent:  return "percent";
        case AIExpectedGainUnit::Seconds:  return "seconds";
        case AIExpectedGainUnit::Score:    return "score";
    }
    return "unknown";
}
inline const char* to_string(AIBottleneckCategory b) {
    switch (b) {
        case AIBottleneckCategory::GhostComm:       return "ghost_comm";
        case AIBottleneckCategory::Migration:       return "migration";
        case AIBottleneckCategory::Synchronization: return "synchronization";
        case AIBottleneckCategory::Computation:     return "computation";
        case AIBottleneckCategory::LoadImbalance:   return "load_imbalance";
        case AIBottleneckCategory::Balanced:        return "balanced";
        default: return "unknown";
    }
}
inline const char* to_string(AIRejectionReason r) {
    switch (r) {
        case AIRejectionReason::None:                              return "none";
        case AIRejectionReason::NonPositiveExpectedGain:           return "non_positive_expected_gain";
        case AIRejectionReason::BelowMinimumGain:                  return "below_minimum_gain";
        case AIRejectionReason::LowRecommendationConfidence:       return "low_recommendation_confidence";
        case AIRejectionReason::LowClassifierConfidence:           return "low_classifier_confidence";
        case AIRejectionReason::InsufficientBottleneckPersistence: return "insufficient_bottleneck_persistence";
        case AIRejectionReason::CooldownActive:                    return "cooldown_active";
        case AIRejectionReason::DependencyNotSatisfied:            return "dependency_not_satisfied";
        case AIRejectionReason::StrategyNotRelevantToBottleneck:   return "strategy_not_relevant_to_bottleneck";
    }
    return "unknown";
}

inline AIBottleneckCategory bottleneck_from_string(const std::string& s) {
    if (s == "ghost_comm")      return AIBottleneckCategory::GhostComm;
    if (s == "migration")       return AIBottleneckCategory::Migration;
    if (s == "synchronization") return AIBottleneckCategory::Synchronization;
    if (s == "computation")     return AIBottleneckCategory::Computation;
    if (s == "load_imbalance")  return AIBottleneckCategory::LoadImbalance;
    if (s == "balanced")        return AIBottleneckCategory::Balanced;
    return AIBottleneckCategory::Unknown;
}

// ---- Centralized bottleneck -> relevant-controllable-phase-bit mapping ----
// Bit assignments match the EXISTING Phase 36/37 combo mask (see
// ConsoleApplication1.cpp Phase 36 block / simulation.cpp Phase 37 block):
//   bit0=Phase8 bit1=Phase12 bit2=Phase23 bit3=Phase27 bit4=Phase29
//   bit5=Phase30 bit6=Phase31 bit7=Phase31B bit8=Phase32 bit9=Phase35
// No new strategies are introduced here -- only a relevance grouping over
// the phases Phase 33/37 can already toggle.
//
// Synchronization and Computation intentionally map to NO bits: none of the
// ten controllable phases target sync time or force-compute time directly
// (they only affect ghost exchange, migration, and topology). A switch
// attempted while sync- or force-bound is therefore correctly rejected as
// not relevant, rather than papering over the gap with an invented mapping.
inline uint32_t relevant_phase_bits_for_bottleneck(AIBottleneckCategory b) {
    constexpr uint32_t BIT8   = 1u << 0;
    constexpr uint32_t BIT12  = 1u << 1;
    constexpr uint32_t BIT23  = 1u << 2;
    constexpr uint32_t BIT27  = 1u << 3;
    constexpr uint32_t BIT29  = 1u << 4;
    constexpr uint32_t BIT30  = 1u << 5;
    constexpr uint32_t BIT31  = 1u << 6;
    constexpr uint32_t BIT31B = 1u << 7;
    constexpr uint32_t BIT32  = 1u << 8;
    constexpr uint32_t BIT35  = 1u << 9;
    switch (b) {
        // ghost_comm: adaptive ghost fraction (8), adaptive ghost regions (23),
        // adaptive ghost scheduling (29), adaptive ghost region size (30),
        // non-blocking ghost overlap (35).
        case AIBottleneckCategory::GhostComm:
            return BIT8 | BIT23 | BIT29 | BIT30 | BIT35;
        // migration: real workload redistribution (12), adaptive hex topology (27),
        // predictive migration (31), adaptive Gaussian predictive migration (31B).
        case AIBottleneckCategory::Migration:
            return BIT12 | BIT27 | BIT31 | BIT31B;
        // load_imbalance: real workload redistribution (12) directly rebalances load.
        case AIBottleneckCategory::LoadImbalance:
            return BIT12;
        // synchronization, computation, balanced, unknown: no controllable phase
        // among 8/12/23/27/29/30/31/31B/32/35 targets these directly.
        default:
            return 0u;
    }
}

// Phase 33's four controllable single-phase actions (ENABLE/DISABLE
// P29/P31B/P32, ENABLE_P12) map onto the same bit assignments above.
inline uint32_t phase_bit_for_phase33_target(const std::string& target) {
    if (target == "phase12")  return 1u << 1;
    if (target == "phase29")  return 1u << 4;
    if (target == "phase31b") return 1u << 7;
    if (target == "phase32")  return 1u << 8;
    return 0u;
}

struct AIDecisionGateConfig {
    double minimum_expected_gain             = 0.02;  // normalized, fractional-improvement equivalent (2%)
    double minimum_recommendation_confidence = 0.75;
    double minimum_classifier_confidence      = 0.20;
    int    required_bottleneck_persistence    = 3;     // consecutive windows
    int    switch_cooldown_windows            = 4;
};

struct AIDecisionGateInput {
    AIDecisionSourcePhase source_phase  = AIDecisionSourcePhase::Phase37;
    AIDecisionMode        decision_mode = AIDecisionMode::Exploitation;
    bool   is_noop     = false;  // true for NOOP / no-change recommendations
    bool   is_rollback = false;  // true for a safety rollback -- always allowed, never gated on gain

    double             expected_gain_raw  = 0.0;
    AIExpectedGainUnit expected_gain_unit = AIExpectedGainUnit::Score;
    double             reference_runtime_s = 0.0;  // needed only to normalize a Seconds gain

    double recommendation_confidence = 0.0;  // 0..1, source phase's own confidence in the action
    AIBottleneckCategory selected_bottleneck = AIBottleneckCategory::Unknown;
    double classifier_confidence     = 0.0;  // 0..1, RUNTIME_BOTTLENECK_CLASSIFIER's classification_confidence, used AS-IS
    bool   classifier_validation     = true; // classifier's own rank_consistency/validation for this window

    uint32_t target_phase_bits = 0;     // phase bit(s) this recommendation would change
    bool     dependencies_ok   = true;  // caller-evaluated prerequisite check
};

struct AIDecisionGateOutput {
    AIGateResult      gate_result      = AIGateResult::Reject;
    AIRejectionReason rejection_reason = AIRejectionReason::None;
    bool   final_action_applied = false;

    double expected_gain_normalized = 0.0;  // always a fractional-improvement equivalent (or raw score, see unit)
    int    cooldown_before = 0;
    int    cooldown_after  = 0;
    int    bottleneck_persistence = 0;

    // Set by the caller after the MPI Bcast + cross-rank compare (see
    // integrate_step()); default true so single-rank callers/tests need not
    // set them explicitly.
    bool rank_consistency = true;
    bool validation        = true;
};

// Persistent state shared by every call site (Phase 33 AND Phase 37) -- a
// SINGLE instance, not duplicated per source phase, so a switch applied by
// either layer advances the SAME cooldown (preventing exactly the
// "Phase 37 immediately re-overrides what Phase 33 just set" thrash), and
// bottleneck persistence tracks the ONE global classifier output.
struct AIDecisionGateState {
    AIBottleneckCategory last_selected_bottleneck   = AIBottleneckCategory::Unknown;
    int  consecutive_bottleneck_windows = 0;
    int  cooldown_remaining             = 0;

    // Running counters for [AI_DECISION_GATE_SUMMARY].
    long long recommendations_evaluated                     = 0;
    long long accepted_switches                             = 0;
    long long rejected_switches                             = 0;
    long long negative_gain_switches_blocked                = 0;
    long long low_gain_switches_blocked                      = 0;
    long long low_recommendation_confidence_switches_blocked = 0;
    long long low_classifier_confidence_switches_blocked     = 0;
    long long insufficient_persistence_switches_blocked      = 0;
    long long cooldown_switches_blocked                      = 0;
    long long dependency_switches_blocked                    = 0;
    long long unrelated_bottleneck_switches_blocked          = 0;
    long long exploration_switches                           = 0;
    long long exploitation_switches                          = 0;
    long long negative_gain_exploitation_switches            = 0;  // must remain 0 -- see evaluate_ai_decision_gate
    long long rank_consistency_failures                      = 0;  // incremented by caller, not this header
};

// Update bottleneck persistence from the latest classifier output. Call
// exactly ONCE per decision window (see "once per decision window" note in
// evaluate_ai_decision_gate), before evaluating any recommendation for that
// window, using the classifier's own already-Bcast/validated result (every
// rank uses the identical, rank-0-authoritative value). Resets safely to 0
// whenever the classifier's cross-rank validation failed that window, since
// the bottleneck label itself cannot be trusted.
inline void update_bottleneck_persistence(AIDecisionGateState& state,
                                           AIBottleneckCategory current_bottleneck,
                                           bool classifier_validation_ok) {
    if (!classifier_validation_ok) {
        state.consecutive_bottleneck_windows = 0;
        return;
    }
    if (current_bottleneck == state.last_selected_bottleneck) {
        ++state.consecutive_bottleneck_windows;
    } else {
        state.last_selected_bottleneck       = current_bottleneck;
        state.consecutive_bottleneck_windows = 1;
    }
}

// Natural per-window cooldown decay. Call exactly ONCE per decision window
// (tied to Phase 37's own eval-window cadence, since that is where the
// classifier lives and is this subsystem's natural heartbeat), regardless of
// how many gate evaluations happen that window (0, 1, or 2 when both Phase 33
// and Phase 37 fire in the same simulation step).
inline void advance_cooldown(AIDecisionGateState& state) {
    if (state.cooldown_remaining > 0) --state.cooldown_remaining;
}

// ---- The one shared gate --------------------------------------------------
// Evaluates exactly one recommendation against the current shared state.
// Mutates `state`: updates the running counters unconditionally, and resets
// cooldown_remaining to switch_cooldown_windows when a real (non-NOOP,
// non-rollback) switch is accepted. Does NOT call update_bottleneck_persistence
// or advance_cooldown itself -- those are per-window, not per-recommendation.
inline AIDecisionGateOutput evaluate_ai_decision_gate(
    const AIDecisionGateInput&  in,
    AIDecisionGateState&        state,
    const AIDecisionGateConfig& cfg)
{
    AIDecisionGateOutput out;
    out.cooldown_before        = state.cooldown_remaining;
    out.bottleneck_persistence = state.consecutive_bottleneck_windows;

    // Normalize expected gain to a fractional-improvement equivalent up front
    // so every downstream comparison uses the same scale regardless of the
    // recommendation's native unit. See the final report for full rationale.
    double normalized = in.expected_gain_raw;
    switch (in.expected_gain_unit) {
        case AIExpectedGainUnit::Fraction:
            break;  // already fractional (0.05 == 5%)
        case AIExpectedGainUnit::Percent:
            normalized = in.expected_gain_raw / 100.0;  // 5.0 == 5% -> 0.05
            break;
        case AIExpectedGainUnit::Seconds:
            // Convert an absolute time saving into a fraction of the reference
            // window. Requires a caller-supplied reference_runtime_s > 0;
            // otherwise the conversion cannot be trusted and is treated as 0
            // rather than guessed.
            normalized = (in.reference_runtime_s > 1e-9)
                ? (in.expected_gain_raw / in.reference_runtime_s)
                : 0.0;
            break;
        case AIExpectedGainUnit::Score:
            // Reward-derived score (Phase 33's Q-value advantage over NOOP;
            // Phase 37's avg_reward delta): not a fraction of runtime. There is
            // no generic, safe conversion from an arbitrary reward score to a
            // percent improvement without inventing a scale the existing
            // reward formula never defined. Per this task's own instruction
            // ("if the current value cannot be safely converted to a
            // percentage improvement, do not guess"), a Score input is left
            // as-is and gated on the SAME sign/threshold test, but reported
            // with expected_gain_unit=score so readers know it is not a
            // percentage.
            normalized = in.expected_gain_raw;
            break;
    }
    out.expected_gain_normalized = normalized;

    ++state.recommendations_evaluated;

    // Rollback is a safety action (reverting to a known-good state), not a
    // speculative improvement: always let it through, counted as accepted but
    // never as an exploration/exploitation "improvement" switch.
    if (in.is_rollback) {
        out.gate_result          = AIGateResult::Accept;
        out.final_action_applied = true;
        ++state.accepted_switches;
        out.cooldown_after = state.cooldown_remaining;
        return out;
    }
    // NOOP never needs gain/persistence/cooldown justification and is not
    // counted as a switch at all.
    if (in.is_noop) {
        out.gate_result          = AIGateResult::Accept;
        out.final_action_applied = true;
        out.cooldown_after = state.cooldown_remaining;
        return out;
    }

    if (in.decision_mode == AIDecisionMode::Exploration) {
        ++state.exploration_switches;
        // Exploration may have unknown/negative gain by design -- not gated on
        // gain at all -- but must still pass cooldown and dependency checks.
        if (state.cooldown_remaining > 0) {
            out.gate_result = AIGateResult::Reject;
            out.rejection_reason = AIRejectionReason::CooldownActive;
            ++state.rejected_switches;
            ++state.cooldown_switches_blocked;
            out.cooldown_after = state.cooldown_remaining;
            return out;
        }
        if (!in.dependencies_ok) {
            out.gate_result = AIGateResult::Reject;
            out.rejection_reason = AIRejectionReason::DependencyNotSatisfied;
            ++state.rejected_switches;
            ++state.dependency_switches_blocked;
            out.cooldown_after = state.cooldown_remaining;
            return out;
        }
        out.gate_result          = AIGateResult::Accept;
        out.final_action_applied = true;
        ++state.accepted_switches;
        state.cooldown_remaining = cfg.switch_cooldown_windows;
        out.cooldown_after = state.cooldown_remaining;
        return out;
    }

    // ---- Exploitation: full safety-rule chain, fixed deterministic order so
    // every rank reports the identical rejection reason given identical
    // (Allreduced/Bcast) inputs. ----
    ++state.exploitation_switches;

    if (normalized <= 0.0) {
        out.gate_result = AIGateResult::Reject;
        out.rejection_reason = AIRejectionReason::NonPositiveExpectedGain;
        ++state.rejected_switches;
        ++state.negative_gain_switches_blocked;
        out.cooldown_after = state.cooldown_remaining;
        return out;
    }
    if (normalized < cfg.minimum_expected_gain) {
        out.gate_result = AIGateResult::Reject;
        out.rejection_reason = AIRejectionReason::BelowMinimumGain;
        ++state.rejected_switches;
        ++state.low_gain_switches_blocked;
        out.cooldown_after = state.cooldown_remaining;
        return out;
    }
    if (in.recommendation_confidence < cfg.minimum_recommendation_confidence) {
        out.gate_result = AIGateResult::Reject;
        out.rejection_reason = AIRejectionReason::LowRecommendationConfidence;
        ++state.rejected_switches;
        ++state.low_recommendation_confidence_switches_blocked;
        out.cooldown_after = state.cooldown_remaining;
        return out;
    }
    if (in.classifier_confidence < cfg.minimum_classifier_confidence) {
        out.gate_result = AIGateResult::Reject;
        out.rejection_reason = AIRejectionReason::LowClassifierConfidence;
        ++state.rejected_switches;
        ++state.low_classifier_confidence_switches_blocked;
        out.cooldown_after = state.cooldown_remaining;
        return out;
    }
    if (state.consecutive_bottleneck_windows < cfg.required_bottleneck_persistence) {
        out.gate_result = AIGateResult::Reject;
        out.rejection_reason = AIRejectionReason::InsufficientBottleneckPersistence;
        ++state.rejected_switches;
        ++state.insufficient_persistence_switches_blocked;
        out.cooldown_after = state.cooldown_remaining;
        return out;
    }
    if (state.cooldown_remaining > 0) {
        out.gate_result = AIGateResult::Reject;
        out.rejection_reason = AIRejectionReason::CooldownActive;
        ++state.rejected_switches;
        ++state.cooldown_switches_blocked;
        out.cooldown_after = state.cooldown_remaining;
        return out;
    }
    if (!in.dependencies_ok) {
        out.gate_result = AIGateResult::Reject;
        out.rejection_reason = AIRejectionReason::DependencyNotSatisfied;
        ++state.rejected_switches;
        ++state.dependency_switches_blocked;
        out.cooldown_after = state.cooldown_remaining;
        return out;
    }
    {
        const uint32_t relevant_bits = relevant_phase_bits_for_bottleneck(in.selected_bottleneck);
        if ((relevant_bits & in.target_phase_bits) == 0) {
            out.gate_result = AIGateResult::Reject;
            out.rejection_reason = AIRejectionReason::StrategyNotRelevantToBottleneck;
            ++state.rejected_switches;
            ++state.unrelated_bottleneck_switches_blocked;
            out.cooldown_after = state.cooldown_remaining;
            return out;
        }
    }

    out.gate_result          = AIGateResult::Accept;
    out.final_action_applied = true;
    ++state.accepted_switches;
    state.cooldown_remaining = cfg.switch_cooldown_windows;
    out.cooldown_after = state.cooldown_remaining;
    return out;
}

#endif // AI_DECISION_GATE_H
