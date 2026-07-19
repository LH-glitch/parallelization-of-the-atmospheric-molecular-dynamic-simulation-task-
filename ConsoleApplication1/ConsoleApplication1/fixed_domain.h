#pragma once
#ifndef FIXED_DOMAIN_H
#define FIXED_DOMAIN_H

#include <string>
#include <vector>
#include <cmath>
#include <algorithm>
#include <cstdint>

// ============================================================
// Deterministic exact-domain-count resolver for --fixed-domains N.
//
// The existing hex-column domain model (domain_decomposition.cpp) always
// builds EXACTLY num_lat_bands * num_lon_sectors domains -- vertical_layers
// (num_z_layers) is accepted by DomainDecomposition's constructor but
// hardcoded to 1 internally regardless of what is passed in (see the
// constructor's member-initializer list: "num_z_layers(1),"), so it is NOT
// a free factor for domain-count purposes. This resolver always reports
// vertical_layers=1, honestly, rather than pretending a 3rd dimension
// participates in the domain count.
//
// Given a request for exactly N domains, this finds an EXACT integer
// factorization N = hex_q * hex_r -- never an approximation. This is
// deliberately a SEPARATE code path from HexAutoTuner::find_hex_layout,
// which is intentionally approximate (nearest-D search) for auto-tuning
// candidate generation and must not be reused for controlled benchmarking,
// where "actual_domains == requested_domains" is a hard requirement, not a
// best effort.
//
// Every valid factor pair is scored by a deterministic, documented formula
// and the best-scoring pair is selected the same way on every rank and
// every run (pure integer arithmetic, no floating point search, no
// rank-dependent or run-dependent state).
// ============================================================

struct FixedDomainResolution {
    bool        valid             = false;
    int         requested_domains = 0;
    int         hex_q             = 0;
    int         hex_r             = 0;
    int         vertical_layers   = 1;   // always 1 -- see header comment
    int         actual_domains    = 0;   // hex_q * hex_r * vertical_layers, once valid
    double      score             = 0.0;
    std::string mapping_method    = "exact_factor_pair_search";
    std::string validation_error;        // empty when valid
};

// Candidate generation: every integer q in [1, floor(sqrt(N))] that evenly
// divides N, paired with r = N / q. This enumerates every unordered
// divisor-pair factorization of N exactly once, in strictly ascending q
// order -- a fixed, deterministic order independent of rank, run, or
// platform (pure integer arithmetic).
//
// Tie-break / scoring order (documented, in priority order):
//   1. Primary score = (hex_q + hex_r). For a FIXED product q*r = N, this
//      sum is minimized exactly when q and r are as close as possible to
//      sqrt(N) (AM-GM inequality) -- i.e. the most "square" layout. A more
//      square layout both (a) balances hex_q vs hex_r directly and (b) is
//      the standard proxy for minimizing total inter-domain boundary
//      ("communication surface") for a fixed domain count on a regular
//      grid, since perimeter for fixed area is minimized by a square.
//   2. Secondary score = 0.001 * |hex_q - hex_r|, added as a tie-break-only
//      nudge (weighted far below 1 unit, the smallest possible change in
//      the primary term) toward the more balanced of any two pairs that
//      happen to share the same (q+r) -- this cannot happen for a genuine
//      divisor pair of a single N (each unordered pair has a unique sum
//      unless N has a repeated-factor coincidence at the SAME q, which is
//      impossible since q ranges over distinct integers), so in practice
//      this term is inert; it is kept only as a documented, defined
//      tie-break rule rather than leaving the tie case unspecified.
//   3. Final tie-break (should the above ever tie exactly): smallest hex_q.
//      std::stable_sort preserves the ascending-q generation order for any
//      remaining ties, so this falls out of the algorithm with no extra code.
// vertical-layer suitability is not a factor in scoring: vertical_layers is
// fixed at 1 for every candidate (see header comment), so it never
// distinguishes between candidates.
inline FixedDomainResolution resolve_fixed_domain_count(int N) {
    FixedDomainResolution out;
    out.requested_domains = N;

    if (N <= 0) {
        out.valid = false;
        out.validation_error =
            "requested domain count must be a positive integer (got " + std::to_string(N) + ")";
        return out;
    }

    struct Candidate { int q; int r; double score; };
    std::vector<Candidate> candidates;

    for (int q = 1; static_cast<long long>(q) * static_cast<long long>(q) <= N; ++q) {
        if (N % q != 0) continue;
        const int r = N / q;
        const double aspect_penalty = std::abs(q - r);
        const double sc = static_cast<double>(q + r) + 0.001 * aspect_penalty;
        candidates.push_back({ q, r, sc });
    }

    if (candidates.empty()) {
        // Cannot occur for N >= 1 (q=1, r=N is always a valid divisor pair);
        // guarded explicitly rather than assumed so a future change to the
        // loop bounds fails loudly instead of silently returning garbage.
        out.valid = false;
        out.validation_error = "no integer factorization found for " + std::to_string(N);
        return out;
    }

    std::stable_sort(candidates.begin(), candidates.end(),
                      [](const Candidate& a, const Candidate& b) { return a.score < b.score; });

    const Candidate& best = candidates.front();
    out.valid           = true;
    out.hex_q           = best.q;
    out.hex_r           = best.r;
    out.vertical_layers = 1;
    out.actual_domains  = best.q * best.r * out.vertical_layers;
    out.score           = best.score;
    out.validation_error.clear();
    return out;
}

// FNV-1a over a small buffer of int64_t values -- same idiom used by
// runtime_ai_manager.h's compute_decision_hash(), reused here for the
// benchmark-identity / configuration checksums (Sections 6/7) so the whole
// project has one consistent, documented hashing convention instead of two.
inline uint64_t fnv1a_hash_i64(const std::vector<int64_t>& values) {
    uint64_t h = 1469598103934665603ULL;  // FNV offset basis
    for (int64_t v : values) {
        const unsigned char* bytes = reinterpret_cast<const unsigned char*>(&v);
        for (size_t i = 0; i < sizeof(v); ++i) {
            h ^= bytes[i];
            h *= 1099511628211ULL;  // FNV prime
        }
    }
    return h;
}

// FNV-1a over raw bytes (used for normalized text/CSV content, e.g. AI
// memory table checksums -- see Section 6). Never fed a file path or
// timestamp; callers are responsible for stripping those before hashing.
inline uint64_t fnv1a_hash_bytes(const std::string& data) {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : data) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

#endif // FIXED_DOMAIN_H
