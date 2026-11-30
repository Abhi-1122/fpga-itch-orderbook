#pragma once
// CPU benchmark helpers shared by cpu_book (local) and the FPGA host (card machine).
#include "../common/ops.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>
#include <x86intrin.h>

struct BenchResult { double mops, ns_per_op, p50, p99, p999, p9999, max; };

// TSC ticks per ns, measured against steady_clock (the TSC runs at a fixed rate,
// independent of the core's current clock, so /proc/cpuinfo "cpu MHz" is the wrong number).
static double tsc_per_ns() {
    auto t0 = std::chrono::steady_clock::now(); uint64_t c0 = __rdtsc();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    auto t1 = std::chrono::steady_clock::now(); uint64_t c1 = __rdtsc();
    return (double)(c1 - c0) / std::chrono::duration<double, std::nano>(t1 - t0).count();
}

template <class Book> static BenchResult bench_one(const char *name, const std::vector<Op> &ops, Book make(), int reps, double tpn) {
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
    return {ops.size() / best_ns * 1e3, best_ns / ops.size(), pct(50), pct(99), pct(99.9), pct(99.99), cyc.back() / tpn};
}

