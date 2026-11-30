// stress_gen: adversarial op stream for the FPGA book's read-after-write hazards.
//
//   stress_gen <outdir> <n_ops> <seed> <levels>  -> ops.bin, syms.txt (2 symbols)
//
// Tiny universes make consecutive ops collide constantly:
//   * a few hot hash buckets: refs are built so hash(ref) (the kernel's XOR fold) lands in
//     one of 3 buckets, filled to exactly 4 live orders (full, never overflowing)
//   * a few hot price levels, including both sides of L0-word boundaries (63/64, 127/128)
//   * ops on the same order back to back (add -> exec -> cancel -> replace -> delete)
//   * the best level is emptied over and over, so the best moves to another level
// Out-of-window and off-tick orders are placed where they can never be the true best
// (a permanent anchor order sits inside the window on each side), so the expected
// result is exactly RefBook's.
#include "../common/ops.h"
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

static uint32_t kernel_hash(uint64_t r) {   // must match hash() in hls/ob_kernel.cpp
    return (r & 0x3FFF) ^ ((r >> 14) & 0x3FFF) ^ ((r >> 28) & 0x3FFF) ^ ((r >> 42) & 0x3F);
}

int main(int argc, char **argv) {
    if (argc != 5) { fprintf(stderr, "usage: stress_gen outdir n_ops seed levels\n"); return 2; }
    std::string dir = argv[1];
    long n = atol(argv[2]);
    std::mt19937_64 rng(atoll(argv[3]));
    uint32_t L = atoi(argv[4]);
    const int NS = 2;
    const uint32_t base[NS] = {1000000, 2500000};   // $100.00, $250.00
    auto R = [&](uint64_t k) { return rng() % k; };

    struct Live { uint64_t ref; unsigned sym, bucket; };
    std::vector<Live> live;
    std::vector<int> bucket_live(1 << 14, 0);
    uint64_t counter = 1;
    // A fresh ref whose kernel hash is bucket b (and that has never been used).
    auto ref_in = [&](uint32_t b) {
        for (;;) {
            uint64_t c = counter++;
            uint64_t r = (c << 14) | ((b ^ c ^ (c >> 14) ^ (c >> 28)) & 0x3FFF);
            if (kernel_hash(r) == b && r) return r;
        }
    };
    const uint32_t hot[3] = {7, 4242, 16383};
    auto new_ref = [&](uint32_t &b) {
        b = hot[R(3)];
        if (bucket_live[b] >= 4 || R(4) == 0) do b = R(1 << 14); while (bucket_live[b] >= 4);
        return ref_in(b);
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
        uint32_t b; uint64_t r = new_ref(b);
        emit(make_op(OP_ADD, s, side, r, px, 1 + R(500)));
        live.push_back({r, s, b}); bucket_live[b]++;
        return live.size() - 1;
    };
    auto drop = [&](size_t i) { bucket_live[live[i].bucket]--; live[i] = live.back(); live.pop_back(); };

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
            if (R(2)) {
                uint32_t b; uint64_t r2 = new_ref(b);
                emit(make_op(OP_REPL_DEL, s, 0, r, 0, 0));
                emit(make_op(OP_REPL_ADD, s, 0, r2, price(s), 1 + R(500)));
                bucket_live[live[i].bucket]--; live[i].ref = r2; live[i].bucket = b; bucket_live[b]++;
            }
            if (R(2)) { emit(make_op(OP_DELETE, s, 0, live[i].ref, 0, 0)); drop(i); }
        } else if (k < 45) {                         // out-of-window / off-tick: never the best
            uint32_t px = side ? (R(2) ? base[s] + L * TICK + R(10) * TICK : base[s] + (L - 5) * TICK + 50)
                               : (R(2) && base[s] > 10 * TICK ? base[s] - (1 + R(5)) * TICK : base[s] + 50);
            add(s, side, px);
        } else if (k < 50) {                         // unknown ref
            emit(make_op(OP_EXEC, s, 0, (1ull << 45) + R(1000), 0, 10));
        } else {
            size_t i = R(live.size());
            uint64_t r = live[i].ref; unsigned ls = live[i].sym;
            int t = R(4);
            if (t == 0) { emit(make_op(OP_EXEC, ls, 0, r, 0, 1 + R(300))); }
            else if (t == 1) { emit(make_op(OP_CANCEL, ls, 0, r, 0, 1 + R(300))); }
            else if (t == 2) { emit(make_op(OP_DELETE, ls, 0, r, 0, 0)); drop(i); }
            else {
                uint32_t b; uint64_t r2 = new_ref(b);
                emit(make_op(OP_REPL_DEL, ls, 0, r, 0, 0));
                emit(make_op(OP_REPL_ADD, ls, 0, r2, price(ls), 1 + R(500)));
                bucket_live[live[i].bucket]--; live[i].ref = r2; live[i].bucket = b; bucket_live[b]++;
            }
        }
        // Executions/cancels may have emptied orders the generator still lists as live;
        // that is fine: ops on them become "unknown ref" no-ops in every book.
        // Bucket counts stay an upper bound, so no bucket ever exceeds 4 live orders.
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
