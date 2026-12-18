#include "../src/ds4/ds4_helper_pool.hpp"

#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace maya::ds4::hpool;

static int g_fails = 0;

#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, msg);                   \
            ++g_fails;                                                                             \
        }                                                                                          \
    } while (0)

static void test_parse_specs() {
    std::vector<HelperSpec> out;
    std::string err;

    // 1. Single helper (backward compatible)
    CHECK(parse_helper_specs("1", "24.5", 3, false, out, err), "single helper parse");
    CHECK(out.size() == 1 && out[0].dev_id == 1 && out[0].cap_bytes == ((size_t) (24.5 * 1e9) & ~(size_t) 255),
          "single helper values");

    // 2. Two helpers with explicit per-card GB
    CHECK(parse_helper_specs("1, 2", "24.5, 22.0", 3, false, out, err), "two helpers explicit GB");
    CHECK(out.size() == 2 && out[0].dev_id == 1 && out[1].dev_id == 2, "two helpers IDs");
    CHECK(out[0].cap_bytes > out[1].cap_bytes, "two helpers distinct GB");

    // 3. Two helpers with single broadcast GB
    CHECK(parse_helper_specs("1,2", "24.5", 3, false, out, err), "two helpers broadcast GB");
    CHECK(out.size() == 2 && out[0].cap_bytes == out[1].cap_bytes, "broadcast GB equal");

    // 4. Reject duplicate GPU by default
    CHECK(!parse_helper_specs("1,1", "10,10", 3, false, out, err), "reject dup when allow_dup=false");

    // 5. Allow duplicate GPU when allow_dup=true (virtual dual-helper test mode)
    CHECK(parse_helper_specs("1,1", "10,10", 2, true, out, err), "allow dup when allow_dup=true");
    CHECK(out.size() == 2 && out[0].dev_id == 1 && out[1].dev_id == 1, "dup IDs preserved");

    // 6. Reject mismatched GB count, out-of-range GPU, invalid numbers
    CHECK(!parse_helper_specs("1,2", "10,10,10", 3, false, out, err), "reject mismatched GB count");
    CHECK(!parse_helper_specs("1,3", "10,10", 3, false, out, err), "reject out-of-range GPU");
    CHECK(!parse_helper_specs("1", "0", 3, false, out, err), "reject 0 GB");
    CHECK(!parse_helper_specs("1", "-5", 3, false, out, err), "reject negative GB");
    CHECK(!parse_helper_specs("1,2,3,4,5,6,7,8,9", "1", 10, false, out, err), "reject > kMaxHelpers");
}

static void test_parse_fail() {
    std::string k;
    int idx = -1;
    CHECK(parse_helper_fail("flags", k, idx) && k == "flags" && idx == 0, "default fail idx 0");
    CHECK(parse_helper_fail("pool:1", k, idx) && k == "pool" && idx == 1, "indexed pool:1");
    CHECK(parse_helper_fail("drop:2", k, idx) && k == "drop" && idx == 2, "indexed drop:2");
    CHECK(helper_fail_match("drop:1", "drop", 1), "helper_fail_match true");
    CHECK(!helper_fail_match("drop:1", "drop", 0), "helper_fail_match wrong idx");
    CHECK(!parse_helper_fail("drop:99", k, idx), "reject out-of-range fail idx");
    CHECK(!parse_helper_fail("", k, idx), "reject empty fail");
}

static void test_interleaved_plan() {
    // 100 candidates across 4 layers, descending hotness
    std::vector<HelperCand> cands;
    for (int i = 0; i < 100; ++i) {
        cands.push_back({i % 4, i / 4, 1.0 / (double) (i + 1), 1024, false});
    }
    std::vector<size_t> caps = {20 * 1024, 30 * 1024};   // helper 0 fits 20, helper 1 fits 30
    std::vector<HelperAssign> assigns;
    std::vector<size_t> used;
    std::vector<int> counts;
    double took = 0.0, left = 0.0;
    plan_helper_interleaved(caps, cands, assigns, used, counts, took, left);

    CHECK(counts[0] == 20 && counts[1] == 30, "exact per-helper counts");
    CHECK(used[0] == 20 * 1024 && used[1] == 30 * 1024, "exact per-helper bytes");
    CHECK(assigns.size() == 50, "total assigned == 50");
    CHECK(took > 0.0 && left > 0.0, "took and left accounted");

    // Verify uniqueness & contiguous (layer, e) ordering within each helper
    std::set<std::pair<int, int>> seen;
    std::map<int, size_t> expected_off;
    std::map<int, std::pair<int, int>> last_le;
    for (const HelperAssign& a : assigns) {
        auto key = std::make_pair(a.layer, a.e);
        CHECK(seen.insert(key).second, "expert assigned to at most one helper");
        CHECK(a.offset == expected_off[a.helper_idx], "contiguous offset per helper");
        expected_off[a.helper_idx] += a.bytes;
        if (last_le.count(a.helper_idx)) {
            CHECK(last_le[a.helper_idx] < key, "sorted by (layer, e) within helper");
        }
        last_le[a.helper_idx] = key;
    }

    // Verify top-40 hottest experts were strictly interleaved 20/20 before helper 0 filled
    int h0_top40 = 0, h1_top40 = 0;
    std::set<std::pair<int, int>> top40;
    for (int i = 0; i < 40; ++i) top40.insert({cands[i].layer, cands[i].e});
    for (const HelperAssign& a : assigns) {
        if (top40.count({a.layer, a.e})) {
            if (a.helper_idx == 0) ++h0_top40;
            else if (a.helper_idx == 1) ++h1_top40;
        }
    }
    CHECK(h0_top40 == 20 && h1_top40 == 20, "strict round-robin interleaving across top 40");
}

static void test_tier_accounting() {
    // 40 layers * 384 experts = 15360 total; 426 in lead VRAM; 2388 static trunk experts in helper pool; 12546 in RAM.
    const int cpu_n = tier_cpu_experts(15360, 426, 2388);
    CHECK(cpu_n == 12546, "tier_cpu_experts excludes helper-owned trunk experts");
    const double disk0 = tier_disk_gb(cpu_n, 12546, 16.49e6);
    CHECK(disk0 == 0.0, "disk_gb is 0 when all CPU-lane experts fit in RAM");
    // Partial RAM fit still reports genuine on-disk bytes
    const double disk_part = tier_disk_gb(cpu_n, 10000, 16.0e6);
    CHECK(disk_part > 40.7 && disk_part < 40.8, "disk_gb reflects genuine uncovered CPU-lane experts");
    // Clamps cleanly when n_vram + n_helper_main >= n_exp
    CHECK(tier_cpu_experts(384, 200, 200) == 0, "tier_cpu_experts clamps at 0");
    CHECK(tier_disk_gb(100, 120, 16.0e6) == 0.0, "tier_disk_gb clamps at 0");
}

static void test_prompt_gate() {
    // Default (min_t=0, max_t=0): allows any positive new_tokens
    CHECK(helper_prompt_gate(256, 0, 0), "default gate allows 256");
    CHECK(helper_prompt_gate(8192, 0, 0), "default gate allows 8192");
    CHECK(!helper_prompt_gate(0, 0, 0), "gate rejects 0 tokens");
    // MAX_T=4096 (typical dual-P40 crossover gate): allows <=4096, rejects >4096
    CHECK(helper_prompt_gate(512, 0, 4096), "max_t=4096 allows 512");
    CHECK(helper_prompt_gate(3050, 0, 4096), "max_t=4096 allows 200K-suffix 3050 new tokens");
    CHECK(helper_prompt_gate(4096, 0, 4096), "max_t=4096 allows exact boundary 4096");
    CHECK(!helper_prompt_gate(4097, 0, 4096), "max_t=4096 rejects 4097");
    CHECK(!helper_prompt_gate(8192, 0, 4096), "max_t=4096 rejects cold 8K");
    CHECK(!helper_prompt_gate(200478, 0, 4096), "max_t=4096 rejects cold 200K build");
    // MIN_T=384, MAX_T=4096: skips tiny prompts too
    CHECK(!helper_prompt_gate(256, 384, 4096), "min_t=384 skips 256");
    CHECK(helper_prompt_gate(384, 384, 4096), "min_t=384 allows boundary 384");
    CHECK(helper_prompt_gate(4096, 384, 4096), "min_t=384,max_t=4096 allows 4096");
    CHECK(!helper_prompt_gate(6144, 384, 4096), "min_t=384,max_t=4096 rejects 6144");
    // Invalid inverted bounds safely disable helper prompt
    CHECK(!helper_prompt_gate(1024, 5000, 4096), "inverted min_t > max_t disables gate");
}

int main() {
    test_parse_specs();
    test_parse_fail();
    test_interleaved_plan();
    test_tier_accounting();
    test_prompt_gate();
    if (g_fails == 0) {
        std::printf("ds4_helper_pool_test: ALL PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "ds4_helper_pool_test: %d FAILED\n", g_fails);
    return 1;
}
