// stress_gen: adversarial op stream for the FPGA book's read-after-write hazards.
//
//   stress_gen <outdir> <n_ops> <seed> <levels>  -> ops.bin, syms.txt (2 symbols)
//
// Tiny universes make consecutive ops collide constantly:
//   * a few hot hash buckets in BOTH hash tables: refs are built (by inverting the kernel's
//     multiplicative hash) to land in one of 3 buckets of table 1 or table 2. A ref is only
//     used if one of its two buckets is sure to have room, so the kernel never overflows.
//   * a few hot price levels, including both sides of L0-word boundaries (63/64, 127/128)
//   * ops on the same order back to back (add -> exec -> cancel -> replace -> delete)
//   * the best level is emptied over and over, so the best moves to another level
// Out-of-window and off-tick orders exercise the fallback flags: most are on the "worse"
// side of the window (a permanent anchor order inside the window keeps them from being the
// best), a few are "better" and force the flag while they live.
#include "../common/ops.h"
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>


// Must match hash()/HK1/HK2/NB_BITS in hls/.
static const uint64_t M48 = (1ull << 48) - 1, HK[2] = {0x9E3779B97F4Bull, 0xC2B2AE3D27D5ull};
static const int NB_BITS = 16;
static uint32_t bucket(uint64_t r, int t) { return (uint32_t)(((r * HK[t]) & M48) >> (48 - NB_BITS)); }
static uint64_t inv48(uint64_t k) { uint64_t x = k; for (int i = 0; i < 6; i++) x *= 2 - k * x; return x & M48; }

int main(int argc, char **argv) {
    if (argc != 5) { fprintf(stderr, "usage: stress_gen outdir n_ops seed levels\n"); return 2; }
    std::string dir = argv[1];
    long n = atol(argv[2]);
    std::mt19937_64 rng(atoll(argv[3]));
    uint32_t L = atoi(argv[4]);
    const int NS = 2;
    const uint32_t base[NS] = {1000000, 2500000};   // $100.00, $250.00
    auto R = [&](uint64_t k) { return rng() % k; };

    struct Live { uint64_t ref; unsigned sym; uint32_t b1, b2; };
    std::vector<Live> live;
    // Upper bounds on bucket occupancy: every order is counted in both of its buckets,
    // so a count < 4 guarantees that bucket really has a free way.
    std::vector<int> c1(1 << NB_BITS, 0), c2(1 << NB_BITS, 0);
    const uint32_t hot[3] = {7, 4242, (1u << NB_BITS) - 1};
    const uint64_t kinv[2] = {inv48(HK[0]), inv48(HK[1])};
    auto new_ref = [&](uint32_t &b1, uint32_t &b2) {
        for (;;) {
            int t = R(2);
            uint32_t b = R(4) ? hot[R(3)] : R(1 << NB_BITS);
            uint64_t m = (uint64_t)b << (48 - NB_BITS) | (rng() & ((1ull << (48 - NB_BITS)) - 1));
            uint64_t r = (m * kinv[t]) & M48;
            if (!r || r >= (1ull << 45)) continue;   // keep clear of anchor / unknown-ref ranges
            b1 = bucket(r, 0); b2 = bucket(r, 1);
            if (c1[b1] < 4 || c2[b2] < 4) return r;
        }
    };
    // Hot levels around L0 word boundaries plus a few random in-window levels.
    auto price = [&](unsigned s) {
        static const uint32_t lv[] = {20, 63, 64, 127, 128, 129, 200, 201};
        uint32_t i = R(5) ? lv[R(8)] : 12 + R(L - 24);
        return base[s] + i * TICK;
    };

    std::vector<Op> ops;
    auto emit = [&](const Op &o) { ops.push_back(o); };
    // Anchors: never touched again (refs far above the counter range).
    for (unsigned s = 0; s < NS; s++) {
        emit(make_op(OP_ADD, s, 0, (1ull << 46) + 2 * s, base[s] + 10 * TICK, 100));
        emit(make_op(OP_ADD, s, 1, (1ull << 46) + 2 * s + 1, base[s] + (L - 11) * TICK, 100));
    }
    auto add = [&](unsigned s, unsigned side, uint32_t px) {
        uint32_t b1, b2; uint64_t r = new_ref(b1, b2);
        emit(make_op(OP_ADD, s, side, r, px, 1 + R(500)));
        live.push_back({r, s, b1, b2}); c1[b1]++; c2[b2]++;
        return live.size() - 1;
    };
    auto drop = [&](size_t i) { c1[live[i].b1]--; c2[live[i].b2]--; live[i] = live.back(); live.pop_back(); };
    auto replace = [&](size_t i, unsigned s) {   // U: same order, new ref, new price
        uint32_t b1, b2; uint64_t r2 = new_ref(b1, b2);
        emit(make_op(OP_REPL_DEL, s, 0, live[i].ref, 0, 0));
        emit(make_op(OP_REPL_ADD, s, 0, r2, price(s), 1 + R(500)));
        c1[live[i].b1]--; c2[live[i].b2]--;
        live[i].ref = r2; live[i].b1 = b1; live[i].b2 = b2; c1[b1]++; c2[b2]++;
    };

    while ((long)ops.size() < n) {
        unsigned s = R(NS), side = R(2);
        int k = R(100);
        if (live.size() > 64) {                      // keep the universe tiny: delete
            size_t i = R(live.size());
            emit(make_op(OP_DELETE, live[i].sym, 0, live[i].ref, 0, 0)); drop(i);
        } else if (live.size() < 8 || k < 25) {
            add(s, side, price(s));
        } else if (k < 35) {                         // same order, back to back
            size_t i = add(s, side, price(s));
            uint64_t r = live[i].ref;
            emit(make_op(OP_EXEC, s, 0, r, 0, 1 + R(50)));
            emit(make_op(OP_CANCEL, s, 0, r, 0, 1 + R(50)));
            if (R(2)) replace(i, s);
            if (R(2)) { emit(make_op(OP_DELETE, s, 0, live[i].ref, 0, 0)); drop(i); }
        } else if (k < 45) {                         // out of window: mostly "worse", a few "better"
            uint32_t px;
            if (R(8)) px = side ? base[s] + (L + R(10)) * TICK : base[s] - (1 + R(5)) * TICK;
            else if (R(2)) px = side ? base[s] + (L - 5) * TICK + 50 : base[s] + 50;   // off-tick
            else px = side ? base[s] - (1 + R(5)) * TICK : base[s] + (L + R(10)) * TICK;   // beyond the far end
            add(s, side, px);
        } else if (k < 50) {                         // unknown ref
            emit(make_op(OP_EXEC, s, 0, (1ull << 45) + R(1000), 0, 10));   // never issued as a real ref
        } else {
            size_t i = R(live.size());
            uint64_t r = live[i].ref; unsigned ls = live[i].sym;
            int t = R(4);
            if (t == 0) { emit(make_op(OP_EXEC, ls, 0, r, 0, 1 + R(300))); }
            else if (t == 1) { emit(make_op(OP_CANCEL, ls, 0, r, 0, 1 + R(300))); }
            else if (t == 2) { emit(make_op(OP_DELETE, ls, 0, r, 0, 0)); drop(i); }
            else replace(i, ls);
        }
        // Executions/cancels may have emptied orders the generator still lists as live;
        // that is fine: ops on them become "unknown ref" no-ops in every book.
        // The bucket counts stay upper bounds, so the kernel never overflows.
    }
    ops.resize(n / 4 * 4);
    FILE *f = fopen((dir + "/ops.bin").c_str(), "wb");
    fwrite(ops.data(), sizeof(Op), ops.size(), f); fclose(f);
    f = fopen((dir + "/syms.txt").c_str(), "w");
    for (int s = 0; s < NS; s++) fprintf(f, "%d STRESS%d %d %u 0\n", s, s, s, base[s]);
    fclose(f);
    fprintf(stderr, "%zu ops\n", ops.size());
    return 0;
}
