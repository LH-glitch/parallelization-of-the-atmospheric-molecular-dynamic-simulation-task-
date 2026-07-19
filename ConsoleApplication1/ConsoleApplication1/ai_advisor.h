#pragma once
#ifndef AI_ADVISOR_H
#define AI_ADVISOR_H

// ============================================================
// Phase 20: AI Performance Advisor
// Analyzes OptimizationKnowledgeRecord history and produces
// AIAdvisorRecommendation objects. ADVISORY ONLY — no phase
// flags, physics, sync, migration, or ghost comm are modified.
// ============================================================

#include "knowledge_base.h"
#include <vector>
#include <string>
#include <algorithm>
#include <numeric>
#include <cmath>

static const int AI_MIN_RECORDS = 3;

// ─── Result types ────────────────────────────────────────────

struct AIAdvisorRecommendation {
    std::string recommended_action;        // enable | disable | evaluate | insufficient_data
    std::string recommended_phase;         // phase8 .. phase18 | none
    double      confidence            = 0.0;   // 0.00 – 1.00
    std::string reason;
    int         supporting_records    = 0;
    double      expected_benefit_percent = 0.0;
};

struct PhaseHealthStatus {
    std::string phase_name;
    std::string health;                    // healthy | neutral | needs_tuning | disable
    double      mean_net_s    = 0.0;
    int         record_count  = 0;
};

// ─── AIAdvisor ───────────────────────────────────────────────

class AIAdvisor {
public:
    explicit AIAdvisor(const std::vector<OptimizationKnowledgeRecord>& history)
        : history_(history) {}

    int record_count() const { return static_cast<int>(history_.size()); }

    // Primary recommendation: highest-confidence "enable" action across all phases.
    AIAdvisorRecommendation primary_recommendation() const;

    // Top-N ranked recommendations sorted by expected_benefit_percent descending.
    std::vector<AIAdvisorRecommendation> ranked_recommendations(int top_n = 5) const;

    // Best recommendation among records where workload_type starts with workload_prefix.
    AIAdvisorRecommendation workload_advice(const std::string& workload_prefix) const;

    // Best recommendation among records where mpi_ranks == pu_count.
    AIAdvisorRecommendation pu_advice(int pu_count) const;

    // Health classification for one phase.
    PhaseHealthStatus phase_health(const std::string& phase_name) const;

    // Recommendation for exactly one named phase (used by the strategy engine).
    AIAdvisorRecommendation phase_recommendation(const std::string& phase_name) const {
        return analyze_phase_on_records(phase_name, history_);
    }

private:
    std::vector<OptimizationKnowledgeRecord> history_;

    // ── static helpers ─────────────────────────────────────────

    // confidence = record_factor(0..0.5) + consistency_factor(0..0.5)
    static double compute_confidence(int n, double consistency) {
        if (n <= 0) return 0.0;
        const double rf = std::min(static_cast<double>(n) / 10.0, 0.5);
        return rf + consistency * 0.5;
    }

    static double vec_mean(const std::vector<double>& v) {
        if (v.empty()) return 0.0;
        return std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
    }

    // Fraction of values > 0 (used as "consistency" of positive results).
    static double vec_consistency(const std::vector<double>& v) {
        if (v.empty()) return 0.0;
        int pos = 0;
        for (double x : v) if (x > 0.0) ++pos;
        return static_cast<double>(pos) / static_cast<double>(v.size());
    }

    // True for phases that store explicit net_benefit seconds in the KB.
    static bool has_direct_net(const std::string& ph) {
        return ph == "phase12" || ph == "phase13" || ph == "phase14"
            || ph == "phase17" || ph == "phase18";
    }

    static int get_active_flag(const OptimizationKnowledgeRecord& r, const std::string& ph) {
        if (ph == "phase8")  return r.active_phase8;
        if (ph == "phase9")  return r.active_phase9;
        if (ph == "phase10") return r.active_phase10;
        if (ph == "phase11") return r.active_phase11;
        if (ph == "phase12") return r.active_phase12;
        if (ph == "phase13") return r.active_phase13;
        if (ph == "phase14") return r.active_phase14;
        if (ph == "phase15") return r.active_phase15;
        if (ph == "phase16") return r.active_phase16;
        if (ph == "phase17") return r.active_phase17;
        if (ph == "phase18") return r.active_phase18;
        return 0;
    }

    static double get_net_benefit(const OptimizationKnowledgeRecord& r, const std::string& ph) {
        if (ph == "phase12") return r.net_phase12;
        if (ph == "phase13") return r.net_phase13;
        if (ph == "phase14") return r.net_phase14;
        if (ph == "phase17") return r.net_phase17;
        if (ph == "phase18") return r.net_phase18;
        return 0.0;
    }

    // Bottleneck-aware reason string for phases with direct net benefit.
    static std::string bottleneck_reason(const std::string& ph, double mean_net,
                                         double consistency, int n) {
        const std::string ns = std::to_string(n);
        if (mean_net > 0.0) {
            std::string base;
            if      (ph == "phase18") base = "ghost_bottleneck_detected_";
            else if (ph == "phase13") base = "synchronization_bottleneck_detected_";
            else if (ph == "phase17") base = "migration_bottleneck_detected_";
            else if (ph == "phase12") base = "load_imbalance_detected_";
            else if (ph == "phase14") base = "helper_benefit_confirmed_";
            else                      base = "positive_benefit_";
            return base + ns + "_records";
        } else {
            if (ph == "phase14") return "helper_thread_overhead_exceeds_benefit_" + ns + "_records";
            if (consistency < 0.5) return "mixed_evidence_" + ns + "_records";
            return "consistent_negative_benefit_" + ns + "_records";
        }
    }

    // Core analysis: analyze one phase against a given set of records.
    AIAdvisorRecommendation analyze_phase_on_records(
        const std::string& phase,
        const std::vector<OptimizationKnowledgeRecord>& recs) const
    {
        AIAdvisorRecommendation out;
        out.recommended_phase = phase;

        if (has_direct_net(phase)) {
            // ── Direct net-benefit path (phases 12, 13, 14, 17, 18) ───────────
            std::vector<double> nets;
            double sum_rt = 0.0; int cnt_rt = 0;
            for (const auto& r : recs) {
                if (!get_active_flag(r, phase)) continue;
                nets.push_back(get_net_benefit(r, phase));
                if (r.runtime_seconds > 0.0) { sum_rt += r.runtime_seconds; ++cnt_rt; }
            }
            const int n = static_cast<int>(nets.size());
            if (n < AI_MIN_RECORDS) {
                out.recommended_action = "insufficient_data";
                out.supporting_records = n;
                out.reason = "need_min_" + std::to_string(AI_MIN_RECORDS) + "_active_records";
                return out;
            }
            const double mean_net = vec_mean(nets);
            const double consist  = vec_consistency(nets);
            const double conf     = compute_confidence(n, consist);
            const double mean_rt  = (cnt_rt > 0) ? (sum_rt / cnt_rt) : 1.0;
            const double pct      = (mean_rt > 1e-9) ? (mean_net / mean_rt * 100.0) : 0.0;

            out.supporting_records       = n;
            out.confidence               = conf;
            out.expected_benefit_percent = pct;
            out.reason                   = bottleneck_reason(phase, mean_net, consist, n);

            if (consist >= 0.5)
                out.recommended_action = (mean_net > 0.0) ? "enable" : "disable";
            else
                out.recommended_action = "evaluate";

        } else {
            // ── Runtime-comparison path (phases 8, 9, 10, 11, 15, 16) ─────────
            std::vector<double> on_rt, off_rt;
            for (const auto& r : recs) {
                if (r.runtime_seconds <= 0.0) continue;
                if (get_active_flag(r, phase)) on_rt.push_back(r.runtime_seconds);
                else                            off_rt.push_back(r.runtime_seconds);
            }
            const int n_on  = static_cast<int>(on_rt.size());
            const int n_off = static_cast<int>(off_rt.size());
            if (n_on < AI_MIN_RECORDS || n_off < AI_MIN_RECORDS) {
                out.recommended_action = "insufficient_data";
                out.supporting_records = n_on;
                out.reason = "need_both_on_off_groups_min_" + std::to_string(AI_MIN_RECORDS);
                return out;
            }
            const double mean_on  = vec_mean(on_rt);
            const double mean_off = vec_mean(off_rt);
            const double benefit  = mean_off - mean_on;   // positive = ON is faster
            const double pct      = (mean_off > 1e-9) ? (benefit / mean_off * 100.0) : 0.0;

            // Consistency: fraction of ON records faster than mean of OFF group.
            int faster = 0;
            for (double t : on_rt) if (t < mean_off) ++faster;
            const double consist = static_cast<double>(faster) / static_cast<double>(n_on);
            const double conf    = compute_confidence(n_on, consist);

            out.supporting_records       = n_on;
            out.confidence               = conf;
            out.expected_benefit_percent = pct;

            const std::string grp = "on=" + std::to_string(n_on) + "_off=" + std::to_string(n_off);
            if (consist >= 0.5) {
                out.recommended_action = (benefit > 0.0) ? "enable" : "disable";
                out.reason = (benefit > 0.0)
                    ? "runtime_improvement_detected_" + grp
                    : "runtime_regression_detected_" + grp;
            } else {
                out.recommended_action = "evaluate";
                out.reason = "mixed_runtime_evidence_" + grp;
            }
        }

        return out;
    }

    static std::vector<std::string> all_phase_names() {
        return { "phase8","phase9","phase10","phase11",
                 "phase12","phase13","phase14","phase15",
                 "phase16","phase17","phase18" };
    }
};

// ── Method definitions (out-of-line for readability) ─────────

inline AIAdvisorRecommendation AIAdvisor::primary_recommendation() const {
    const auto phases = all_phase_names();

    AIAdvisorRecommendation best_enable, best_eval;
    double best_enable_score = -1.0, best_eval_score = -1.0;
    bool   have_enable = false, have_eval = false;

    for (const auto& ph : phases) {
        AIAdvisorRecommendation r = analyze_phase_on_records(ph, history_);
        if (r.recommended_action == "enable") {
            const double score = r.confidence * std::max(r.expected_benefit_percent, 0.0);
            if (!have_enable || score > best_enable_score) {
                best_enable = r; best_enable_score = score; have_enable = true;
            }
        } else if (r.recommended_action == "evaluate") {
            if (!have_eval || r.confidence > best_eval_score) {
                best_eval = r; best_eval_score = r.confidence; have_eval = true;
            }
        }
    }

    if (have_enable) return best_enable;
    if (have_eval)   return best_eval;

    AIAdvisorRecommendation out;
    out.recommended_action = "insufficient_data";
    out.recommended_phase  = "none";
    out.reason             = "no_historical_data_available";
    out.supporting_records = static_cast<int>(history_.size());
    return out;
}

inline std::vector<AIAdvisorRecommendation>
AIAdvisor::ranked_recommendations(int top_n) const {
    const auto phases = all_phase_names();
    std::vector<AIAdvisorRecommendation> recs;
    recs.reserve(phases.size());
    for (const auto& ph : phases)
        recs.push_back(analyze_phase_on_records(ph, history_));

    // Sort by expected_benefit_percent descending; ties by phase name ascending (deterministic).
    std::stable_sort(recs.begin(), recs.end(),
        [](const AIAdvisorRecommendation& a, const AIAdvisorRecommendation& b) {
            if (std::fabs(a.expected_benefit_percent - b.expected_benefit_percent) > 1e-9)
                return a.expected_benefit_percent > b.expected_benefit_percent;
            return a.recommended_phase < b.recommended_phase;
        });

    if (top_n > static_cast<int>(recs.size()))
        top_n = static_cast<int>(recs.size());
    return std::vector<AIAdvisorRecommendation>(recs.begin(), recs.begin() + top_n);
}

inline AIAdvisorRecommendation
AIAdvisor::workload_advice(const std::string& workload_prefix) const {
    std::vector<OptimizationKnowledgeRecord> filtered;
    for (const auto& r : history_)
        if (r.workload_type.find(workload_prefix) == 0)
            filtered.push_back(r);

    if (static_cast<int>(filtered.size()) < AI_MIN_RECORDS) {
        AIAdvisorRecommendation out;
        out.recommended_action = "insufficient_data";
        out.recommended_phase  = "none";
        out.supporting_records = static_cast<int>(filtered.size());
        out.reason = "need_" + std::to_string(AI_MIN_RECORDS) + "_records_for_" + workload_prefix;
        return out;
    }
    return AIAdvisor(filtered).primary_recommendation();
}

inline AIAdvisorRecommendation AIAdvisor::pu_advice(int pu_count) const {
    std::vector<OptimizationKnowledgeRecord> filtered;
    for (const auto& r : history_)
        if (r.mpi_ranks == pu_count) filtered.push_back(r);

    if (static_cast<int>(filtered.size()) < AI_MIN_RECORDS) {
        AIAdvisorRecommendation out;
        out.recommended_action = "insufficient_data";
        out.recommended_phase  = "none";
        out.supporting_records = static_cast<int>(filtered.size());
        out.reason = "need_" + std::to_string(AI_MIN_RECORDS) + "_records_for_"
                   + std::to_string(pu_count) + "_pu";
        return out;
    }
    return AIAdvisor(filtered).primary_recommendation();
}

inline PhaseHealthStatus AIAdvisor::phase_health(const std::string& phase_name) const {
    PhaseHealthStatus h;
    h.phase_name = phase_name;

    AIAdvisorRecommendation r = analyze_phase_on_records(phase_name, history_);
    h.record_count = r.supporting_records;

    if (r.recommended_action == "insufficient_data") {
        h.health = "neutral";
        return h;
    }

    // Re-derive mean_net_s for health classification.
    if (has_direct_net(phase_name)) {
        std::vector<double> nets;
        for (const auto& rec : history_)
            if (get_active_flag(rec, phase_name))
                nets.push_back(get_net_benefit(rec, phase_name));
        h.mean_net_s = vec_mean(nets);
    } else {
        std::vector<double> on_rt, off_rt;
        for (const auto& rec : history_) {
            if (rec.runtime_seconds <= 0.0) continue;
            if (get_active_flag(rec, phase_name)) on_rt.push_back(rec.runtime_seconds);
            else                                   off_rt.push_back(rec.runtime_seconds);
        }
        if (!on_rt.empty() && !off_rt.empty())
            h.mean_net_s = vec_mean(off_rt) - vec_mean(on_rt);
    }

    // Global mean runtime as denominator for percentage.
    double sum_rt = 0.0; int cnt = 0;
    for (const auto& rec : history_)
        if (rec.runtime_seconds > 0.0) { sum_rt += rec.runtime_seconds; ++cnt; }
    const double mean_rt = (cnt > 0) ? (sum_rt / cnt) : 1.0;
    const double pct = (mean_rt > 1e-9) ? (h.mean_net_s / mean_rt * 100.0) : 0.0;

    if      (pct >   1.0) h.health = "healthy";
    else if (pct >=  0.0) h.health = "neutral";
    else if (pct >= -5.0) h.health = "needs_tuning";
    else                  h.health = "disable";

    return h;
}

#endif // AI_ADVISOR_H
