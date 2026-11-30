// host: run the order book kernel on the U50 and verify it against the CPU reference.
//
//   ./host [design.xclbin] [reps]       inputs/ops.bin, inputs/syms.txt
//
// 1. RefBook (plain std::map) and FastBook (CPU model of the kernel's algorithm) replay the day.
// 2. CPU baselines on this machine: RefBook and FastBook throughput + per-op latency.
// 3. FPGA: ops copied to HBM once; per rep: clear, then a timed run of the whole day.
//    Every Tob of every rep must equal FastBook's bit for bit (fallback flags included) and
//    RefBook's on every side not flagged for the software fallback.
// 4. Small-batch round trips (4 ops) show the PCIe + XRT cost of a host-driven kernel.
// Writes metrics.txt and prints one RESULT line.
#include "../common/ops.h"
#include "../ref/bench.h"
#include "../ref/fast_book.h"
#include "../ref/ref_book.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>
#include "xrt/xrt_bo.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_kernel.h"

constexpr int NSYM = 64, LEVELS = 8192;   // must match hls/ob.h

static double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

static std::vector<uint32_t> g_base;
static RefBook make_ref() { return RefBook(NSYM); }
static FastBook make_fast() { return FastBook(NSYM, LEVELS, g_base); }   // 2^19 slots, as many as the kernel

int main(int argc, char **argv) {
    std::string xclbin = argc > 1 ? argv[1] : "design.xclbin";
    int reps = argc > 2 ? atoi(argv[2]) : 5;
    try {
        // ── Inputs ────────────────────────────────────────────────────────────
        std::ifstream f("inputs/ops.bin", std::ios::binary | std::ios::ate);
        if (!f) throw std::runtime_error("cannot open inputs/ops.bin");
        size_t n_real = f.tellg() / sizeof(Op);
        size_t n = (n_real + 3) / 4 * 4;                        // kernel takes 4 ops per beat
        std::vector<Op> ops(n, make_op(OP_NOP, 0, 0, 0, 0, 0));
        f.seekg(0); f.read((char *)ops.data(), n_real * sizeof(Op));
        g_base.assign(NSYM, 0);
        std::ifstream fs("inputs/syms.txt");
        int slot, loc; std::string t; uint32_t base; unsigned long long cnt;
        while (fs >> slot >> t >> loc >> base >> cnt) g_base[slot] = base;

        // ── Expected output ───────────────────────────────────────────────────
        auto t0 = std::chrono::steady_clock::now();
        std::vector<Tob> expect(n), fexp(n);
        { RefBook ref = make_ref(); for (size_t i = 0; i < n; i++) expect[i] = ref.apply(ops[i]); }
        { FastBook fb = make_fast(); for (size_t i = 0; i < n; i++) fexp[i] = fb.apply(ops[i]); }
        printf("CPU expected output: %zu ops in %.1f ms\n", n, ms_since(t0));

        // ── CPU baselines on this machine ─────────────────────────────────────
        double tpn = tsc_per_ns();
        printf("CPU: TSC %.3f GHz\n", tpn);
        BenchResult cref = bench_one<RefBook>("RefBook", ops, make_ref, 3, tpn);
        BenchResult cfast = bench_one<FastBook>("FastBook", ops, make_fast, 3, tpn);

        // ── FPGA ──────────────────────────────────────────────────────────────
        xrt::device dev(0);
        auto uuid = dev.load_xclbin(xclbin);
        xrt::kernel k(dev, uuid, "ob_kernel");
        xrt::bo b_ops(dev, n * 16, k.group_id(0)), b_tobs(dev, n * 16, k.group_id(1)),
                b_base(dev, NSYM * 4, k.group_id(2)), b_stats(dev, 4 * 8, k.group_id(3));
        b_ops.write(ops.data()); b_ops.sync(XCL_BO_SYNC_BO_TO_DEVICE);
        b_base.write(g_base.data()); b_base.sync(XCL_BO_SYNC_BO_TO_DEVICE);

        std::vector<double> run_ms;
        std::vector<Tob> got(n);
        long mism_total = 0;
        uint64_t st[4] = {}, flagged = 0;
        for (int r = 0; r < reps; r++) {
            k(b_ops, b_tobs, b_base, b_stats, 0, 1).wait();              // clear the book
            auto t1 = std::chrono::steady_clock::now();
            auto run = k(b_ops, b_tobs, b_base, b_stats, (int)n, 0);
            run.wait();
            run_ms.push_back(ms_since(t1));
            b_tobs.sync(XCL_BO_SYNC_BO_FROM_DEVICE); b_tobs.read(got.data());
            long m = 0;
            flagged = 0;
            for (size_t i = 0; i < n; i++)
                if (!(got[i] == fexp[i] && tob_exact_where_unflagged(got[i], expect[i], &flagged)) && m++ < 5)
                    printf("rep %d mismatch op %zu: expected %u x %u / %u x %u, got %u x %u / %u x %u\n", r, i,
                           expect[i].bid_px, expect[i].bid_qty, expect[i].ask_px, expect[i].ask_qty,
                           got[i].bid_px, got[i].bid_qty, got[i].ask_px, got[i].ask_qty);
            mism_total += m;
            b_stats.sync(XCL_BO_SYNC_BO_FROM_DEVICE); b_stats.read(st);
            printf("FPGA rep %d: %.3f ms, %ld mismatches, %llu sides flagged\n", r, run_ms.back(), m,
                   (unsigned long long)flagged);
        }
        std::sort(run_ms.begin(), run_ms.end());
        double med = run_ms[run_ms.size() / 2];

        // Round trip of a 4-op kernel call: what a host-driven (PCIe) design pays per batch.
        std::vector<double> rt;
        for (int r = 0; r < 200; r++) {
            auto t1 = std::chrono::steady_clock::now();
            b_ops.sync(XCL_BO_SYNC_BO_TO_DEVICE, 64, 0);
            k(b_ops, b_tobs, b_base, b_stats, 4, 0).wait();
            b_tobs.sync(XCL_BO_SYNC_BO_FROM_DEVICE, 64, 0);
            rt.push_back(ms_since(t1) * 1e3);
        }
        std::sort(rt.begin(), rt.end());

        // ── Report ────────────────────────────────────────────────────────────
        std::ofstream m("metrics.txt");
        m << "ops " << n << "\nreps " << reps << "\nmismatches " << mism_total << "\nsides_flagged " << flagged
          << "\nfpga_ms_median " << med << "\nfpga_ms_min " << run_ms.front()
          << "\nfpga_mops " << n / med / 1e3 << "\nfpga_ns_per_op " << med * 1e6 / n
          << "\nhash_overflows " << st[0] << "\nadds_outside_window " << st[1] << "\nunknown_refs " << st[2]
          << "\npcie_roundtrip_4ops_us_p50 " << rt[rt.size() / 2] << "\npcie_roundtrip_4ops_us_p99 " << rt[rt.size() * 99 / 100]
          << "\ncpu_tsc_ghz " << tpn;
        for (auto &[name, b] : {std::pair<const char *, BenchResult>{"cpu_ref", cref}, {"cpu_fast", cfast}})
            m << "\n" << name << "_mops " << b.mops << "\n" << name << "_p50_ns " << b.p50 << "\n" << name << "_p99_ns "
              << b.p99 << "\n" << name << "_p999_ns " << b.p999 << "\n" << name << "_p9999_ns " << b.p9999
              << "\n" << name << "_max_ns " << b.max;
        m << "\npass " << (mism_total == 0) << "\n";
        printf("RESULT: %s ops=%zu reps=%d mismatches=%ld fpga=%.3f ms (%.1f Mops/s) cpu_fast=%.1f Mops/s "
               "cpu_ref=%.1f Mops/s pcie_rt_p50=%.1f us overflows=%llu\n",
               mism_total ? "FAIL" : "PASS", n, reps, mism_total, med, n / med / 1e3, cfast.mops, cref.mops,
               rt[rt.size() / 2], (unsigned long long)st[0]);
        return mism_total ? 1 : 0;
    } catch (const std::exception &e) {
        fprintf(stderr, "host error: %s\n", e.what());
        return 3;
    }
}
