#pragma once
// FastBook: the best single-core CPU implementation of the book, and the same algorithm
// the FPGA kernel uses, written as plain C++:
//
//   * price ladder: per symbol and side, a flat array of L levels (one per $0.01 tick)
//     starting at base[sym]. Ask levels are stored mirrored (index L-1-i), so on BOTH
//     sides the best level is the highest non-empty index.
//   * two-level bitmap of non-empty levels: L0 = L bits, L1 = one bit per L0 word.
//     Best level = count-leading-zeros on L1, then on one L0 word: O(1), no scanning.
//   * order table: open-addressing hash (linear probing, backward-shift delete).
//
// Orders priced outside the ladder window (or off-tick) are tracked in the order table but
// not on the ladder. Per symbol and side, live out-of-window orders are counted in two
// classes: "better" (a bid above the window, an ask below it, or off-tick inside it) and
// "worse". A side gets the FALLBACK flag (bit 31 of its price) when it has a better one,
// or when its window is empty and it has a worse one: exactly the cases where the true
// best might be outside the window. Unflagged sides are exact.
#include "../common/ops.h"
#include <cstring>
#include <vector>

class FastBook {
public:
    FastBook(int nsyms, int levels, const std::vector<uint32_t> &base, int log2_cap = 20)
        : L_(levels), W_(levels / 64), base_(base),
          qty_((size_t)nsyms * 2 * levels), l0_((size_t)nsyms * 2 * W_), l1_((size_t)nsyms * 2 * ((W_ + 63) / 64)),
          n_better_(nsyms * 2), n_worse_(nsyms * 2), cap_(1u << log2_cap), keys_(cap_, 0), vals_(cap_) {}

    Tob apply(const Op &op) {
        unsigned sym = op_sym(op);
        uint64_t ref = op_ref(op);
        switch (op_type(op)) {
            case OP_ADD: add(ref, sym, op_side(op), op.price, op.shares); break;
            case OP_REPL_ADD: if (repl_ok_) add(ref, sym, repl_side_, op.price, op.shares); break;
            case OP_EXEC: case OP_CANCEL: reduce(ref, op.shares); break;
            case OP_DELETE: reduce(ref, UINT32_MAX); break;
            case OP_REPL_DEL: {
                uint32_t s = find(ref);
                repl_ok_ = s != NONE;
                if (repl_ok_) { repl_side_ = vals_[s].side; reduce(ref, UINT32_MAX); }
                break;
            }
        }
        Tob t;
        best(sym, 0, t.bid_px, t.bid_qty);
        best(sym, 1, t.ask_px, t.ask_qty);
        return t;
    }

    size_t live_orders() const { return live_; }

private:
    struct Val { uint32_t shares; uint16_t idx; uint8_t sym, side, inwin, better; };
    static constexpr uint32_t NONE = ~0u;
    int L_, W_;
    std::vector<uint32_t> base_, qty_;
    std::vector<uint64_t> l0_, l1_;
    std::vector<uint32_t> n_better_, n_worse_;   // live out-of-window orders per {sym, side}
    uint32_t cap_;
    std::vector<uint64_t> keys_;   // 0 = empty slot (ITCH order refs are >= 1)
    std::vector<Val> vals_;
    size_t live_ = 0;
    bool repl_ok_ = false;
    unsigned repl_side_ = 0;

    size_t lvl(unsigned sym, unsigned side) const { return ((size_t)sym * 2 + side) * L_; }
    size_t wrd(unsigned sym, unsigned side) const { return ((size_t)sym * 2 + side) * W_; }
    size_t top(unsigned sym, unsigned side) const { return ((size_t)sym * 2 + side) * ((W_ + 63) / 64); }

    static uint32_t hash(uint64_t ref) { return (uint32_t)((ref * 0x9E3779B97F4A7C15ull) >> 32); }

    uint32_t find(uint64_t ref) const {
        for (uint32_t s = hash(ref) & (cap_ - 1);; s = (s + 1) & (cap_ - 1)) {
            if (keys_[s] == ref) return s;
            if (!keys_[s]) return NONE;
        }
    }
    void erase(uint32_t s) {           // backward-shift delete keeps probe chains intact
        keys_[s] = 0; live_--;
        for (uint32_t j = (s + 1) & (cap_ - 1); keys_[j]; j = (j + 1) & (cap_ - 1)) {
            uint32_t h = hash(keys_[j]) & (cap_ - 1);
            if (((j - h) & (cap_ - 1)) >= ((j - s) & (cap_ - 1))) {   // home not in (s, j]
                keys_[s] = keys_[j]; vals_[s] = vals_[j]; keys_[j] = 0; s = j;
            }
        }
    }

    // Ladder index of a price, mirrored for asks; false if outside the window.
    bool index(unsigned sym, unsigned side, uint32_t price, uint16_t &idx) const {
        if (price < base_[sym] || (price - base_[sym]) % TICK) return false;
        uint32_t i = (price - base_[sym]) / TICK;
        if (i >= (uint32_t)L_) return false;
        idx = side ? L_ - 1 - i : i;
        return true;
    }

    void level_add(unsigned sym, unsigned side, uint16_t idx, int64_t d) {
        uint32_t &q = qty_[lvl(sym, side) + idx];
        q = (uint32_t)(q + d);
        uint64_t &w = l0_[wrd(sym, side) + idx / 64];
        if (q) w |= 1ull << (idx % 64); else w &= ~(1ull << (idx % 64));
        uint64_t &t = l1_[top(sym, side) + idx / 64 / 64];
        if (w) t |= 1ull << (idx / 64 % 64); else t &= ~(1ull << (idx / 64 % 64));
    }

    void add(uint64_t ref, unsigned sym, unsigned side, uint32_t price, uint32_t shares) {
        if (!shares || find(ref) != NONE) return;
        uint32_t s = hash(ref) & (cap_ - 1);
        while (keys_[s]) s = (s + 1) & (cap_ - 1);
        Val v{shares, 0, (uint8_t)sym, (uint8_t)side, 0, 0};
        v.inwin = index(sym, side, price, v.idx);
        keys_[s] = ref; vals_[s] = v; live_++;
        if (v.inwin) { level_add(sym, side, v.idx, shares); return; }
        uint64_t top_px = base_[sym] + (uint64_t)(L_ - 1) * TICK;
        bool worse = side ? price > top_px : price < base_[sym];
        vals_[s].better = !worse;
        (worse ? n_worse_ : n_better_)[sym * 2 + side]++;
    }

    void reduce(uint64_t ref, uint32_t shares) {
        uint32_t s = find(ref);
        if (s == NONE) return;
        Val &v = vals_[s];
        uint32_t q = shares < v.shares ? shares : v.shares;
        v.shares -= q;
        if (v.inwin) level_add(v.sym, v.side, v.idx, -(int64_t)q);
        else if (!v.shares) (v.better ? n_better_ : n_worse_)[v.sym * 2 + v.side]--;
        if (!v.shares) erase(s);
    }

    void best(unsigned sym, unsigned side, uint32_t &px, uint32_t &qty) const {
        px = qty = 0;
        const uint64_t *t = &l1_[top(sym, side)];
        for (int k = (W_ + 63) / 64 - 1; k >= 0; k--) {
            if (!t[k]) continue;
            int w = k * 64 + 63 - __builtin_clzll(t[k]);
            int idx = w * 64 + 63 - __builtin_clzll(l0_[wrd(sym, side) + w]);
            qty = qty_[lvl(sym, side) + idx];
            px = base_[sym] + (uint32_t)(side ? L_ - 1 - idx : idx) * TICK;
            break;
        }
        if (n_better_[sym * 2 + side] || (!px && n_worse_[sym * 2 + side])) px |= FLAG;
    }
};
