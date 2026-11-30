#pragma once
// Wire formats shared by the ITCH converter, the C++ reference book, the HLS kernel
// and the XRT host. Both records are 16 bytes so the FPGA reads/writes them as one
// 128-bit word (4 per 512-bit HBM beat).
#include <cstdint>

// ── Op: one book operation (host -> FPGA) ────────────────────────────────────
// ITCH A/F -> ADD, E/C -> EXEC, X -> CANCEL, D -> DELETE,
// U (replace) -> REPL_DEL(orig ref) followed by REPL_ADD(new ref, new price, new shares).
// REPL_ADD carries no side: the book reuses the side of the order REPL_DEL just removed,
// exactly as ITCH defines it. So the converter stays stateless (field reshuffling only).
enum OpType : uint8_t { OP_NOP = 0, OP_ADD = 1, OP_EXEC = 2, OP_CANCEL = 3,
                        OP_DELETE = 4, OP_REPL_DEL = 5, OP_REPL_ADD = 6 };

struct Op {
    uint64_t ref_sym_type;   // [47:0] order ref, [55:48] symbol slot, [58:56] type, [59] side (1 = sell)
    uint32_t price;          // ITCH Price(4): USD * 10^4 (ADD / REPL_ADD only)
    uint32_t shares;         // ADD/REPL_ADD: shares; EXEC/CANCEL: shares removed; DELETE: unused
};
static_assert(sizeof(Op) == 16, "Op must be 16 bytes");

inline uint64_t op_ref(const Op &o)   { return o.ref_sym_type & 0xFFFFFFFFFFFFull; }
inline unsigned op_sym(const Op &o)   { return (o.ref_sym_type >> 48) & 0xFF; }
inline unsigned op_type(const Op &o)  { return (o.ref_sym_type >> 56) & 0x7; }
inline unsigned op_side(const Op &o)  { return (o.ref_sym_type >> 59) & 0x1; }
inline Op make_op(unsigned type, unsigned sym, unsigned side, uint64_t ref,
                  uint32_t price, uint32_t shares) {
    Op o;
    o.ref_sym_type = (ref & 0xFFFFFFFFFFFFull) | (uint64_t)(sym & 0xFF) << 48 |
                     (uint64_t)(type & 7) << 56 | (uint64_t)(side & 1) << 59;
    o.price = price; o.shares = shares;
    return o;
}

// ── Tob: top of book of the op's symbol after the op (FPGA -> host) ──────────
// One Tob per Op, in op order. An empty side is price 0, qty 0.
// Bit 31 of bid_px / ask_px is the FALLBACK flag of that side: the ladder window cannot
// prove that side exact (a live order priced outside the window may be the best), so the
// host must take that side from its software book. ITCH prices are < $200,000 (< 2^31).
// Unflagged sides are exact. The hardware is never silently wrong.
constexpr uint32_t FLAG = 1u << 31;
struct Tob {
    uint32_t bid_px, bid_qty, ask_px, ask_qty;
    bool operator==(const Tob &o) const {
        return bid_px == o.bid_px && bid_qty == o.bid_qty && ask_px == o.ask_px && ask_qty == o.ask_qty;
    }
    bool operator!=(const Tob &o) const { return !(*this == o); }
};
static_assert(sizeof(Tob) == 16, "Tob must be 16 bytes");

// Flag-aware comparison of a windowed book (FastBook / FPGA) with the exact RefBook.
// Returns false if an UNFLAGGED side differs; counts flagged sides in *flagged.
inline bool tob_exact_where_unflagged(const Tob &got, const Tob &ref, uint64_t *flagged) {
    bool ok = true;
    if (got.bid_px & FLAG) ++*flagged; else ok &= got.bid_px == ref.bid_px && got.bid_qty == ref.bid_qty;
    if (got.ask_px & FLAG) ++*flagged; else ok &= got.ask_px == ref.ask_px && got.ask_qty == ref.ask_qty;
    return ok;
}

// ── Symbol table header written next to ops.bin ──────────────────────────────
// syms.txt lines: "<slot> <ticker> <locate> <base_price> <n_ops>"
// base_price = price of ladder level 0 for that symbol (multiple of TICK).
constexpr uint32_t TICK = 100;   // $0.01 in Price(4) units
