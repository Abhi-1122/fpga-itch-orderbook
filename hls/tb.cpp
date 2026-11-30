// Testbench: run ob_kernel on <dir>/ops.bin and check every Tob (from `cpu_book check`):
//   * bit-exact against <dir>/tob_fast.bin (FastBook = CPU model of the same algorithm,
//     fallback flags included), and
//   * exact against <dir>/tob_ref.bin (RefBook) on every side not flagged for fallback.
//
//   tb <dir> [max_ops] [clear_test]      (relative <dir> is taken under $OB_DATA)
//
// csim: full ITCH day + stress set. cosim: a prefix (max_ops) of each; the static
// arrays start at zero in RTL too, so cosim skips the clear call (1M cycles).
// clear_test=1 runs the data twice with a clear in between (csim only).
#include "ob.h"
#include "../common/ops.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

static std::vector<char> slurp(const std::string &p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) { printf("cannot open %s\n", p.c_str()); exit(1); }
    return std::vector<char>(std::istreambuf_iterator<char>(f), {});
}

int main(int argc, char **argv) {
    std::string dir = argc > 1 ? argv[1] : "stress";
    if (dir[0] != '/' && getenv("OB_DATA")) dir = std::string(getenv("OB_DATA")) + "/" + dir;
    long max_ops = argc > 2 ? atol(argv[2]) : -1;
    bool clear_test = argc > 3 && atoi(argv[3]);

    auto ops = slurp(dir + "/ops.bin"), ref = slurp(dir + "/tob_ref.bin"), fast = slurp(dir + "/tob_fast.bin");
    long n = ops.size() / 16;
    if (max_ops > 0 && max_ops < n) n = max_ops;
    n = n / 4 * 4;

    std::vector<ap_uint<32>> bases(NSYM, 0);
    std::ifstream fs(dir + "/syms.txt");
    int slot, loc; std::string t; unsigned base; unsigned long long cnt;
    while (fs >> slot >> t >> loc >> base >> cnt) bases[slot] = base;

    std::vector<ap_uint<512>> in(n / 4), out(n / 4);
    for (long i = 0; i < n; i++) {
        ap_uint<128> w = 0;
        for (int b = 0; b < 16; b++) w(8 * b + 7, 8 * b) = (unsigned char)ops[i * 16 + b];
        in[i / 4](128 * (i % 4) + 127, 128 * (i % 4)) = w;
    }
    std::vector<ap_uint<64>> stats(4, 0);

    long bad = 0;
    for (int pass = 0; pass < (clear_test ? 2 : 1); pass++) {
        if (clear_test) ob_kernel(in.data(), out.data(), bases.data(), stats.data(), 0, 1);
        ob_kernel(in.data(), out.data(), bases.data(), stats.data(), (int)n, 0);
        long not_exact = 0; uint64_t flagged = 0;
        for (long i = 0; i < n; i++) {
            Tob got, f, r;
            ap_uint<128> g = out[i / 4](128 * (i % 4) + 127, 128 * (i % 4));
            got.bid_px = g(31, 0); got.bid_qty = g(63, 32); got.ask_px = g(95, 64); got.ask_qty = g(127, 96);
            std::memcpy(&f, &fast[i * 16], 16); std::memcpy(&r, &ref[i * 16], 16);
            bool ok_fast = got == f, ok_ref = tob_exact_where_unflagged(got, r, &flagged);
            not_exact += !ok_ref;
            if ((!ok_fast || !ok_ref) && bad++ < 10)
                printf("MISMATCH op %ld: fpga %08x x %u / %08x x %u, fast %08x x %u / %08x x %u, ref %u x %u / %u x %u\n",
                       i, got.bid_px, got.bid_qty, got.ask_px, got.ask_qty, f.bid_px, f.bid_qty, f.ask_px, f.ask_qty,
                       r.bid_px, r.bid_qty, r.ask_px, r.ask_qty);
        }
        printf("pass %d: %ld ops, %ld mismatches (%ld vs RefBook on unflagged sides), %llu sides flagged, "
               "overflows %llu, adds outside window %llu, unknown refs %llu\n",
               pass, n, bad, not_exact, (unsigned long long)flagged, (unsigned long long)stats[0],
               (unsigned long long)stats[1], (unsigned long long)stats[2]);
    }
    printf(bad ? "TEST FAILED\n" : "TEST PASSED\n");
    return bad ? 1 : 0;
}
