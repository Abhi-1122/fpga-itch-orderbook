#pragma once
// RefBook: the executable specification. Written for obviousness, not speed:
// std::map price levels per symbol/side, unordered_map of live orders, no price window.
// Every faster implementation (CPU fast book, HLS kernel) is checked against this.
//
// Semantics (shared by all implementations):
//   ADD        insert order (ref, side, price, shares) on the op's symbol
//   EXEC/CANCEL remove min(shares, remaining); the order disappears at 0
//   DELETE     remove the order's remaining shares
//   REPL_DEL   DELETE, and remember the removed order's side
//   REPL_ADD   ADD with the remembered side (skipped if REPL_DEL found nothing)
//   unknown refs are ignored. After every op: Tob of the op's symbol.
#include "../common/ops.h"
#include <functional>
#include <map>
#include <unordered_map>
#include <vector>

class RefBook {
public:
    explicit RefBook(int nsyms) : bids_(nsyms), asks_(nsyms) {}

    Tob apply(const Op &op) {
        unsigned sym = op_sym(op);
        switch (op_type(op)) {
            case OP_ADD: add(op_ref(op), sym, op_side(op), op.price, op.shares); break;
            case OP_REPL_ADD: if (repl_ok_) add(op_ref(op), sym, repl_side_, op.price, op.shares); break;
            case OP_EXEC: case OP_CANCEL: reduce(op_ref(op), op.shares); break;
            case OP_DELETE: reduce(op_ref(op), UINT32_MAX); break;
            case OP_REPL_DEL: {
                auto it = orders_.find(op_ref(op));
                repl_ok_ = it != orders_.end();
                if (repl_ok_) { repl_side_ = it->second.side; reduce(op_ref(op), UINT32_MAX); }
                break;
            }
        }
        return tob(sym);
    }

    Tob tob(unsigned sym) const {
        Tob t{0, 0, 0, 0};
        if (!bids_[sym].empty()) { t.bid_px = bids_[sym].begin()->first; t.bid_qty = bids_[sym].begin()->second; }
        if (!asks_[sym].empty()) { t.ask_px = asks_[sym].begin()->first; t.ask_qty = asks_[sym].begin()->second; }
        return t;
    }

    size_t live_orders() const { return orders_.size(); }
    size_t levels(unsigned sym) const { return bids_[sym].size() + asks_[sym].size(); }

private:
    struct Order { uint32_t sym, side, price, shares; };
    std::vector<std::map<uint32_t, uint32_t, std::greater<uint32_t>>> bids_;   // best = begin()
    std::vector<std::map<uint32_t, uint32_t>> asks_;
    std::unordered_map<uint64_t, Order> orders_;
    bool repl_ok_ = false;
    unsigned repl_side_ = 0;

    void add(uint64_t ref, unsigned sym, unsigned side, uint32_t price, uint32_t shares) {
        if (!shares || orders_.count(ref)) return;
        orders_[ref] = {sym, side, price, shares};
        if (side) asks_[sym][price] += shares; else bids_[sym][price] += shares;
    }

    void reduce(uint64_t ref, uint32_t shares) {
        auto it = orders_.find(ref);
        if (it == orders_.end()) return;
        Order &o = it->second;
        uint32_t q = shares < o.shares ? shares : o.shares;
        o.shares -= q;
        if (o.side) level_sub(asks_[o.sym], o.price, q); else level_sub(bids_[o.sym], o.price, q);
        if (!o.shares) orders_.erase(it);
    }

    template <class M> static void level_sub(M &m, uint32_t price, uint32_t q) {
        auto it = m.find(price);
        if ((it->second -= q) == 0) m.erase(it);
    }
};
