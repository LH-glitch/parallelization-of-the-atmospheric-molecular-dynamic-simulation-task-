#pragma once
#ifndef STRATEGY_ENGINE_H
#define STRATEGY_ENGINE_H

// ============================================================
// Phase 21: Self-Optimizing Strategy Engine (Controlled Autonomy)
// Reads AI Advisor recommendations, applies safety gates,
// generates decisions, and maintains an append-only decision log.
//
// This engine is ADVISORY for phase enablement — "apply" means
// "log a permanent decision for the operator to act on and for
// the next invocation to validate."
//
// Safety guarantee: no physics, synchronization, migration, or
// ghost communication is modified by this engine.
// ============================================================

#include "ai_advisor.h"
#include "knowledge_base.h"
#include <vector>
#include <string>
#include <fstream>
#include <sstream>
#include <algorithm>

// Gate threshold: controller confidence must meet this to act.
static const double CTRL_CONFIDENCE_THRESHOLD   = 0.80;
// Rollback trigger: net_phaseN worse than this fraction of runtime.
static const double CTRL_ROLLBACK_REGRESSION    = 0.05;  // 5 %

// ─── StrategyDecision ────────────────────────────────────────

struct StrategyDecision {
    int         decision_id              = 0;
    std::string timestamp;
    std::string phase;
    std::string recommended_action;      // from AI Advisor
    std::string controller_action;       // enable | disable | tune | hold
    double      advisor_confidence       = 0.0;
    double      controller_confidence    = 0.0;
    double      expected_benefit_percent = 0.0;
    std::string reason;
    bool        decision_applied         = false;
    double      runtime_before           = 0.0;
    double      runtime_after            = 0.0;   // 0 = pending
    double      net_benefit_s            = 0.0;   // current run's measured net
    bool        rollback_required        = false;
    std::string result;                  // pending | success | regression | neutral | insufficient_data
};

// ─── StrategyRollbackRecord ───────────────────────────────────

struct StrategyRollbackRecord {
    int         decision_id      = 0;
    std::string phase;
    std::string action;
    double      runtime_before   = 0.0;
    double      runtime_after    = 0.0;
    double      net_benefit_s    = 0.0;
    bool        rollback_required = false;
};

// ─── CSV helpers ──────────────────────────────────────────────

static const char* const HISTORY_CSV_HEADER =
    "decision_id,timestamp,phase,recommended_action,controller_action,"
    "advisor_confidence,controller_confidence,expected_benefit_percent,"
    "reason,decision_applied,runtime_before,runtime_after,"
    "net_benefit_s,rollback_required,result\n";

inline std::string decision_to_csv(const StrategyDecision& d) {
    std::ostringstream ss;
    ss << std::fixed;
    ss << d.decision_id << ","
       << d.timestamp   << ","
       << d.phase       << ","
       << d.recommended_action << ","
       << d.controller_action  << ",";
    ss.precision(4);
    ss << d.advisor_confidence    << ","
       << d.controller_confidence << ",";
    ss.precision(2);
    ss << d.expected_benefit_percent << ",";
    ss << d.reason << ","
       << (d.decision_applied ? "yes" : "no") << ",";
    ss.precision(6);
    ss << d.runtime_before << ","
       << d.runtime_after  << ","
       << d.net_benefit_s  << ",";
    ss << (d.rollback_required ? "yes" : "no") << ","
       << d.result << "\n";
    return ss.str();
}

inline bool parse_decision_row(const std::string& line, StrategyDecision& out) {
    std::istringstream ss(line);
    std::vector<std::string> f;
    std::string tok;
    while (std::getline(ss, tok, ',')) f.push_back(tok);
    if (f.size() < 15) return false;
    try {
        int i = 0;
        out.decision_id              = std::stoi(f[i++]);
        out.timestamp                = f[i++];
        out.phase                    = f[i++];
        out.recommended_action       = f[i++];
        out.controller_action        = f[i++];
        out.advisor_confidence       = std::stod(f[i++]);
        out.controller_confidence    = std::stod(f[i++]);
        out.expected_benefit_percent = std::stod(f[i++]);
        out.reason                   = f[i++];
        out.decision_applied         = (f[i++] == "yes");
        out.runtime_before           = std::stod(f[i++]);
        out.runtime_after            = std::stod(f[i++]);
        out.net_benefit_s            = std::stod(f[i++]);
        out.rollback_required        = (f[i++] == "yes");
        out.result                   = f[i++];
    } catch (...) { return false; }
    return true;
}

// ─── SelfOptimizingStrategyEngine ────────────────────────────

class SelfOptimizingStrategyEngine {
public:
    // Phases this engine is currently authorized to control.
    // Extend this list when new phases expose net_benefit data in the KB.
    static const std::vector<std::string>& controllable_phases() {
        static const std::vector<std::string> phases =
            { "phase12", "phase13", "phase14", "phase17", "phase18" };
        return phases;
    }

    SelfOptimizingStrategyEngine(
        const AIAdvisor&                   advisor,
        const OptimizationKnowledgeRecord& current_run,
        bool                               determinism_valid,
        bool                               integration_ok)
        : advisor_(advisor)
        , current_run_(current_run)
        , determinism_valid_(determinism_valid)
        , integration_ok_(integration_ok)
        , next_decision_id_(1)
    {}

    // Load prior decision history for rollback validation.
    // Returns true if file opened (even if empty).
    bool load_history(const std::string& path) {
        history_.clear();
        std::ifstream f(path);
        if (!f.is_open()) return false;
        std::string line;
        bool first = true;
        while (std::getline(f, line)) {
            if (first) { first = false; continue; }
            if (line.empty()) continue;
            StrategyDecision d;
            if (parse_decision_row(line, d)) {
                history_.push_back(d);
                if (d.decision_id >= next_decision_id_)
                    next_decision_id_ = d.decision_id + 1;
            }
        }
        return true;
    }

    // Generate one decision per controllable phase.
    // Must be called before save_decisions() or any accessor.
    std::vector<StrategyDecision> generate_decisions() {
        decisions_.clear();
        for (const auto& ph : controllable_phases()) {
            AIAdvisorRecommendation rec = advisor_.phase_recommendation(ph);
            PhaseHealthStatus       hs  = advisor_.phase_health(ph);

            StrategyDecision d;
            d.decision_id              = next_decision_id_++;
            d.timestamp                = kb_timestamp_now();
            d.phase                    = ph;
            d.recommended_action       = rec.recommended_action;
            d.advisor_confidence       = rec.confidence;
            d.controller_confidence    = controller_confidence_for(ph, rec.confidence);
            d.expected_benefit_percent = rec.expected_benefit_percent;
            d.reason                   = rec.reason;
            d.runtime_before           = current_run_.runtime_seconds;
            d.runtime_after            = 0.0;   // unknown until next run
            d.net_benefit_s            = current_net(ph);
            d.rollback_required        = check_rollback(ph);
            d.result                   = determine_result(ph, d);

            // Apply safety gates.
            const bool safe = gates_pass(d, hs);
            if (safe && rec.recommended_action == "enable") {
                d.controller_action = "enable";
                d.decision_applied  = true;
            } else if (safe && rec.recommended_action == "disable") {
                d.controller_action = "disable";
                d.decision_applied  = true;
            } else if (rec.recommended_action == "evaluate") {
                d.controller_action = "tune";   // needs more evidence
                d.decision_applied  = false;
            } else {
                d.controller_action = "hold";
                d.decision_applied  = false;
            }

            decisions_.push_back(d);
        }
        return decisions_;
    }

    // Append generated decisions to the history CSV.
    bool save_decisions(const std::string& path) {
        bool need_header = false;
        {
            std::ifstream probe(path);
            if (!probe.good()) need_header = true;
            else {
                probe.seekg(0, std::ios::end);
                if (probe.tellg() == 0) need_header = true;
            }
        }
        std::ofstream out(path, std::ios::app);
        if (!out.is_open()) return false;
        if (need_header) out << HISTORY_CSV_HEADER;
        for (const auto& d : decisions_) out << decision_to_csv(d);
        return out.good();
    }

    // ── Accessors ─────────────────────────────────────────────

    int  decision_count() const { return static_cast<int>(decisions_.size()); }
    int  history_count()  const { return static_cast<int>(history_.size()); }
    bool is_safe()        const { return determinism_valid_ && integration_ok_; }

    int rollback_count() const {
        int n = 0;
        for (const auto& d : decisions_) if (d.rollback_required) ++n;
        return n;
    }

    std::vector<StrategyRollbackRecord> get_rollback_records() const {
        std::vector<StrategyRollbackRecord> out;
        for (const auto& d : decisions_) {
            if (!d.rollback_required) continue;
            StrategyRollbackRecord r;
            r.decision_id       = d.decision_id;
            r.phase             = d.phase;
            r.action            = d.controller_action;
            r.runtime_before    = d.runtime_before;
            r.runtime_after     = current_run_.runtime_seconds;
            r.net_benefit_s     = d.net_benefit_s;
            r.rollback_required = true;
            out.push_back(r);
        }
        return out;
    }

    // Minimum controller confidence across all decisions.
    double overall_controller_confidence() const {
        if (decisions_.empty()) return 0.0;
        double mn = decisions_[0].controller_confidence;
        for (const auto& d : decisions_)
            mn = std::min(mn, d.controller_confidence);
        return mn;
    }

    // Primary advisor confidence.
    double overall_advisor_confidence() const {
        return advisor_.primary_recommendation().confidence;
    }

    // Strategy state for one phase: enabled | disabled | needs_tuning | held.
    std::string strategy_state(const std::string& ph) const {
        const bool   active = phase_active(ph);
        const double net    = current_net(ph);
        const double rt     = current_run_.runtime_seconds;
        PhaseHealthStatus hs = advisor_.phase_health(ph);

        if (hs.health == "disable") return "disabled";
        if (!active) {
            for (const auto& d : decisions_)
                if (d.phase == ph && d.controller_action == "enable") return "disabled";
            return "held";
        }
        // Phase is active.
        if (rt > 0.0 && net < -(rt * CTRL_ROLLBACK_REGRESSION)) return "needs_tuning";
        if (net >= 0.0) return "enabled";
        return "tuned";
    }

    // Best decision that was actually applied (for summary output).
    const StrategyDecision* best_applied_decision() const {
        const StrategyDecision* best = nullptr;
        for (const auto& d : decisions_) {
            if (!d.decision_applied) continue;
            if (!best || d.controller_confidence > best->controller_confidence)
                best = &d;
        }
        return best;
    }

private:
    const AIAdvisor&                   advisor_;
    OptimizationKnowledgeRecord        current_run_;
    bool                               determinism_valid_;
    bool                               integration_ok_;
    int                                next_decision_id_;
    std::vector<StrategyDecision>      history_;
    std::vector<StrategyDecision>      decisions_;

    // ── Phase helpers ──────────────────────────────────────────

    double current_net(const std::string& ph) const {
        if (ph == "phase12") return current_run_.net_phase12;
        if (ph == "phase13") return current_run_.net_phase13;
        if (ph == "phase14") return current_run_.net_phase14;
        if (ph == "phase17") return current_run_.net_phase17;
        if (ph == "phase18") return current_run_.net_phase18;
        return 0.0;
    }

    bool phase_active(const std::string& ph) const {
        if (ph == "phase12") return current_run_.active_phase12 != 0;
        if (ph == "phase13") return current_run_.active_phase13 != 0;
        if (ph == "phase14") return current_run_.active_phase14 != 0;
        if (ph == "phase17") return current_run_.active_phase17 != 0;
        if (ph == "phase18") return current_run_.active_phase18 != 0;
        return false;
    }

    // ── Confidence & gates ─────────────────────────────────────

    // Controller confidence = advisor_confidence × history_factor, always ≤ advisor_confidence.
    double controller_confidence_for(const std::string& ph, double adv_conf) const {
        int total = 0, rollbacks = 0;
        for (const auto& h : history_) {
            if (h.phase != ph) continue;
            ++total;
            if (h.rollback_required) ++rollbacks;
        }
        double factor;
        if (total == 0)       factor = 0.90;  // no prior history: slight skepticism
        else if (rollbacks > 0) factor = 0.70; // prior regression: strong skepticism
        else                  factor = 1.00;   // clean history: full trust in advisor
        return adv_conf * factor;              // always <= adv_conf
    }

    // Returns true if ALL safety gates pass for this decision.
    bool gates_pass(const StrategyDecision& d, const PhaseHealthStatus& hs) const {
        if (!determinism_valid_)                                       return false;
        if (!integration_ok_)                                          return false;
        if (d.recommended_action == "insufficient_data")               return false;
        if (d.controller_confidence < CTRL_CONFIDENCE_THRESHOLD)       return false;
        if (d.expected_benefit_percent <= 0.0)                         return false;
        if (hs.health == "disable")                                    return false;
        return true;
    }

    // True if this run's net_phaseN is worse than the rollback threshold.
    bool check_rollback(const std::string& ph) const {
        if (!phase_active(ph)) return false;
        const double net = current_net(ph);
        const double rt  = current_run_.runtime_seconds;
        if (rt <= 0.0) return false;
        return (net < -(rt * CTRL_ROLLBACK_REGRESSION));
    }

    std::string determine_result(const std::string& ph, const StrategyDecision& d) const {
        if (!phase_active(ph))                           return "pending";
        if (d.rollback_required)                         return "regression";
        if (d.recommended_action == "insufficient_data") return "insufficient_data";
        const double net = current_net(ph);
        if (net > 0.0)                                   return "success";
        return "neutral";
    }
};

#endif // STRATEGY_ENGINE_H
