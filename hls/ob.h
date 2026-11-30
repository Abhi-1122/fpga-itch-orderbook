#pragma once
// Order book kernel: parameters and stream token types.
#include <ap_int.h>
#include <hls_stream.h>

// ── Sizing ────────────────────────────────────────────────────────────────────
constexpr int SYM_BITS = 6;                    // 64 symbols
constexpr int LVL_BITS = 13;                   // 8192 levels per side ($81.92 of $0.01 ticks)
constexpr int NB_BITS  = 14;                   // 16384 hash buckets x 4 ways = 65536 live orders
constexpr int NSYM = 1 << SYM_BITS, L = 1 << LVL_BITS, NB = 1 << NB_BITS;
constexpr int W = L / 64;                      // L0 bitmap words per side; L1 is W bits
constexpr int WAYS = 4;
constexpr int FW = 8;                          // forwarding history depth (>= read-to-write distance)
constexpr unsigned TICK = 100;                 // $0.01 in ITCH Price(4) units

typedef ap_uint<SYM_BITS + 1> book_t;          // {sym, side}: one side of one symbol's book
typedef ap_uint<LVL_BITS> idx_t;

// ── Tokens between stages ─────────────────────────────────────────────────────
// orders -> ladder: change one price level by dq
struct Delta {
    book_t bk;        // book whose top of book is reported (op's symbol, touched side)
    idx_t idx;        // ladder index (asks mirrored: best is the highest index on both sides)
    ap_int<33> dq;    // signed share change
    bool lv;          // true if a ladder level changes
    ap_uint<32> base; // price of level 0 for this symbol, carried along for the final price
};
// ladder -> bitmap: level idx now holds q shares
struct Level {
    book_t bk; idx_t idx; ap_uint<32> q; bool lv; ap_uint<32> base;
};
// bitmap -> assemble: plus the best level of the touched side
struct Best {
    book_t bk; idx_t idx; ap_uint<32> q; bool lv; ap_uint<32> base;
    idx_t best; bool any;
};

extern "C" void ob_kernel(const ap_uint<512> *ops, ap_uint<512> *tobs, const ap_uint<32> *bases,
                          ap_uint<64> *stats, int n, int clear);
