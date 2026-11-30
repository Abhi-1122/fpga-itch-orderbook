// host: run the order book kernel on the U50 and verify it against the CPU reference.
//
//   ./host [design.xclbin] [reps]       inputs/ops.bin (or ops.bin.zst), inputs/syms.txt
//
// 1. RefBook (plain std::map) and FastBook (CPU model of the kernel's algorithm) replay the day.
// 2. CPU baselines on this machine: RefBook and FastBook throughput + per-op latency.
// 3. FPGA: per rep: clear, then the day in chunks of CHUNK ops (one HBM pseudo-channel holds
//    256 MB). The book lives in on-chip RAM and persists across calls, so chunking does not
//    change the result. Only kernel execution is timed, not the PCIe copies between chunks.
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
#include <cstring>
#include <fstream>
#include <string>
#include <vector>
#include <zstd.h>
#include "xrt/xrt_bo.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_kernel.h"

constexpr int NSYM = 64, LEVELS = 8192;   // must match hls/ob.h
constexpr size_t CHUNK = 8 << 20;         // ops per kernel call: 128 MB in, 128 MB out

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
        // A full NASDAQ day is 743 MB raw; zstd brings it under the 256 MiB upload cap.
        bool zst = std::ifstream("inputs/ops.bin.zst").good();
        std::ifstream f(zst ? "inputs/ops.bin.zst" : "inputs/ops.bin", std::ios::binary | std::ios::ate);
        if (!f) throw std::runtime_error("cannot open inputs/ops.bin[.zst]");
        std::vector<char> raw(f.tellg());
        f.seekg(0); f.read(raw.data(), raw.size());
        size_t bytes = zst ? ZSTD_getFrameContentSize(raw.data(), raw.size()) : raw.size();
        if (bytes == ZSTD_CONTENTSIZE_UNKNOWN || bytes == ZSTD_CONTENTSIZE_ERROR) throw std::runtime_error("bad zstd frame");
        size_t n_real = bytes / sizeof(Op);
        size_t n = (n_real + 3) / 4 * 4;                        // kernel takes 4 ops per beat
        std::vector<Op> ops(n, make_op(OP_NOP, 0, 0, 0, 0, 0));
        if (!zst) memcpy(ops.data(), raw.data(), bytes);
        else if (ZSTD_decompress(ops.data(), bytes, raw.data(), raw.size()) != bytes) throw std::runtime_error("zstd decompress failed");
        std::vector<char>().swap(raw);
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
        std::string cpu, line;
        for (std::ifstream ci("/proc/cpuinfo"); std::getline(ci, line);)
            if (!line.rfind("model name", 0)) { cpu = line.substr(line.find(':') + 2); break; }
        printf("CPU: %s, TSC %.3f GHz\n", cpu.c_str(), tpn);
        BenchResult cref = bench_one<RefBook>("RefBook", ops, make_ref, 3, tpn);
        BenchResult cfast = bench_one<FastBook>("FastBook", ops, make_fast, 3, tpn);

        // ── FPGA ──────────────────────────────────────────────────────────────
        xrt::device dev(0);
        auto uuid = dev.load_xclbin(xclbin);
        xrt::kernel k(dev, uuid, "ob_kernel");
        size_t cn = std::min(n, CHUNK);
        xrt::bo b_ops(dev, cn * 16, k.group_id(0)), b_tobs(dev, cn * 16, k.group_id(1)),
                b_base(dev, NSYM * 4, k.group_id(2)), b_stats(dev, 4 * 8, k.group_id(3));
        b_base.write(g_base.data()); b_base.sync(XCL_BO_SYNC_BO_TO_DEVICE);

        std::vector<double> run_ms;
        std::vector<Tob> got(n);
        long mism_total = 0;
        uint64_t st[4] = {}, flagged = 0;
        for (int r = 0; r < reps; r++) {
            k(b_ops, b_tobs, b_base, b_stats, 0, 1).wait();              // clear the book
            double ms = 0;
            st[0] = st[1] = st[2] = 0;
            for (size_t c = 0; c < n; c += cn) {
                size_t m = std::min(cn, n - c);
                b_ops.write(&ops[c], m * 16, 0); b_ops.sync(XCL_BO_SYNC_BO_TO_DEVICE, m * 16, 0);
                auto t1 = std::chrono::steady_clock::now();
                k(b_ops, b_tobs, b_base, b_stats, (int)m, 0).wait();
                ms += ms_since(t1);
                b_tobs.sync(XCL_BO_SYNC_BO_FROM_DEVICE, m * 16, 0); b_tobs.read(&got[c], m * 16, 0);
                uint64_t cs[4];
                b_stats.sync(XCL_BO_SYNC_BO_FROM_DEVICE); b_stats.read(cs);
                for (int j = 0; j < 3; j++) st[j] += cs[j];
            }
            run_ms.push_back(ms);
            long m = 0;
            flagged = 0;
            for (size_t i = 0; i < n; i++)
                if (!(got[i] == fexp[i] && tob_exact_where_unflagged(got[i], expect[i], &flagged)) && m++ < 5)
                    printf("rep %d mismatch op %zu: expected %u x %u / %u x %u, got %u x %u / %u x %u\n", r, i,
                           expect[i].bid_px, expect[i].bid_qty, expect[i].ask_px, expect[i].ask_qty,
                           got[i].bid_px, got[i].bid_qty, got[i].ask_px, got[i].ask_qty);
            mism_total += m;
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
          << "\ncpu_tsc_ghz " << tpn << "\ncpu_model " << cpu;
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
