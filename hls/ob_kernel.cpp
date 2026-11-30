// ob_kernel: a multi-symbol limit order book in Vitis HLS.
//
// One op in, one top-of-book out, every clock cycle (II=1), as a DATAFLOW chain:
//
//   load_beats -> split -> prep -> orders -> ladder -> l0_update -> l1_update -> best_read -> assemble -> pack -> store_beats
//   (HBM 512b)          hashes,   hash      shares    L0 bitmap    L1 bitmap +   best L0     best qty,
//                       /100      table     per level word         best word     word        both sides
//
// Each book stage owns its memory and does one read-modify-write per cycle. The next op
// can touch the same address before the previous write has landed (a loop-carried
// dependency), so every stage keeps a FORWARDING HISTORY: the last FW (address, value)
// writes in registers. A memory read is overridden by the newest matching history entry.
// That lets us tell HLS the memory has no inter-iteration dependency (DEPENDENCE false)
// and still get the right answer at II=1. C simulation cannot check this (C has no
// pipeline); C/RTL co-simulation on the hazard stress test does.
//
// Timing rule followed everywhere: the work between reading a forwarded value and
// writing the new value back is as shallow as possible (it must fit in ONE clock cycle).
#include "ob.h"


// ── Forwarding history ────────────────────────────────────────────────────────
// fwd(): newest history entry with address a, else the memory value. The select signals
// depend only on addresses (known early); the data goes through a single AND-OR level.
template <int AW, int DW>
static ap_uint<DW> fwd(const ap_uint<AW> ha[FW], const ap_uint<DW> hd[FW], const bool hv[FW],
                       ap_uint<AW> a, ap_uint<DW> mem) {
#pragma HLS INLINE
    ap_uint<DW> acc = 0;
    bool seen = false;
    for (int k = 0; k < FW; k++) {               // k = 0 is the newest write
#pragma HLS UNROLL
        bool m = hv[k] && ha[k] == a;
        ap_uint<DW> mask = (m && !seen) ? ~ap_uint<DW>(0) : ap_uint<DW>(0);
        acc |= hd[k] & mask;
        seen = seen || m;
    }
    return seen ? acc : mem;
}
template <int AW, int DW>
static void push(ap_uint<AW> ha[FW], ap_uint<DW> hd[FW], bool hv[FW], ap_uint<AW> a, ap_uint<DW> x, bool v) {
#pragma HLS INLINE
    for (int k = FW - 1; k > 0; k--) {
#pragma HLS UNROLL
        ha[k] = ha[k - 1]; hd[k] = hd[k - 1]; hv[k] = hv[k - 1];
    }
    ha[0] = a; hd[0] = x; hv[0] = v;
}
template <int AW, int DW>
static void hist_clear(bool hv[FW]) {
#pragma HLS INLINE
    for (int k = 0; k < FW; k++) {
#pragma HLS UNROLL
        hv[k] = false;
    }
}

// ── HBM <-> stream ────────────────────────────────────────────────────────────
static void load_beats(const ap_uint<512> *ops, int n, hls::stream<ap_uint<512>> &out) {
    for (int i = 0; i < n / 4; i++) {
#pragma HLS PIPELINE II=1
        out.write(ops[i]);
    }
}
static void split(hls::stream<ap_uint<512>> &in, int n, hls::stream<ap_uint<128>> &out) {
    ap_uint<512> beat;
    for (int i = 0; i < n; i++) {
#pragma HLS PIPELINE II=1
        if ((i & 3) == 0) beat = in.read();
        out.write(beat(127, 0));
        beat >>= 128;
    }
}
static void pack(hls::stream<ap_uint<128>> &in, int n, hls::stream<ap_uint<512>> &out) {
    ap_uint<512> beat;
    for (int i = 0; i < n; i++) {
#pragma HLS PIPELINE II=1
        beat = (in.read(), beat(511, 128));      // shift the new Tob in from the top
        if ((i & 3) == 3) out.write(beat);
    }
}
static void store_beats(hls::stream<ap_uint<512>> &in, int n, ap_uint<512> *tobs) {
    for (int i = 0; i < n / 4; i++) {
#pragma HLS PIPELINE II=1
        tobs[i] = in.read();
    }
}

// ── Stage 1: order table ──────────────────────────────────────────────────────
// Two-choice ("d-left") hash table: two tables of NB buckets x 4 ways, indexed by two
// different multiplicative hashes of the order ref. A lookup reads both buckets and checks
// all 8 ways; an add goes into whichever bucket has fewer live orders. Measured on a full
// day of real ITCH, one 4-way table at 34% load overflows ~25,000 times; two-choice at the
// same load overflows 0 times (an overflow is counted in stats[0], never silent).
// Entry (96 bits): [47:0] ref, [48] side, [49] in window, [50] better (if outside),
//                  [63:51] ladder idx, [95:64] shares.
// An entry is live while shares != 0 (no separate valid bit).
// All 8 ways are updated in parallel and the right one is picked at the end, so the
// one-cycle loop is: forward -> compare/subtract per way -> select.
typedef ap_uint<4 * 96> bucket_t;
static_assert(LVL_BITS <= 13, "entry idx field is 13 bits");
static_assert(L * TICK <= (1 << 20), "ladder window offset must fit the 20-bit /100 trick");

static ap_uint<NB_BITS> hash(ap_uint<48> ref, ap_uint<48> k) {
#pragma HLS INLINE
    ap_uint<48> m = ref * k;                     // mod 2^48; k odd, so this mixes all bits up
    return m(47, 48 - NB_BITS);
}

// prep: everything that depends only on the op itself, a stage ahead of orders. It has no
// state, so HLS can pipeline it as deep as the multiplies need; in orders the same logic sat
// inside the one-cycle read-modify-write and capped the clock at 233 MHz.
static void prep(hls::stream<ap_uint<128>> &in, const ap_uint<32> *bases, int n, hls::stream<Pre> &out) {
    ap_uint<32> base[NSYM];
    for (int s = 0; s < NSYM; s++) {
#pragma HLS PIPELINE II=1
        base[s] = bases[s];
    }
    for (int i = 0; i < n; i++) {
#pragma HLS PIPELINE II=1
        ap_uint<128> o = in.read();
        Pre p;
        p.ref = o(47, 0); p.sym = o(48 + SYM_BITS - 1, 48); p.type = o(58, 56); p.side = o[59];
        p.shares = o(127, 96);
        ap_uint<32> price = o(95, 64), b0 = base[p.sym];
        p.base = b0;
        // Ladder index = (price - base) / 100. A '/' would become a 36-cycle sequential
        // divider; inside the window the offset is < 2^20, where (x * 671089) >> 26 == x / 100
        // exactly (checked for every x by tools/div100_check.cpp), so one small multiply does it.
        ap_uint<32> off = price - b0;
        ap_uint<20> o20 = off(19, 0);
        p.tick = (ap_uint<40>(o20) * 671089) >> 26;
        p.inwin = price >= b0 && off < (ap_uint<32>)(L * TICK) && o20 == (ap_uint<20>)(p.tick * TICK);
        // Out of window: "worse" = a bid below / an ask above the window (can only be the best
        // when the window side is empty); anything else outside is "better" (see stage 4).
        p.worse_b = price < b0;
        p.worse_a = price > b0 + (L - 1) * TICK;
        p.a1 = hash(p.ref, HK1); p.a2 = hash(p.ref, HK2);
        out.write(p);
    }
}

static void orders(hls::stream<Pre> &in, ap_uint<64> *stats, int n, int clear, hls::stream<Delta> &out) {
    static bucket_t t1[NB], t2[NB];
#pragma HLS BIND_STORAGE variable=t1 type=ram_2p impl=uram
#pragma HLS BIND_STORAGE variable=t2 type=ram_2p impl=uram
    static ap_uint<NB_BITS> h1_a[FW], h2_a[FW]; static bucket_t h1_d[FW], h2_d[FW]; static bool h1_v[FW], h2_v[FW];
#pragma HLS ARRAY_PARTITION variable=h1_a type=complete
#pragma HLS ARRAY_PARTITION variable=h1_d type=complete
#pragma HLS ARRAY_PARTITION variable=h1_v type=complete
#pragma HLS ARRAY_PARTITION variable=h2_a type=complete
#pragma HLS ARRAY_PARTITION variable=h2_d type=complete
#pragma HLS ARRAY_PARTITION variable=h2_v type=complete
    static bool repl_ok = false;               // did the last REPL_DEL find its order?
    static ap_uint<1> repl_side = 0;           // ... and on which side was it

    if (clear) {
        for (int i = 0; i < NB; i++) {
#pragma HLS PIPELINE II=1
            t1[i] = 0; t2[i] = 0;
        }
        hist_clear<NB_BITS, 4 * 96>(h1_v);
        hist_clear<NB_BITS, 4 * 96>(h2_v);
        repl_ok = false;
    }
    ap_uint<32> n_over = 0, n_outwin = 0, n_unknown = 0;
    for (int i = 0; i < n; i++) {
#pragma HLS PIPELINE II=1 style=frp
#pragma HLS DEPENDENCE variable=t1 type=inter dependent=false
#pragma HLS DEPENDENCE variable=t2 type=inter dependent=false
        Pre p = in.read();
        ap_uint<48> ref = p.ref;
        ap_uint<SYM_BITS> sym = p.sym;
        unsigned type = p.type;                // plain unsigned: compares cleanly with the OpType enum
        ap_uint<1> side = p.side;
        ap_uint<32> shares = p.shares, b0 = p.base;
        ap_uint<NB_BITS> a1 = p.a1, a2 = p.a2;
        bool inwin = p.inwin;

        bool is_add = type == OP_ADD || (type == OP_REPL_ADD && repl_ok);
        bool rem = type >= OP_EXEC && type <= OP_REPL_DEL;
        bool part = type == OP_EXEC || type == OP_CANCEL;
        // A replace's new order takes the side of the order it replaced (last REPL_DEL), so
        // the side is only known here; prep supplies both variants and this picks one.
        ap_uint<1> aside = type == OP_REPL_ADD ? repl_side : side;
        idx_t idx = aside ? (idx_t)~p.tick : (idx_t)p.tick;   // asks mirrored: L-1-tick
        bool worse = aside ? p.worse_a : p.worse_b;
        ap_uint<96> ne = 0;                    // the entry an add would insert
        ne(47, 0) = ref; ne[48] = aside; ne[49] = inwin; ne[50] = !worse; ne(63, 51) = idx; ne(95, 64) = shares;

        // Read both buckets; a newer in-flight write to a bucket wins over the RAM.
        bucket_t b1 = fwd<NB_BITS, 4 * 96>(h1_a, h1_d, h1_v, a1, t1[a1]);
        bucket_t b2 = fwd<NB_BITS, 4 * 96>(h2_a, h2_d, h2_v, a2, t2[a2]);

        // Ways 0-3 are bucket b1, ways 4-7 bucket b2.
        ap_uint<96> e[2 * WAYS], rem_e[2 * WAYS];
        bool live[2 * WAYS], hit[2 * WAYS];
        ap_uint<32> qw[2 * WAYS];
#pragma HLS ARRAY_PARTITION variable=e type=complete
#pragma HLS ARRAY_PARTITION variable=rem_e type=complete
#pragma HLS ARRAY_PARTITION variable=live type=complete
#pragma HLS ARRAY_PARTITION variable=hit type=complete
#pragma HLS ARRAY_PARTITION variable=qw type=complete
        bool found = false;
        for (int w = 0; w < 2 * WAYS; w++) {
#pragma HLS UNROLL
            e[w] = w < WAYS ? b1(96 * w + 95, 96 * w) : b2(96 * (w - WAYS) + 95, 96 * (w - WAYS));
            ap_uint<32> sh = e[w](95, 64);
            live[w] = sh != 0;
            bool m = live[w] && e[w](47, 0) == ref;
            hit[w] = m && !found;              // first matching way (a ref is in one table at most)
            found = found || m;
            qw[w] = part && shares < sh ? shares : sh;   // shares this op removes, if it hits way w
            rem_e[w] = e[w];
            rem_e[w](95, 64) = sh - qw[w];
        }
        // Insert into the bucket with fewer live orders (ties go to table 1), first free way.
        ap_uint<3> n1 = 0, n2 = 0;
        for (int w = 0; w < WAYS; w++) {
#pragma HLS UNROLL
            n1 += live[w]; n2 += live[WAYS + w];
        }
        bool use2 = n2 < n1;
        bool has_free = n1 < WAYS || n2 < WAYS;
        bool fr[2 * WAYS];
#pragma HLS ARRAY_PARTITION variable=fr type=complete
        bool seen1 = false, seen2 = false;
        for (int w = 0; w < WAYS; w++) {
#pragma HLS UNROLL
            fr[w] = !use2 && !live[w] && !seen1;
            fr[WAYS + w] = use2 && !live[WAYS + w] && !seen2;
            seen1 = seen1 || !live[w];
            seen2 = seen2 || !live[WAYS + w];
        }
        bool do_rem = rem && found;
        bool do_add = is_add && shares != 0 && !found && has_free;

        ap_uint<96> he = 0;                    // the hit entry (before the update)
        ap_uint<32> q = 0;
        for (int w = 0; w < 2 * WAYS; w++) {
#pragma HLS UNROLL
            if (hit[w]) { he = e[w]; q = qw[w]; }
            if (do_add && fr[w]) e[w] = ne;
            else if (do_rem && hit[w]) e[w] = rem_e[w];
        }
        bucket_t nb1 = (e[3], e[2], e[1], e[0]), nb2 = (e[7], e[6], e[5], e[4]);
        t1[a1] = nb1; t2[a2] = nb2;
        push<NB_BITS, 4 * 96>(h1_a, h1_d, h1_v, a1, nb1, true);
        push<NB_BITS, 4 * 96>(h2_a, h2_d, h2_v, a2, nb2, true);

        if (type == OP_REPL_DEL) { repl_ok = found; repl_side = he[48]; }
        n_over += is_add && shares != 0 && !found && !has_free;   // both buckets full (must stay 0)
        n_outwin += do_add && !inwin;
        n_unknown += rem && !found;

        Delta d;
        d.bk = (sym, do_rem ? (ap_uint<1>)he[48] : (is_add ? aside : side));
        d.idx = do_rem ? (idx_t)he(63, 51) : idx;
        d.dq = do_add ? (ap_int<33>)shares : (ap_int<33>)(-(ap_int<33>)q);
        d.lv = do_add ? inwin : (do_rem && he[49]);
        d.base = b0;
        bool gone = do_rem && !he[49] && q == (ap_uint<32>)he(95, 64);   // out-of-window order removed
        d.od = (do_add && !inwin) ? 1 : gone ? -1 : 0;
        d.ob = do_add ? !worse : (bool)he[50];
        out.write(d);
    }
    if (!clear) { stats[0] = n_over; stats[1] = n_outwin; stats[2] = n_unknown; }
}

// ── Stage 2: price ladder (shares per level) ──────────────────────────────────
// Two 32-bit levels per 64-bit word: a URAM is 72 bits wide, so one level per entry would
// waste over half of it (1M levels = 256 URAMs per copy instead of 128; the U50 has 544
// in the user region).
typedef ap_uint<SYM_BITS + LVL_BITS> paddr_t;       // {sym, side, idx / 2}: one pair word
static ap_uint<32> pick(ap_uint<64> p, bool hi) { return hi ? (ap_uint<32>)p(63, 32) : (ap_uint<32>)p(31, 0); }

static void ladder(hls::stream<Delta> &in, int n, int clear, hls::stream<Level> &out) {
    static ap_uint<64> qty[NSYM * L];
#pragma HLS BIND_STORAGE variable=qty type=ram_2p impl=uram
    static paddr_t hq_a[FW]; static ap_uint<64> hq_d[FW]; static bool hq_v[FW];
#pragma HLS ARRAY_PARTITION variable=hq_a type=complete
#pragma HLS ARRAY_PARTITION variable=hq_d type=complete
#pragma HLS ARRAY_PARTITION variable=hq_v type=complete
    if (clear) {
        for (int i = 0; i < NSYM * L; i++) {
#pragma HLS PIPELINE II=1
            qty[i] = 0;
        }
        hist_clear<SYM_BITS + LVL_BITS, 64>(hq_v);
    }
    for (int i = 0; i < n; i++) {
#pragma HLS PIPELINE II=1 style=frp
#pragma HLS DEPENDENCE variable=qty type=inter dependent=false
        Delta d = in.read();
        paddr_t a = (d.bk, d.idx(LVL_BITS - 1, 1));
        bool hi = d.idx[0];
        ap_uint<64> p = fwd<SYM_BITS + LVL_BITS, 64>(hq_a, hq_d, hq_v, a, qty[a]);
        ap_uint<32> nq = pick(p, hi) + d.dq;
        ap_uint<64> np = hi ? (ap_uint<64>)(nq, p(31, 0)) : (ap_uint<64>)(p(63, 32), nq);
        if (!d.lv) np = p;
        if (d.lv) qty[a] = np;
        push<SYM_BITS + LVL_BITS, 64>(hq_a, hq_d, hq_v, a, np, d.lv);
        Level v; v.bk = d.bk; v.idx = d.idx; v.q = pick(np, hi); v.qp = np; v.lv = d.lv; v.base = d.base;
        v.od = d.od; v.ob = d.ob;
        out.write(v);
    }
}

// ── Stage 3: L0 bitmap (one bit per level: non-empty?) ────────────────────────
typedef ap_uint<SYM_BITS + 1 + LVL_BITS - 6> waddr_t;   // {sym, side, word}

static void l0_update(hls::stream<Level> &in, int n, int clear, hls::stream<Word> &out) {
    static ap_uint<64> l0[NSYM * 2 * W];
    static waddr_t h_a[FW]; static ap_uint<64> h_d[FW]; static bool h_v[FW];
#pragma HLS ARRAY_PARTITION variable=h_a type=complete
#pragma HLS ARRAY_PARTITION variable=h_d type=complete
#pragma HLS ARRAY_PARTITION variable=h_v type=complete
    if (clear) {
        for (int i = 0; i < NSYM * 2 * W; i++) {
#pragma HLS PIPELINE II=1
            l0[i] = 0;
        }
        hist_clear<SYM_BITS + 1 + LVL_BITS - 6, 64>(h_v);
    }
    for (int i = 0; i < n; i++) {
#pragma HLS PIPELINE II=1 style=frp
#pragma HLS DEPENDENCE variable=l0 type=inter dependent=false
        Level v = in.read();
        waddr_t wa = (v.bk, (word_t)v.idx(LVL_BITS - 1, 6));
        ap_uint<64> bit = ap_uint<64>(1) << v.idx(5, 0);
        ap_uint<64> w = fwd<SYM_BITS + 1 + LVL_BITS - 6, 64>(h_a, h_d, h_v, wa, l0[wa]);
        ap_uint<64> nw = !v.lv ? w : v.q != 0 ? (ap_uint<64>)(w | bit) : (ap_uint<64>)(w & ~bit);
        if (v.lv) l0[wa] = nw;
        push<SYM_BITS + 1 + LVL_BITS - 6, 64>(h_a, h_d, h_v, wa, nw, v.lv);
        Word r; r.bk = v.bk; r.idx = v.idx; r.qp = v.qp; r.lv = v.lv; r.base = v.base; r.od = v.od; r.ob = v.ob;
        r.w = nw;
        out.write(r);
    }
}

// ── Stage 4: L1 bitmap (one bit per L0 word: any level non-empty?) + best word ─
// Best level = highest set bit (asks are mirrored), found with count-leading-zeros:
// first on L1 to pick the word, then (stage 5) on that word.
// The L1 entry also counts this side's live out-of-window orders, better and worse. The
// side needs the software fallback if a better one exists, or if the window side is empty
// and a worse one exists: exactly the cases where the true best may be outside the window.
typedef ap_uint<W + 32> l1_t;                          // {n_worse:16, n_better:16, bitmap:W}

static void l1_update(hls::stream<Word> &in, int n, int clear, hls::stream<Top> &out) {
    static l1_t l1[NSYM * 2];
    static book_t h_a[FW]; static l1_t h_d[FW]; static bool h_v[FW];
#pragma HLS ARRAY_PARTITION variable=h_a type=complete
#pragma HLS ARRAY_PARTITION variable=h_d type=complete
#pragma HLS ARRAY_PARTITION variable=h_v type=complete
    if (clear) {
        for (int i = 0; i < NSYM * 2; i++) {
#pragma HLS PIPELINE II=1
            l1[i] = 0;
        }
        hist_clear<SYM_BITS + 1, W + 32>(h_v);
    }
    for (int i = 0; i < n; i++) {
#pragma HLS PIPELINE II=1 style=frp
#pragma HLS DEPENDENCE variable=l1 type=inter dependent=false
        Word v = in.read();
        ap_uint<W> bit = ap_uint<W>(1) << v.idx(LVL_BITS - 1, 6);
        bool nonempty = v.w != 0;
        bool wr = v.lv || v.od != 0;
        l1_t e = fwd<SYM_BITS + 1, W + 32>(h_a, h_d, h_v, v.bk, l1[v.bk]);
        ap_uint<W> t = e(W - 1, 0);
        ap_uint<16> nb = e(W + 15, W), nw = e(W + 31, W + 16);
        if (v.lv) t = nonempty ? (ap_uint<W>)(t | bit) : (ap_uint<W>)(t & ~bit);
        if (v.ob) nb += v.od; else nw += v.od;
        l1_t ne = (nw, nb, t);
        if (wr) l1[v.bk] = ne;
        push<SYM_BITS + 1, W + 32>(h_a, h_d, h_v, v.bk, ne, wr);
        Top r; r.bk = v.bk; r.idx = v.idx; r.qp = v.qp; r.lv = v.lv; r.base = v.base; r.w = v.w;
        r.any = t != 0;
        r.wb = W - 1 - t.countLeadingZeros();
        r.flag = nb != 0 || (t == 0 && nw != 0);
        out.write(r);
    }
}

// ── Stage 5: read the best L0 word -> best level ──────────────────────────────
// A second copy of L0, written with stage 3's results: the best word is usually not the
// word that was just updated, and stage 3's RAM has no free port for a third access.
static void best_read(hls::stream<Top> &in, int n, int clear, hls::stream<Best> &out) {
    static ap_uint<64> l0b[NSYM * 2 * W];
    static waddr_t h_a[FW]; static ap_uint<64> h_d[FW]; static bool h_v[FW];
#pragma HLS ARRAY_PARTITION variable=h_a type=complete
#pragma HLS ARRAY_PARTITION variable=h_d type=complete
#pragma HLS ARRAY_PARTITION variable=h_v type=complete
    if (clear) {
        for (int i = 0; i < NSYM * 2 * W; i++) {
#pragma HLS PIPELINE II=1
            l0b[i] = 0;
        }
        hist_clear<SYM_BITS + 1 + LVL_BITS - 6, 64>(h_v);
    }
    for (int i = 0; i < n; i++) {
#pragma HLS PIPELINE II=1 style=frp
#pragma HLS DEPENDENCE variable=l0b type=inter dependent=false
#pragma HLS DEPENDENCE variable=l0b type=intra dependent=false
        Top v = in.read();
        waddr_t wa = (v.bk, (word_t)v.idx(LVL_BITS - 1, 6));
        if (v.lv) l0b[wa] = v.w;
        push<SYM_BITS + 1 + LVL_BITS - 6, 64>(h_a, h_d, h_v, wa, v.w, v.lv);   // own write included below
        waddr_t ra = (v.bk, v.wb);
        ap_uint<64> bw = fwd<SYM_BITS + 1 + LVL_BITS - 6, 64>(h_a, h_d, h_v, ra, l0b[ra]);
        Best r; r.bk = v.bk; r.idx = v.idx; r.qp = v.qp; r.lv = v.lv; r.base = v.base; r.any = v.any; r.flag = v.flag;
        r.best = (v.wb, (ap_uint<6>)(63 - bw.countLeadingZeros()));
        out.write(r);
    }
}

// ── Stage 6: best quantity + both sides -> Tob ────────────────────────────────
// shadow is a second copy of the ladder pair words (written from stage 2's results) so
// the best level's quantity can be read at a different address than the one updated.
// tobt keeps each side's latest {any, best idx, qty}; the untouched side is read from it.
typedef ap_uint<2 + LVL_BITS + 32> side_t;          // {flag, any, idx, qty}

static void assemble(hls::stream<Best> &in, int n, int clear, hls::stream<ap_uint<128>> &out) {
    static ap_uint<64> shadow[NSYM * L];
#pragma HLS BIND_STORAGE variable=shadow type=ram_2p impl=uram
    static side_t tobt[NSYM * 2];
    static paddr_t hs_a[FW]; static ap_uint<64> hs_d[FW]; static bool hs_v[FW];
    static book_t ht_a[FW]; static side_t ht_d[FW]; static bool ht_v[FW];
#pragma HLS ARRAY_PARTITION variable=hs_a type=complete
#pragma HLS ARRAY_PARTITION variable=hs_d type=complete
#pragma HLS ARRAY_PARTITION variable=hs_v type=complete
#pragma HLS ARRAY_PARTITION variable=ht_a type=complete
#pragma HLS ARRAY_PARTITION variable=ht_d type=complete
#pragma HLS ARRAY_PARTITION variable=ht_v type=complete
    if (clear) {
        for (int i = 0; i < NSYM * L; i++) {
#pragma HLS PIPELINE II=1
            shadow[i] = 0;
            if (i < NSYM * 2) tobt[i] = 0;
        }
        hist_clear<SYM_BITS + LVL_BITS, 64>(hs_v);
        hist_clear<SYM_BITS + 1, 2 + LVL_BITS + 32>(ht_v);
    }
    for (int i = 0; i < n; i++) {
#pragma HLS PIPELINE II=1 style=frp
#pragma HLS DEPENDENCE variable=shadow type=inter dependent=false
#pragma HLS DEPENDENCE variable=shadow type=intra dependent=false
#pragma HLS DEPENDENCE variable=tobt type=inter dependent=false
#pragma HLS DEPENDENCE variable=tobt type=intra dependent=false
        Best v = in.read();
        paddr_t sa = (v.bk, v.idx(LVL_BITS - 1, 1));
        if (v.lv) shadow[sa] = v.qp;
        push<SYM_BITS + LVL_BITS, 64>(hs_a, hs_d, hs_v, sa, v.qp, v.lv);
        paddr_t ba = (v.bk, v.best(LVL_BITS - 1, 1));
        ap_uint<32> bq = pick(fwd<SYM_BITS + LVL_BITS, 64>(hs_a, hs_d, hs_v, ba, shadow[ba]), v.best[0]);

        side_t cur = (ap_uint<1>(v.flag), ap_uint<1>(v.any), v.best, bq);
        tobt[v.bk] = cur;
        push<SYM_BITS + 1, 2 + LVL_BITS + 32>(ht_a, ht_d, ht_v, v.bk, cur, true);
        book_t ob = v.bk ^ 1;                            // same symbol, other side
        side_t oth = fwd<SYM_BITS + 1, 2 + LVL_BITS + 32>(ht_a, ht_d, ht_v, ob, tobt[ob]);

        side_t bid = v.bk[0] ? oth : cur, ask = v.bk[0] ? cur : oth;
        bool bany = bid[LVL_BITS + 32], aany = ask[LVL_BITS + 32];
        ap_uint<32> bflag = ap_uint<32>(bid[LVL_BITS + 33]) << 31, aflag = ap_uint<32>(ask[LVL_BITS + 33]) << 31;
        idx_t bidx = bid(LVL_BITS + 31, 32), aidx = ask(LVL_BITS + 31, 32);
        ap_uint<32> bpx = v.base + (ap_uint<32>)bidx * TICK;
        ap_uint<32> apx = v.base + (ap_uint<32>)(idx_t)(L - 1 - aidx) * TICK;
        ap_uint<128> t;
        t(31, 0)   = (bany ? bpx : (ap_uint<32>)0) | bflag;    // bit 31: fallback flag
        t(63, 32)  = bany ? (ap_uint<32>)bid(31, 0) : (ap_uint<32>)0;
        t(95, 64)  = (aany ? apx : (ap_uint<32>)0) | aflag;
        t(127, 96) = aany ? (ap_uint<32>)ask(31, 0) : (ap_uint<32>)0;
        out.write(t);
    }
}

// ── Top ───────────────────────────────────────────────────────────────────────
// n: number of ops (multiple of 4). clear=1 zeroes the book first (use n=0 for a pure reset).
// stats[0..2]: hash-bucket overflows, adds outside the ladder window, ops on unknown refs.
extern "C" void ob_kernel(const ap_uint<512> *ops, ap_uint<512> *tobs, const ap_uint<32> *bases,
                          ap_uint<64> *stats, int n, int clear) {
#pragma HLS INTERFACE mode=m_axi port=ops bundle=gmem0 depth=4096 max_read_burst_length=64
#pragma HLS INTERFACE mode=m_axi port=tobs bundle=gmem1 depth=4096 max_write_burst_length=64
#pragma HLS INTERFACE mode=m_axi port=bases bundle=gmem3 depth=64
#pragma HLS INTERFACE mode=m_axi port=stats bundle=gmem2 depth=4
#pragma HLS DATAFLOW
    hls::stream<ap_uint<512>, 64> s_in, s_out;
    hls::stream<ap_uint<128>, 16> s_op, s_tob;
    hls::stream<Pre, 16> s_p;
    hls::stream<Delta, 16> s_d;
    hls::stream<Level, 16> s_l;
    hls::stream<Word, 16> s_w;
    hls::stream<Top, 16> s_t;
    hls::stream<Best, 16> s_b;
    load_beats(ops, n, s_in);
    split(s_in, n, s_op);
    prep(s_op, bases, n, s_p);
    orders(s_p, stats, n, clear, s_d);
    ladder(s_d, n, clear, s_l);
    l0_update(s_l, n, clear, s_w);
    l1_update(s_w, n, clear, s_t);
    best_read(s_t, n, clear, s_b);
    assemble(s_b, n, clear, s_tob);
    pack(s_tob, n, s_out);
    store_beats(s_out, n, tobs);
}
