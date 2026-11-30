// itch_conv: NASDAQ TotalView-ITCH 5.0 (BinaryFILE: 2-byte length + message) -> ops.bin
//
//   zcat day.gz | itch_conv stats > stats.tsv
//       per stock locate: ticker, message counts, add-price percentiles
//   zcat day.gz | itch_conv ops stats.tsv <n_syms> <levels> <outdir>
//       picks the n_syms busiest symbols whose add-price p1..p99 fits in <levels> ticks,
//       writes outdir/ops.bin (Op), outdir/ts.bin (uint64 ns since midnight per op),
//       outdir/syms.txt (slot ticker locate base_price n_ops)
//
// Field offsets follow the ITCH 5.0 spec; all integers are big-endian.
#include "../common/ops.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

static inline uint64_t be(const uint8_t *p, int n) { uint64_t v = 0; for (int i = 0; i < n; i++) v = v << 8 | p[i]; return v; }

// Streams messages from stdin. fn(const uint8_t *msg, uint16_t len) per message.
template <class F> static uint64_t for_each_msg(F fn) {
    static uint8_t buf[1 << 20];
    size_t have = 0, pos = 0; uint64_t n = 0;
    auto fill = [&](size_t need) {               // make buf[pos, pos+need) valid; false at EOF
        if (have - pos >= need) return true;
        std::memmove(buf, buf + pos, have - pos); have -= pos; pos = 0;
        while (have < need) {
            size_t got = fread(buf + have, 1, sizeof(buf) - have, stdin);
            if (!got) return false;
            have += got;
        }
        return true;
    };
    while (fill(2)) {
        uint16_t len = be(buf + pos, 2);
        if (!fill(2u + len)) break;              // truncated tail
        fn(buf + pos + 2, len);
        pos += 2 + len; n++;
    }
    return n;
}

struct SymStats {
    std::string ticker;
    uint64_t n[7] = {};            // ADD EXEC CANCEL DELETE REPLACE(=2 ops) other
    uint64_t seen = 0;
    std::vector<uint32_t> sample;  // reservoir of add prices
    uint64_t ops() const { return n[OP_ADD] + n[OP_EXEC] + n[OP_CANCEL] + n[OP_DELETE] + 2 * n[OP_REPL_DEL]; }
};

static int cmd_stats() {
    std::vector<SymStats> s(65536);
    std::mt19937_64 rng(1);
    auto add_price = [&](SymStats &x, uint32_t p) {
        if (x.sample.size() < 4096) x.sample.push_back(p);
        else { uint64_t j = rng() % (x.seen + 1); if (j < 4096) x.sample[j] = p; }
        x.seen++;
    };
    uint64_t total = for_each_msg([&](const uint8_t *m, uint16_t) {
        SymStats &x = s[be(m + 1, 2)];
        switch (m[0]) {
            case 'R': { char t[9] = {}; std::memcpy(t, m + 11, 8);
                        x.ticker = t; x.ticker.erase(x.ticker.find_last_not_of(' ') + 1); break; }
            case 'A': case 'F': x.n[OP_ADD]++; add_price(x, be(m + 32, 4)); break;
            case 'E': case 'C': x.n[OP_EXEC]++; break;
            case 'X': x.n[OP_CANCEL]++; break;
            case 'D': x.n[OP_DELETE]++; break;
            case 'U': x.n[OP_REPL_DEL]++; add_price(x, be(m + 31, 4)); break;
        }
    });
    printf("#locate\tticker\tops\tadd\texec\tcancel\tdelete\treplace\tp1\tp50\tp99\n");
    for (size_t i = 0; i < s.size(); i++) {
        auto &x = s[i];
        if (!x.ops()) continue;
        std::sort(x.sample.begin(), x.sample.end());
        auto q = [&](double f) { return x.sample.empty() ? 0u : x.sample[(size_t)(f * (x.sample.size() - 1))]; };
        printf("%zu\t%s\t%llu\t%llu\t%llu\t%llu\t%llu\t%llu\t%u\t%u\t%u\n", i, x.ticker.c_str(),
               (unsigned long long)x.ops(), (unsigned long long)x.n[OP_ADD], (unsigned long long)x.n[OP_EXEC],
               (unsigned long long)x.n[OP_CANCEL], (unsigned long long)x.n[OP_DELETE],
               (unsigned long long)x.n[OP_REPL_DEL], q(0.01), q(0.5), q(0.99));
    }
    fprintf(stderr, "messages: %llu\n", (unsigned long long)total);
    return 0;
}

static int cmd_ops(const char *stats_path, int nsyms, uint32_t levels, const std::string &out) {
    struct Row { int locate; std::string t; uint64_t ops; uint32_t p1, p50, p99; };
    std::vector<Row> rows;
    std::ifstream f(stats_path);
    for (std::string line; std::getline(f, line);) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ss(line); Row r; uint64_t d;
        ss >> r.locate >> r.t >> r.ops >> d >> d >> d >> d >> d >> r.p1 >> r.p50 >> r.p99;
        // Penny-tick stocks (>= $1) whose bulk of quoting fits in half the ladder.
        if (r.p1 >= 10000 && (uint64_t)(r.p99 - r.p1) < (uint64_t)levels * TICK / 2) rows.push_back(r);
    }
    std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.ops > b.ops; });
    if ((int)rows.size() > nsyms) rows.resize(nsyms);

    std::vector<int> slot(65536, -1);
    std::vector<uint64_t> nops(rows.size());
    FILE *fs = fopen((out + "/syms.txt").c_str(), "w");
    for (size_t i = 0; i < rows.size(); i++) {
        slot[rows[i].locate] = i;
        // Centre the ladder on the median quote; base is a multiple of TICK.
        int64_t base = (int64_t)rows[i].p50 / TICK * TICK - (int64_t)levels / 2 * TICK;
        // At least $1.00: sub-penny prices are only legal below $1 (SEC Rule 612), so the
        // window never holds an off-tick price, and sub-dollar stubs ($0.0001 bids) fall
        // below it as "worse" instead of inside it off-tick ("better": flagged all day).
        if (base < 100 * TICK) base = 100 * TICK;
        rows[i].p1 = (uint32_t)base;   // reuse field as base
    }
    FILE *fo = fopen((out + "/ops.bin").c_str(), "wb"), *ft = fopen((out + "/ts.bin").c_str(), "wb");
    if (!fs || !fo || !ft) { perror("open output"); return 1; }
    uint64_t max_ref = 0;
    auto emit = [&](const Op &o, uint64_t ts, int s) { fwrite(&o, 16, 1, fo); fwrite(&ts, 8, 1, ft); nops[s]++; };
    for_each_msg([&](const uint8_t *m, uint16_t) {
        int s = slot[be(m + 1, 2)];
        if (s < 0) return;
        uint64_t ts = be(m + 5, 6), ref = be(m + 11, 8);
        if (std::strchr("AFECXDU", m[0])) max_ref = std::max(max_ref, ref);
        switch (m[0]) {
            case 'A': case 'F':
                emit(make_op(OP_ADD, s, m[19] == 'S', ref, be(m + 32, 4), be(m + 20, 4)), ts, s); break;
            case 'E': case 'C':
                emit(make_op(OP_EXEC, s, 0, ref, 0, be(m + 19, 4)), ts, s); break;
            case 'X':
                emit(make_op(OP_CANCEL, s, 0, ref, 0, be(m + 19, 4)), ts, s); break;
            case 'D':
                emit(make_op(OP_DELETE, s, 0, ref, 0, 0), ts, s); break;
            case 'U': {
                uint64_t nref = be(m + 19, 8);
                max_ref = std::max(max_ref, nref);
                emit(make_op(OP_REPL_DEL, s, 0, ref, 0, 0), ts, s);
                emit(make_op(OP_REPL_ADD, s, 0, nref, be(m + 31, 4), be(m + 27, 4)), ts, s);
                break;
            }
        }
    });
    if (max_ref >> 48) { fprintf(stderr, "order ref %llu exceeds 48 bits\n", (unsigned long long)max_ref); return 1; }
    uint64_t tot = 0;
    for (size_t i = 0; i < rows.size(); i++) {
        fprintf(fs, "%zu %s %d %u %llu\n", i, rows[i].t.c_str(), rows[i].locate, rows[i].p1, (unsigned long long)nops[i]);
        tot += nops[i];
    }
    fclose(fs); fclose(fo); fclose(ft);
    fprintf(stderr, "%zu symbols, %llu ops, max order ref %llu\n", rows.size(), (unsigned long long)tot,
            (unsigned long long)max_ref);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "stats")) return cmd_stats();
    if (argc == 6 && !strcmp(argv[1], "ops")) return cmd_ops(argv[2], atoi(argv[3]), atoi(argv[4]), argv[5]);
    fprintf(stderr, "usage: itch_conv stats | itch_conv ops stats.tsv n_syms levels outdir\n");
    return 2;
}
