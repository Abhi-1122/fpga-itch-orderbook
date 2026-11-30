// ob_kernel: a multi-symbol limit order book in Vitis HLS.
//
// One op in, one top-of-book out, every clock cycle (II=1), as a DATAFLOW chain:
//
//   load_beats -> split -> orders -> ladder -> bitmap -> assemble -> pack -> store_beats
//   (HBM, 512b)            hash      qty per   2-level   best qty +
//                           table     level     bitmap    both sides
//
// Each book stage owns its memory and does one read-modify-write per cycle. The next op
// can touch the same address before the previous write has landed (a loop-carried
// dependency), so every stage keeps a FORWARDING HISTORY: the last FW (address, value)
// writes in registers. A memory read is overridden by the newest matching history entry.
// That lets us tell HLS the memory has no inter-iteration dependency (DEPENDENCE false)
// and still get the right answer at II=1. C simulation cannot check this (C has no
// pipeline); C/RTL co-simulation on the hazard stress test does.
#include "ob.h"

// Op types (must match common/ops.h)
enum { OP_NOP = 0, OP_ADD = 1, OP_EXEC = 2, OP_CANCEL = 3, OP_DELETE = 4, OP_REPL_DEL = 5, OP_REPL_ADD = 6 };

// ── Forwarding history helpers ────────────────────────────────────────────────
template <int AW, int DW>
static void fwd_get(const ap_uint<AW> ha[FW], const ap_uint<DW> hd[FW], const bool hv[FW],
                    ap_uint<AW> a, ap_uint<DW> &x) {
#pragma HLS INLINE
    for (int k = FW - 1; k >= 0; k--) {        // oldest first, so the newest match wins
#pragma HLS UNROLL
        if (hv[k] && ha[k] == a) x = hd[k];
    }
}
template <int AW, int DW>
static void fwd_push(ap_uint<AW> ha[FW], ap_uint<DW> hd[FW], bool hv[FW],
                     ap_uint<AW> a, ap_uint<DW> x, bool v) {
#pragma HLS INLINE
    for (int k = FW - 1; k > 0; k--) {
#pragma HLS UNROLL
        ha[k] = ha[k - 1]; hd[k] = hd[k - 1]; hv[k] = hv[k - 1];
    }
    ha[0] = a; hd[0] = x; hv[0] = v;
}
#define HIST(name, AW, DW)                                              \
    static ap_uint<AW> name##_a[FW]; static ap_uint<DW> name##_d[FW];   \
    static bool name##_v[FW];                                           \
    _Pragma("HLS ARRAY_PARTITION variable=name##_a type=complete")      \
    _Pragma("HLS ARRAY_PARTITION variable=name##_d type=complete")      \
    _Pragma("HLS ARRAY_PARTITION variable=name##_v type=complete")
#define HIST_CLEAR(name) for (int k = 0; k < FW; k++) { _Pragma("HLS UNROLL") name##_v[k] = false; }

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
        beat = (in.read(), beat(511, 128));    // shift the new Tob in from the top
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
// 4-way set-associative hash table: bucket = 4 x 128-bit entries, read as one 512-bit word.
// Entry: [47:0] ref, [48] side, [49] in window, [63:50] ladder idx, [95:64] shares, [96] valid
static ap_uint<NB_BITS> hash(ap_uint<48> r) {
#pragma HLS INLINE
    return r(13, 0) ^ r(27, 14) ^ r(41, 28) ^ (ap_uint<NB_BITS>)r(47, 42);
}

static void orders(hls::stream<ap_uint<128>> &in, const ap_uint<32> *bases, ap_uint<64> *stats,
                   int n, int clear, hls::stream<Delta> &out) {
    static ap_uint<512> table[NB];
#pragma HLS BIND_STORAGE variable=table type=ram_2p impl=uram
    HIST(ht, NB_BITS, 512)
    static bool repl_ok = false;
    static ap_uint<1> repl_side = 0;
    ap_uint<32> base[NSYM];

    if (clear) {
        for (int i = 0; i < NB; i++) {
#pragma HLS PIPELINE II=1
            table[i] = 0;
        }
        HIST_CLEAR(ht)
        repl_ok = false;
    }
    for (int s = 0; s < NSYM; s++) {
#pragma HLS PIPELINE II=1
        base[s] = bases[s];
    }

    ap_uint<64> n_over = 0, n_outwin = 0, n_unknown = 0;
    for (int i = 0; i < n; i++) {
#pragma HLS PIPELINE II=1
#pragma HLS DEPENDENCE variable=table type=inter dependent=false
        ap_uint<128> o = in.read();
        ap_uint<48> ref = o(47, 0);
        ap_uint<SYM_BITS> sym = o(48 + SYM_BITS - 1, 48);
        ap_uint<3> type = o(58, 56);
        ap_uint<1> side = o[59];
        ap_uint<32> price = o(95, 64), shares = o(127, 96);
        ap_uint<32> b0 = base[sym];

        // Ladder index of the price (only used by adds; independent of the table, so off
        // the critical loop). Asks are mirrored so the best level is the highest index.
        bool is_add = type == OP_ADD || (type == OP_REPL_ADD && repl_ok);
        ap_uint<1> aside = type == OP_REPL_ADD ? repl_side : side;
        ap_uint<32> off = price - b0;
        ap_uint<32> tick = off / TICK;
        bool inwin = price >= b0 && off % TICK == 0 && tick < L;
        idx_t idx = aside ? (idx_t)(L - 1 - tick) : (idx_t)tick;

        // Read the bucket, then override with any newer in-flight write to it.
        ap_uint<NB_BITS> a = hash(ref);
        ap_uint<512> b = table[a];
        fwd_get<NB_BITS, 512>(ht_a, ht_d, ht_v, a, b);

        ap_uint<128> e[WAYS];
#pragma HLS ARRAY_PARTITION variable=e type=complete
        int hit = WAYS, fr = WAYS;
        for (int w = WAYS - 1; w >= 0; w--) {
#pragma HLS UNROLL
            e[w] = b(128 * w + 127, 128 * w);
            if (e[w][96] && e[w](47, 0) == ref) hit = w;
            if (!e[w][96]) fr = w;
        }

        Delta d;
        d.bk = (sym, side); d.idx = 0; d.dq = 0; d.lv = false; d.base = b0;
        if (is_add) {
            d.bk = (sym, aside);
            if (shares != 0 && hit == WAYS) {
                if (fr < WAYS) {
                    ap_uint<128> ne = 0;
                    ne(47, 0) = ref; ne[48] = aside; ne[49] = inwin; ne(63, 50) = idx;
                    ne(95, 64) = shares; ne[96] = 1;
                    e[fr] = ne;
                    d.idx = idx; d.dq = shares; d.lv = inwin;
                    if (!inwin) n_outwin++;
                } else {
                    n_over++;                   // bucket full: order dropped (counted, must be 0)
                }
            }
        } else if (type >= OP_EXEC && type <= OP_REPL_DEL) {
            if (hit < WAYS) {
                ap_uint<128> x = e[hit];
                ap_uint<32> have = x(95, 64);
                ap_uint<32> q = (type == OP_EXEC || type == OP_CANCEL) && shares < have ? shares : have;
                x(95, 64) = have - q;
                x[96] = have != q;
                e[hit] = x;
                d.bk = (sym, (ap_uint<1>)x[48]); d.idx = x(63, 50); d.dq = -(ap_int<33>)q; d.lv = x[49];
                if (type == OP_REPL_DEL) repl_side = x[48];
            } else {
                n_unknown++;
            }
            if (type == OP_REPL_DEL) repl_ok = hit < WAYS;
        }

        ap_uint<512> nb = (e[3], e[2], e[1], e[0]);
        table[a] = nb;
        fwd_push<NB_BITS, 512>(ht_a, ht_d, ht_v, a, nb, true);
        out.write(d);
    }
    if (!clear) { stats[0] = n_over; stats[1] = n_outwin; stats[2] = n_unknown; }
}

// ── Stage 2: price ladder (shares per level) ──────────────────────────────────
typedef ap_uint<SYM_BITS + 1 + LVL_BITS> laddr_t;   // {sym, side, idx}

static void ladder(hls::stream<Delta> &in, int n, int clear, hls::stream<Level> &out) {
    static ap_uint<32> qty[NSYM * 2 * L];
#pragma HLS BIND_STORAGE variable=qty type=ram_2p impl=uram
    HIST(hq, SYM_BITS + 1 + LVL_BITS, 32)
    if (clear) {
        for (int i = 0; i < NSYM * 2 * L; i++) {
#pragma HLS PIPELINE II=1
            qty[i] = 0;
        }
        HIST_CLEAR(hq)
    }
    for (int i = 0; i < n; i++) {
#pragma HLS PIPELINE II=1
#pragma HLS DEPENDENCE variable=qty type=inter dependent=false
        Delta d = in.read();
        laddr_t a = (d.bk, d.idx);
        ap_uint<32> q = qty[a];
        fwd_get<SYM_BITS + 1 + LVL_BITS, 32>(hq_a, hq_d, hq_v, a, q);
        ap_uint<32> nq = d.lv ? (ap_uint<32>)(q + d.dq) : q;
        if (d.lv) qty[a] = nq;
        fwd_push<SYM_BITS + 1 + LVL_BITS, 32>(hq_a, hq_d, hq_v, a, nq, d.lv);
        Level v; v.bk = d.bk; v.idx = d.idx; v.q = nq; v.lv = d.lv; v.base = d.base;
        out.write(v);
    }
}

// ── Stage 3: two-level bitmap of non-empty levels -> best level ───────────────
// L0: one bit per level (W words of 64 bits per side). L1: one bit per L0 word.
// Best = highest set bit: count-leading-zeros on L1 picks the word, then on that word.
// L0 is kept twice (l0a for the read-modify-write, l0b for the best-word read) because
// one cycle needs three accesses and a RAM has two ports.
typedef ap_uint<SYM_BITS + 1 + LVL_BITS - 6> waddr_t;  // {sym, side, word}

static void bitmap(hls::stream<Level> &in, int n, int clear, hls::stream<Best> &out) {
    static ap_uint<64> l0a[NSYM * 2 * W], l0b[NSYM * 2 * W];
    static ap_uint<W> l1[NSYM * 2];
    HIST(h0, SYM_BITS + 1 + LVL_BITS - 6, 64)
    HIST(h1, SYM_BITS + 1, W)
    if (clear) {
        for (int i = 0; i < NSYM * 2 * W; i++) {
#pragma HLS PIPELINE II=1
            l0a[i] = 0; l0b[i] = 0;
            if (i < NSYM * 2) l1[i] = 0;
        }
        HIST_CLEAR(h0) HIST_CLEAR(h1)
    }
    for (int i = 0; i < n; i++) {
#pragma HLS PIPELINE II=1
#pragma HLS DEPENDENCE variable=l0a type=inter dependent=false
#pragma HLS DEPENDENCE variable=l0b type=inter dependent=false
#pragma HLS DEPENDENCE variable=l0b type=intra dependent=false
#pragma HLS DEPENDENCE variable=l1 type=inter dependent=false
        Level v = in.read();
        ap_uint<LVL_BITS - 6> wi = v.idx(LVL_BITS - 1, 6);
        waddr_t wa = (v.bk, wi);

        ap_uint<64> w = l0a[wa];
        fwd_get<SYM_BITS + 1 + LVL_BITS - 6, 64>(h0_a, h0_d, h0_v, wa, w);
        if (v.lv) { w[v.idx(5, 0)] = v.q != 0; l0a[wa] = w; l0b[wa] = w; }
        fwd_push<SYM_BITS + 1 + LVL_BITS - 6, 64>(h0_a, h0_d, h0_v, wa, w, v.lv);

        ap_uint<W> t = l1[v.bk];
        fwd_get<SYM_BITS + 1, W>(h1_a, h1_d, h1_v, v.bk, t);
        if (v.lv) { t[wi] = w != 0; l1[v.bk] = t; }
        fwd_push<SYM_BITS + 1, W>(h1_a, h1_d, h1_v, v.bk, t, v.lv);

        Best r;
        r.bk = v.bk; r.idx = v.idx; r.q = v.q; r.lv = v.lv; r.base = v.base;
        r.any = t != 0;
        ap_uint<LVL_BITS - 6> wb = W - 1 - t.countLeadingZeros();
        waddr_t ra = (v.bk, wb);
        ap_uint<64> bw = l0b[ra];
        fwd_get<SYM_BITS + 1 + LVL_BITS - 6, 64>(h0_a, h0_d, h0_v, ra, bw);
        ap_uint<6> bb = 63 - bw.countLeadingZeros();
        r.best = (wb, bb);
        out.write(r);
    }
}

// ── Stage 4: best quantity + both sides -> Tob ────────────────────────────────
// shadow is a second copy of the ladder quantities (written from stage 2's results) so
// the best level's quantity can be read at a different address than the one updated.
// tobt keeps each side's latest {any, best idx, qty}; the untouched side is read from it.
typedef ap_uint<1 + LVL_BITS + 32> side_t;          // {any, idx, qty}

static void assemble(hls::stream<Best> &in, int n, int clear, hls::stream<ap_uint<128>> &out) {
    static ap_uint<32> shadow[NSYM * 2 * L];
#pragma HLS BIND_STORAGE variable=shadow type=ram_2p impl=uram
    static side_t tobt[NSYM * 2];
    HIST(hs, SYM_BITS + 1 + LVL_BITS, 32)
    HIST(htb, SYM_BITS + 1, 1 + LVL_BITS + 32)
    if (clear) {
        for (int i = 0; i < NSYM * 2 * L; i++) {
#pragma HLS PIPELINE II=1
            shadow[i] = 0;
            if (i < NSYM * 2) tobt[i] = 0;
        }
        HIST_CLEAR(hs) HIST_CLEAR(htb)
    }
    for (int i = 0; i < n; i++) {
#pragma HLS PIPELINE II=1
#pragma HLS DEPENDENCE variable=shadow type=inter dependent=false
#pragma HLS DEPENDENCE variable=shadow type=intra dependent=false
#pragma HLS DEPENDENCE variable=tobt type=inter dependent=false
#pragma HLS DEPENDENCE variable=tobt type=intra dependent=false
        Best v = in.read();
        laddr_t sa = (v.bk, v.idx);
        if (v.lv) shadow[sa] = v.q;
        fwd_push<SYM_BITS + 1 + LVL_BITS, 32>(hs_a, hs_d, hs_v, sa, v.q, v.lv);

        laddr_t ba = (v.bk, v.best);
        ap_uint<32> bq = shadow[ba];
        fwd_get<SYM_BITS + 1 + LVL_BITS, 32>(hs_a, hs_d, hs_v, ba, bq);
        side_t cur = (ap_uint<1>(v.any), v.best, bq);

        tobt[v.bk] = cur;
        fwd_push<SYM_BITS + 1, 1 + LVL_BITS + 32>(htb_a, htb_d, htb_v, v.bk, cur, true);
        book_t ob = v.bk ^ 1;                          // same symbol, other side
        side_t oth = tobt[ob];
        fwd_get<SYM_BITS + 1, 1 + LVL_BITS + 32>(htb_a, htb_d, htb_v, ob, oth);

        side_t bid = v.bk[0] ? oth : cur, ask = v.bk[0] ? cur : oth;
        bool bany = bid[LVL_BITS + 32], aany = ask[LVL_BITS + 32];
        idx_t bidx = bid(LVL_BITS + 31, 32), aidx = ask(LVL_BITS + 31, 32);
        ap_uint<32> bpx = v.base + (ap_uint<32>)bidx * TICK;
        ap_uint<32> apx = v.base + (ap_uint<32>)(idx_t)(L - 1 - aidx) * TICK;
        ap_uint<128> t;
        t(31, 0)   = bany ? bpx : (ap_uint<32>)0;
        t(63, 32)  = bany ? (ap_uint<32>)bid(31, 0) : (ap_uint<32>)0;
        t(95, 64)  = aany ? apx : (ap_uint<32>)0;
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
#pragma HLS INTERFACE mode=m_axi port=bases bundle=gmem2 depth=64
#pragma HLS INTERFACE mode=m_axi port=stats bundle=gmem2 depth=4
#pragma HLS DATAFLOW
    hls::stream<ap_uint<512>, 64> s_in, s_out;
    hls::stream<ap_uint<128>, 16> s_op, s_tob;
    hls::stream<Delta, 16> s_d;
    hls::stream<Level, 16> s_l;
    hls::stream<Best, 16> s_b;
    load_beats(ops, n, s_in);
    split(s_in, n, s_op);
    orders(s_op, bases, stats, n, clear, s_d);
    ladder(s_d, n, clear, s_l);
    bitmap(s_l, n, clear, s_b);
    assemble(s_b, n, clear, s_tob);
    pack(s_tob, n, s_out);
    store_beats(s_out, n, tobs);
}
