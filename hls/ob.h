#pragma once
// Order book kernel: parameters and stream token types.
#include <ap_int.h>
#include <hls_stream.h>
#include "../common/ops.h"     // TICK, op/Tob layouts

// ── Sizing ────────────────────────────────────────────────────────────────────
constexpr int SYM_BITS = 6;                    // 64 symbols
constexpr int LVL_BITS = 13;                   // 8192 levels per side ($81.92 of $0.01 ticks)
constexpr int NB_BITS  = 16;                   // 2 tables x 65536 buckets x 4 ways = 524288 live orders
constexpr int NSYM = 1 << SYM_BITS, L = 1 << LVL_BITS, NB = 1 << NB_BITS;
constexpr int W = L / 64;                      // L0 bitmap words per side; L1 is W bits
constexpr int WAYS = 4;
constexpr int FW = 6;                          // forwarding history depth (>= read-to-write distance)
constexpr unsigned long long HK1 = 0x9E3779B97F4Bull, HK2 = 0xC2B2AE3D27D5ull;   // odd 48-bit hash multipliers

typedef ap_uint<SYM_BITS + 1> book_t;          // {sym, side}: one side of one symbol's book
typedef ap_uint<LVL_BITS> idx_t;
typedef ap_uint<LVL_BITS - 6> word_t;          // L0 word index within one side

// ── Tokens between stages ─────────────────────────────────────────────────────
// Every stage passes the fields later stages need; one token per op all the way down.
struct Pre {          // prep -> orders: the op plus everything computable from it alone
    ap_uint<48> ref; ap_uint<SYM_BITS> sym; ap_uint<3> type; ap_uint<1> side; ap_uint<32> shares;
    ap_uint<32> base;                  // price of level 0 for this symbol
    ap_uint<NB_BITS> a1, a2;           // bucket in table 1 / table 2
    ap_uint<LVL_BITS> tick;            // (price - base) / 100, unmirrored
    bool inwin;                        // on a tick inside the window
    bool worse_b, worse_a;             // outside on the "worse" end if a bid / if an ask
};
struct Delta {        // orders -> ladder: change level idx of book bk by dq
    book_t bk;        // book whose top of book is reported (op's symbol, touched side)
    idx_t idx;        // ladder index (asks mirrored: best is the highest index on both sides)
    ap_int<33> dq;    // signed share change
    bool lv;          // true if a ladder level changes
    ap_uint<32> base; // price of level 0 for this symbol, carried along for the final price
    ap_int<2> od;     // change in live out-of-window orders of bk (+1 add, -1 gone, 0)
    bool ob;          // ... of the "better" class (else "worse")
};
struct Level {        // ladder -> l0_update: level idx now holds q shares; qp: its 2-level pair word
    book_t bk; idx_t idx; ap_uint<32> q; ap_uint<64> qp; bool lv; ap_uint<32> base; ap_int<2> od; bool ob;
};
struct Word {         // l0_update -> l1_update: plus the new L0 word holding idx
    book_t bk; idx_t idx; ap_uint<64> qp; bool lv; ap_uint<32> base; ap_int<2> od; bool ob; ap_uint<64> w;
};
struct Top {          // l1_update -> best_read: plus which L0 word holds the best level
    book_t bk; idx_t idx; ap_uint<64> qp; bool lv; ap_uint<32> base; ap_uint<64> w;
    bool any; word_t wb; bool flag;   // flag: this side needs the software fallback
};
struct Best {         // best_read -> assemble: plus the best level itself
    book_t bk; idx_t idx; ap_uint<64> qp; bool lv; ap_uint<32> base;
    bool any; idx_t best; bool flag;
};

extern "C" void ob_kernel(const ap_uint<512> *ops, ap_uint<512> *tobs, const ap_uint<32> *bases,
                          ap_uint<64> *stats, int n, int clear);
