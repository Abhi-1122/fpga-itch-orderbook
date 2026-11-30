// cpu_book: run the CPU books on a converted ITCH day.
//
//   cpu_book check <dir> <levels>        FastBook vs RefBook on every op; writes <dir>/tob_ref.bin
//   cpu_book bench <dir> <levels> [reps] throughput + per-op latency (rdtsc) of both books
//
// <dir> holds ops.bin and syms.txt from itch_conv.
#include "fast_book.h"
#include "ref_book.h"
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

// TSC ticks per ns, measured against steady_clock (the TSC runs at a fixed rate,
// independent of the core's current clock, so /proc/cpuinfo "cpu MHz" is the wrong number).
static double tsc_per_ns() {
    auto t0 = std::chrono::steady_clock::now(); uint64_t c0 = __rdtsc();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    auto t1 = std::chrono::steady_clock::now(); uint64_t c1 = __rdtsc();
    return (double)(c1 - c0) / std::chrono::duration<double, std::nano>(t1 - t0).count();
}

static int check(const std::string &dir, int levels) {
    auto ops = load_ops(dir);
    auto base = load_bases(dir);
    RefBook ref(base.size());
    FastBook fast(base.size(), levels, base);
    std::vector<Tob> truth(ops.size());
    uint64_t mism = 0, outside = 0; size_t max_live = 0, max_lv = 0;
    for (size_t i = 0; i < ops.size(); i++) {
        truth[i] = ref.apply(ops[i]);
        Tob f = fast.apply(ops[i]);
        unsigned s = op_sym(ops[i]);
        // Is the true best outside the ladder window? (the one case the window can miss)
        uint64_t lo = base[s], hi = base[s] + (uint64_t)(levels - 1) * TICK;
        bool out = (truth[i].bid_px && (truth[i].bid_px < lo || truth[i].bid_px > hi)) ||
                   (truth[i].ask_px && (truth[i].ask_px < lo || truth[i].ask_px > hi));
        outside += out;
        if (f != truth[i] && mism++ < 5)
            fprintf(stderr, "mismatch op %zu sym %u: ref %u/%u %u/%u fast %u/%u %u/%u%s\n", i, s,
                    truth[i].bid_px, truth[i].bid_qty, truth[i].ask_px, truth[i].ask_qty,
                    f.bid_px, f.bid_qty, f.ask_px, f.ask_qty, out ? " (best outside window)" : "");
        max_live = std::max(max_live, ref.live_orders());
        max_lv = std::max(max_lv, ref.levels(s));
    }
    std::ofstream(dir + "/tob_ref.bin", std::ios::binary).write((const char *)truth.data(), truth.size() * sizeof(Tob));
    printf("ops %zu  symbols %zu  levels/side %d\n", ops.size(), base.size(), levels);
    printf("max live orders %zu  max price levels of one symbol %zu\n", max_live, max_lv);
    printf("ops with true best outside window %llu\n", (unsigned long long)outside);
    printf("FastBook vs RefBook mismatches %llu  -> %s\n", (unsigned long long)mism, mism ? "FAIL" : "PASS");
    return mism ? 1 : 0;
}

template <class Book> static void bench_one(const char *name, const std::vector<Op> &ops, Book make(), int reps, double tpn) {
    // Throughput: whole-day replay, best of reps.
    double best_ns = 1e30; uint64_t sink = 0;
    for (int r = 0; r < reps; r++) {
        Book b = make();
        auto t0 = std::chrono::steady_clock::now();
        for (const Op &o : ops) { Tob t = b.apply(o); sink += t.bid_px ^ t.ask_qty; }
        best_ns = std::min(best_ns, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count());
    }
    // Per-op latency: rdtsc around each apply(), probe overhead subtracted, nothing trimmed.
    std::vector<uint32_t> cyc(ops.size());
    uint64_t probe = ~0ull;
    for (int k = 0; k < 100000; k++) {
        _mm_lfence(); uint64_t a = __rdtsc(); _mm_lfence();
        _mm_lfence(); uint64_t b = __rdtsc(); _mm_lfence();
        probe = std::min(probe, b - a);
    }
    Book b = make();
    for (size_t i = 0; i < ops.size(); i++) {
        _mm_lfence(); uint64_t a = __rdtsc(); _mm_lfence();
        Tob t = b.apply(ops[i]);
        _mm_lfence(); uint64_t c = __rdtsc(); _mm_lfence();
        sink += t.bid_qty;
        cyc[i] = (uint32_t)std::min<uint64_t>(c - a - std::min(c - a, probe), UINT32_MAX);
    }
    std::sort(cyc.begin(), cyc.end());
    auto pct = [&](double p) { return cyc[std::min(cyc.size() - 1, (size_t)(p / 100 * cyc.size()))] / tpn; };
    printf("%-9s %8.1f Mops/s  %6.1f ns/op | latency ns: p50 %6.1f  p99 %7.1f  p99.9 %7.1f  p99.99 %8.1f  max %9.1f\n",
           name, ops.size() / best_ns * 1e3, best_ns / ops.size(), pct(50), pct(99), pct(99.9), pct(99.99),
           cyc.back() / tpn);
    if (sink == 42) printf(" ");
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
