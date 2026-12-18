#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace maya::ds4::hpool {

static constexpr int kMaxHelpers = 8;

struct HelperSpec {
    int dev_id = -1;
    size_t cap_bytes = 0;
};

struct HelperCand {
    int layer = 0;
    int e = 0;
    double share = 0.0;
    size_t bytes = 0;
    bool is_draft = false;
};

struct HelperAssign {
    int helper_idx = -1;
    int layer = 0;
    int e = 0;
    size_t offset = 0;
    double share = 0.0;
    size_t bytes = 0;
};

inline std::vector<std::string> split_csv(const char* raw) {
    std::vector<std::string> out;
    if (raw == nullptr) return out;
    const char* p = raw;
    for (;;) {
        const char* c = std::strchr(p, ',');
        const char* end = c ? c : p + std::strlen(p);
        while (p < end && std::isspace((unsigned char) *p)) ++p;
        const char* e = end;
        while (e > p && std::isspace((unsigned char) e[-1])) --e;
        out.emplace_back(p, (size_t) (e - p));
        if (!c) break;
        p = c + 1;
    }
    return out;
}

inline bool parse_helper_specs(const char* hv, const char* gv, int ndev, bool allow_dup,
                               std::vector<HelperSpec>& out, std::string& err) {
    out.clear();
    if (hv == nullptr || gv == nullptr || *hv == 0 || *gv == 0) {
        err = "DS4_HELPER=<visible GPU[,...], 0.." + std::to_string(ndev - 1) +
              "> and DS4_HELPER_GB=<pool GB[,...]> go together";
        return false;
    }
    const std::vector<std::string> htoks = split_csv(hv);
    const std::vector<std::string> gtoks = split_csv(gv);
    if (htoks.empty() || (int) htoks.size() > kMaxHelpers) {
        err = "DS4_HELPER: expected 1.." + std::to_string(kMaxHelpers) + " GPU indices";
        return false;
    }
    if (gtoks.size() != 1 && gtoks.size() != htoks.size()) {
        err = "DS4_HELPER_GB: expected 1 value or " + std::to_string(htoks.size()) +
              " comma-separated values to match DS4_HELPER";
        return false;
    }
    std::vector<int> ids;
    ids.reserve(htoks.size());
    for (const std::string& s : htoks) {
        if (s.empty()) {
            err = "DS4_HELPER: empty GPU index in '" + std::string(hv) + "'";
            return false;
        }
        char* end = nullptr;
        const long id = std::strtol(s.c_str(), &end, 10);
        if (end == s.c_str() || *end != 0 || id < 0 || id >= ndev) {
            err = "DS4_HELPER=<visible GPU, 0.." + std::to_string(ndev - 1) +
                  "> and DS4_HELPER_GB=<its experts' pool, GB> go together";
            return false;
        }
        if (!allow_dup && std::find(ids.begin(), ids.end(), (int) id) != ids.end()) {
            err = "DS4_HELPER: duplicate GPU CUDA" + std::to_string(id) +
                  " (set DS4_HELPER_ALLOW_DUP=1 for test-only virtual multi-helper mode)";
            return false;
        }
        ids.push_back((int) id);
    }
    std::vector<size_t> caps;
    caps.reserve(htoks.size());
    for (size_t i = 0; i < htoks.size(); ++i) {
        const std::string& s = gtoks[gtoks.size() == 1 ? 0 : i];
        if (s.empty()) {
            err = "DS4_HELPER_GB: empty size in '" + std::string(gv) + "'";
            return false;
        }
        char* end = nullptr;
        const double gb = std::strtod(s.c_str(), &end);
        if (end == s.c_str() || *end != 0 || !(gb > 0.0 && gb <= 1024.0)) {
            err = "DS4_HELPER_GB: invalid pool size '" + s + "' (expected (0, 1024] GB)";
            return false;
        }
        caps.push_back((size_t) (gb * 1e9) & ~(size_t) 255);
    }
    out.resize(ids.size());
    for (size_t i = 0; i < ids.size(); ++i) {
        out[i].dev_id = ids[i];
        out[i].cap_bytes = caps[i];
    }
    return true;
}

// Parse DS4_HELPER_FAIL=<kind>[:<helper_idx>], e.g. "flags", "pool", "drop:1".
inline bool parse_helper_fail(const char* raw, std::string& kind, int& idx) {
    kind.clear();
    idx = 0;
    if (raw == nullptr || *raw == 0) return false;
    const char* col = std::strchr(raw, ':');
    if (col == nullptr) {
        kind = raw;
        idx = 0;
        return true;
    }
    kind.assign(raw, (size_t) (col - raw));
    char* end = nullptr;
    const long v = std::strtol(col + 1, &end, 10);
    if (end == col + 1 || *end != 0 || v < 0 || v >= kMaxHelpers) {
        kind.clear();
        idx = -1;
        return false;
    }
    idx = (int) v;
    return !kind.empty();
}

inline bool helper_fail_match(const char* raw, const char* want_kind, int helper_idx) {
    std::string k;
    int idx = -1;
    if (!parse_helper_fail(raw, k, idx)) return false;
    return k == want_kind && idx == helper_idx;
}

// Global hotness interleaved (round-robin) placement across H helpers:
//   - Every candidate expert is assigned to AT MOST ONE helper.
//   - Within each helper, assigned experts are sorted by (layer, e) and packed
//     contiguously (256-byte aligned) so each (layer, helper) slice is contiguous
//     for in-place prefill (DS4_HELPER_PROMPT).
inline void plan_helper_interleaved(const std::vector<size_t>& avail_caps,
                                    const std::vector<HelperCand>& sorted_cands,
                                    std::vector<HelperAssign>& out_assigns,
                                    std::vector<size_t>& out_used,
                                    std::vector<int>& out_counts,
                                    double& out_took, double& out_left) {
    const size_t H = avail_caps.size();
    out_assigns.clear();
    out_used.assign(H, 0);
    out_counts.assign(H, 0);
    out_took = 0.0;
    out_left = 0.0;
    if (H == 0) {
        for (const HelperCand& c : sorted_cands) out_left += c.share;
        return;
    }

    std::vector<std::vector<const HelperCand*>> per_h(H);
    size_t rr = 0;
    for (const HelperCand& x : sorted_cands) {
        const size_t b = (x.bytes + 255) & ~(size_t) 255;
        int picked = -1;
        for (size_t step = 0; step < H; ++step) {
            const size_t hi = (rr + step) % H;
            if (out_used[hi] + b <= avail_caps[hi]) {
                picked = (int) hi;
                break;
            }
        }
        if (picked < 0) {
            out_left += x.share;
            continue;
        }
        per_h[(size_t) picked].push_back(&x);
        out_used[(size_t) picked] += b;
        out_counts[(size_t) picked] += 1;
        out_took += x.share;
        rr = ((size_t) picked + 1) % H;
    }

    size_t total_n = 0;
    for (size_t hi = 0; hi < H; ++hi) total_n += per_h[hi].size();
    out_assigns.reserve(total_n);

    for (size_t hi = 0; hi < H; ++hi) {
        auto& vec = per_h[hi];
        std::sort(vec.begin(), vec.end(), [](const HelperCand* a, const HelperCand* b) {
            return a->layer != b->layer ? a->layer < b->layer : a->e < b->e;
        });
        size_t off = 0;
        for (const HelperCand* x : vec) {
            const size_t b = (x->bytes + 255) & ~(size_t) 255;
            out_assigns.push_back({(int) hi, x->layer, x->e, off, x->share, b});
            off += b;
        }
    }
}

// Tier accounting helpers: exclude static helper-owned trunk experts from CPU-lane/SSD totals
// so `disk_gb` only reflects genuine CPU-lane experts not held in host RAM.
inline int tier_cpu_experts(int n_exp, int n_vram, int n_helper_main) {
    const int rem = n_exp - n_vram - n_helper_main;
    return rem > 0 ? rem : 0;
}

inline double tier_disk_gb(int cpu_experts, int ram_experts, double cpu_blob) {
    const int on_disk = cpu_experts - ram_experts;
    return on_disk > 0 && cpu_blob > 0.0 ? (double) on_disk * cpu_blob / 1e9 : 0.0;
}

// Per-request gating for DS4_HELPER_PROMPT based on the request's actual new-token count
// (prompt_tokens - reused), NOT total context length.
// - max_t <= 0 disables the upper bound (backward-compatible default).
// - min_t <= 0 disables the lower bound (default).
// - Returns false if min_t > max_t when both are enabled, or if new_tokens <= 0.
inline bool helper_prompt_gate(int new_tokens, int min_t, int max_t) {
    if (new_tokens <= 0) return false;
    if (min_t > 0 && max_t > 0 && min_t > max_t) return false;
    if (min_t > 0 && new_tokens < min_t) return false;
    if (max_t > 0 && new_tokens > max_t) return false;
    return true;
}

}  // namespace maya::ds4::hpool
