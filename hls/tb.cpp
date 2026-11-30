// Testbench: run ob_kernel on <dir>/ops.bin and compare every Tob with <dir>/tob_ref.bin
// (RefBook output from `cpu_book check`).
//
//   tb <dir> [max_ops] [clear_test]      (relative <dir> is taken under $OB_DATA)
//
// csim: full ITCH day + stress set. cosim: a prefix (max_ops) of each; the static
// arrays start at zero in RTL too, so cosim skips the clear call (1M cycles).
// clear_test=1 runs the data twice with a clear in between (csim only).
#include "ob.h"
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

    auto ops = slurp(dir + "/ops.bin"), ref = slurp(dir + "/tob_ref.bin");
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
        for (long i = 0; i < n; i++) {
            ap_uint<128> got = out[i / 4](128 * (i % 4) + 127, 128 * (i % 4));
            ap_uint<128> exp = 0;
            for (int b = 0; b < 16; b++) exp(8 * b + 7, 8 * b) = (unsigned char)ref[i * 16 + b];
            if (got != exp && bad++ < 10)
                printf("MISMATCH op %ld: expected bid %u x %u ask %u x %u, got bid %u x %u ask %u x %u\n", i,
                       (unsigned)exp(31, 0), (unsigned)exp(63, 32), (unsigned)exp(95, 64), (unsigned)exp(127, 96),
                       (unsigned)got(31, 0), (unsigned)got(63, 32), (unsigned)got(95, 64), (unsigned)got(127, 96));
        }
        printf("pass %d: %ld ops, %ld mismatches, overflows %llu, adds outside window %llu, unknown refs %llu\n",
               pass, n, bad, (unsigned long long)stats[0], (unsigned long long)stats[1],
               (unsigned long long)stats[2]);
    }
    printf(bad ? "TEST FAILED\n" : "TEST PASSED\n");
    return bad ? 1 : 0;
}
