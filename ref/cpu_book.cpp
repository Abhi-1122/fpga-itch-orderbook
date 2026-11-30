// cpu_book: run the CPU books on a converted ITCH day.
//
//   cpu_book check <dir> <levels>        FastBook vs RefBook on every op; writes <dir>/tob_ref.bin
//   cpu_book bench <dir> <levels> [reps] throughput + per-op latency (rdtsc) of both books
//
// <dir> holds ops.bin and syms.txt from itch_conv.
#include "fast_book.h"
#include "ref_book.h"
#include "bench.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>
#include <x86intrin.h>

static std::vector<Op> load_ops(const std::string &dir) {
    std::ifstream f(dir + "/ops.bin", std::ios::binary | std::ios::ate);
    if (!f) { fprintf(stderr, "cannot open %s/ops.bin\n", dir.c_str()); exit(1); }
    std::vector<Op> v(f.tellg() / sizeof(Op));
    f.seekg(0); f.read((char *)v.data(), v.size() * sizeof(Op));
    return v;
}
static std::vector<uint32_t> load_bases(const std::string &dir) {
    std::ifstream f(dir + "/syms.txt");
    std::vector<uint32_t> b;
    int slot, loc; std::string t; uint32_t base; unsigned long long n;
    while (f >> slot >> t >> loc >> base >> n) b.push_back(base);
    return b;
}

static int check(const std::string &dir, int levels) {
    auto ops = load_ops(dir);
    auto base = load_bases(dir);
    RefBook ref(base.size());
    FastBook fast(base.size(), levels, base);
    std::vector<Tob> truth(ops.size()), fastout(ops.size());
    uint64_t mism = 0, flagged = 0; size_t max_live = 0, max_lv = 0;
    for (size_t i = 0; i < ops.size(); i++) {
        truth[i] = ref.apply(ops[i]);
        fastout[i] = fast.apply(ops[i]);
        const Tob &t = truth[i], &f = fastout[i];
        if (!tob_exact_where_unflagged(f, t, &flagged) && mism++ < 5)
            fprintf(stderr, "mismatch op %zu sym %u: ref %u/%u %u/%u fast %u/%u %u/%u\n", i, op_sym(ops[i]),
                    t.bid_px, t.bid_qty, t.ask_px, t.ask_qty, f.bid_px, f.bid_qty, f.ask_px, f.ask_qty);
        max_live = std::max(max_live, ref.live_orders());
        max_lv = std::max(max_lv, ref.levels(op_sym(ops[i])));
    }
    std::ofstream(dir + "/tob_ref.bin", std::ios::binary).write((const char *)truth.data(), truth.size() * sizeof(Tob));
    std::ofstream(dir + "/tob_fast.bin", std::ios::binary).write((const char *)fastout.data(), fastout.size() * sizeof(Tob));
    printf("ops %zu  symbols %zu  levels/side %d\n", ops.size(), base.size(), levels);
    printf("max live orders %zu  max price levels of one symbol %zu\n", max_live, max_lv);
    printf("sides flagged for software fallback %llu of %zu (%.4f%%)\n", (unsigned long long)flagged,
           2 * ops.size(), 100.0 * flagged / (2 * ops.size()));
    printf("FastBook vs RefBook mismatches on unflagged sides %llu  -> %s\n", (unsigned long long)mism,
           mism ? "FAIL" : "PASS");
    return mism ? 1 : 0;
}

static std::vector<uint32_t> g_base; static int g_levels;
static RefBook make_ref() { return RefBook(g_base.size()); }
static FastBook make_fast() { return FastBook(g_base.size(), g_levels, g_base); }

int main(int argc, char **argv) {
    if (argc >= 4 && !strcmp(argv[1], "check")) return check(argv[2], atoi(argv[3]));
    if (argc >= 4 && !strcmp(argv[1], "bench")) {
        auto ops = load_ops(argv[2]);
        g_base = load_bases(argv[2]); g_levels = atoi(argv[3]);
        int reps = argc > 4 ? atoi(argv[4]) : 3;
        double tpn = tsc_per_ns();
        printf("ops %zu  TSC %.3f GHz (calibrated)\n", ops.size(), tpn);
        bench_one<RefBook>("RefBook", ops, make_ref, reps, tpn);
        bench_one<FastBook>("FastBook", ops, make_fast, reps, tpn);
        return 0;
    }
    fprintf(stderr, "usage: cpu_book check|bench <dir> <levels> [reps]\n");
    return 2;
}
