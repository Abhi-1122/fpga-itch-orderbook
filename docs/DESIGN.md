# Design walkthrough

How the FPGA order book works, why each decision was made, and which idea from an HLS
course it rests on. Read alongside `hls/ob_kernel.cpp`.

## 1. The problem

A market-data feed (NASDAQ TotalView-ITCH 5.0) is a stream of order events:

| ITCH message | Meaning | Book operation |
|---|---|---|
| `A`, `F` | add order | `ADD` ref, side, price, shares |
| `E`, `C` | order executed | `EXEC` ref, shares |
| `X` | partial cancel | `CANCEL` ref, shares |
| `D` | delete order | `DELETE` ref |
| `U` | replace order | `REPL_DEL` old ref, then `REPL_ADD` new ref, price, shares |

After every event a trading system needs the **top of book** of that symbol: best bid
price and size, best ask price and size. The engine here does that for 64 symbols at once,
one event per clock cycle.

Executions and cancels carry only the order reference, not the price. So the book needs an
**order table** (ref → side, price, remaining shares) next to the **price levels**
(price → total shares).

## 2. Data path

```
host: ITCH file ──itch_conv──► 16-byte ops ──XRT──► HBM[0]
                                                      │ 512-bit bursts (4 ops per beat)
FPGA kernel (DATAFLOW, every stage a PIPELINE II=1 loop, FIFOs between them):
  load_beats → split → prep → orders → ladder → l0_update → l1_update → best_read → assemble → pack → store_beats
                                                                                                │
host: compares every Tob with the CPU books ◄──XRT── HBM[1] ◄───────────────────────────────────┘
```

`itch_conv` only reshuffles fields (big-endian ITCH → fixed 16-byte records) and filters to
the chosen symbols. It keeps no book state; all book logic runs on the FPGA.

## 3. The stages

### orders: two-choice hash table (URAM)
- Two tables × 65,536 buckets × 4 ways (524,288 orders). A bucket is 4 × 96-bit entries, read as one
  384-bit word in one cycle. Entry: ref, side, in-window bit, "better" bit, ladder index,
  remaining shares. An entry is live while `shares != 0`.
- Each ref has a bucket in each table, picked by two **multiplicative hashes**
  (`(ref × odd constant) mod 2^48`, top 15 bits). A lookup reads both buckets and checks
  all 8 ways in parallel. An add goes to the bucket with fewer live orders.
- **Why two choices, and why this size:** measured on the full NASDAQ day
  (`tools/hash_study.cpp`, peak 165,333 live orders), one 4-way table overflows 2.8 million
  times; two-choice with 2 × 32K buckets (63% peak load) still overflows 34,704 times; two-choice
  with 2 × 64K buckets (32% peak load) overflows 0 times. Overflows are counted (`stats[0]`),
  never silent.
- **Why multiplicative hashes:** XOR folds have no multiplier latency, but on NASDAQ refs they
  overflowed 2,160 times at 26% load. The refs have structure that XOR does not break up.
- **Divide by 100 without a divider:** `(price − base) / 100` gave HLS a 36-cycle sequential
  divider. Inside the window the offset is below 2^20, and there `(x × 671089) >> 26 == x / 100`
  for every x (`tools/div100_check.cpp` checks all 2^20 inputs). One small multiply.

### ladder: shares per price level (URAM)
- `qty[symbol][side][level]`, 64 × 2 × 8,192 levels of $0.01 = an $81.92 window per symbol,
  centred on the symbol's median quote.
- **Asks are stored mirrored** (index `L−1−i`), so on both sides the best level is the
  highest non-empty index, and the same search hardware serves bids and asks.
- **Two levels per 64-bit word.** A URAM is 4K × 72 bits. One 32-bit level per entry wastes
  over half of each URAM: the ladder and its shadow copy took 256 URAMs each, and the first
  bitstream link failed placement at 608 URAMs against 544 in the U50's user region. Packed in
  pairs they take 128 each (448 total with the 2 × 64K-bucket order table). The stage reads the pair, updates one half, and sends
  the whole new pair downstream, so the shadow copy is still a plain write.

### l0_update, l1_update, best_read: finding the best level in O(1)
- **L0:** one bit per level (is it non-empty?), 128 words of 64 bits per side.
  **L1:** one bit per L0 word (does it contain any non-empty level?), 128 bits per side.
- Best level = count-leading-zeros on L1 (which word), then on that L0 word (which bit).
  This is a priority encoder, a few levels of logic and no loop, so it costs the same
  whether the book has 1 level or 8,000. The CPU equivalent is `__builtin_clzll`.
- **Why a second L0 copy (`l0b`):** each cycle needs three L0 accesses: read and write the
  updated word, and read the best word. A block RAM has two ports, so L0 is duplicated.
  The ladder is duplicated for the same reason (`shadow` in `assemble`).

### assemble: both sides → one Tob
- Reads the best level's quantity, and fetches the other side's last result from a
  per-side table (`tobt`), because an op only ever changes one side.
- Converts ladder indices back to prices (`base + idx × 100`).

## 4. Read-after-write hazards and forwarding (the core idea)

Every book stage does a **read-modify-write** on a memory each cycle. With II=1 the next
op reads the memory before the previous op's write has landed. This is a loop-carried
dependency: in hardware terms, a RAW data hazard in a pipeline.

The fix is the same as in a CPU pipeline: **forwarding**. Each stage keeps the last `FW` writes
(address, value) in registers. A memory read is replaced by the newest history entry with
the same address:

```cpp
ap_uint<512> b = fwd(hist_addr, hist_data, hist_valid, a, table[a]);   // newest write wins
... compute new value nb ...
table[a] = nb;
push(hist_addr, hist_data, hist_valid, a, nb);
```

Then HLS can be told the memory has no inter-iteration dependency
(`#pragma HLS DEPENDENCE variable=table type=inter dependent=false`) and schedules II=1.

**C simulation cannot catch a missing forward.** In C every write is visible at once. Only
C/RTL co-simulation runs the real pipeline. That is why `tools/stress_gen.cpp` exists: an
adversarial stream with back-to-back ops on one order, 4 orders per hot bucket, the same
price level over and over, the best level emptied repeatedly, and both sides of one symbol
interleaved. Co-simulation on it must give 0 mismatches.

**Stalls were measured and rejected.** The alternative to forwarding is to stall (insert a
bubble) when an op hits a bucket touched in the last D cycles. On real data that costs 13%
of throughput at D=4 and 42% at D=8 (`tools/stall_study.cpp`): bursts on one order are common.

## 5. Timing closure

II=1 is only half the job: the logic between reading the forwarded value and writing the new
one must fit in one clock cycle. First synthesis put `orders` at 10.7 ns (target 3.33 ns).
Fixes, in order:

| Change | Why it helps |
|---|---|
| Forwarding mux as AND-OR with address-only selects | data passes one AND-OR level instead of an 8-deep `if` chain |
| All 8 ways compute their update in parallel, select at the end | compare/subtract are no longer in series with "which way hit" |
| No valid bit (`live = shares != 0`) | one less state bit in the loop |
| Bitmap split into 3 stages | the best-word read no longer uses the forwarding history late in the cycle |
| `PIPELINE style=frp` | free-running pipeline: no stall enable fanned out to ~14,000 registers |
| Per-op math moved into a `prep` stage | hashes, `/100`, window checks depend only on the op, not on the table |

The first bitstream closed at 232.7 MHz (Vitis scales the clock down when timing fails). The
routed critical path was not the hash-table recurrence but the window math chained in front
of it: base lookup, subtract, the `/100` multiply, a `×100` check, then into the new entry,
13 logic levels in one cycle. None of it depends on book state, so `prep` computes it a stage
earlier, including both "worse" variants because a replace learns its side only in `orders`.
That build closed at 262.6 MHz, and `orders` went from 13 to 8 pipeline cycles.

| Build | Clock | Full NASDAQ day on the card | Pipeline latency |
|---|---|---|---|
| v1 | 232.7 MHz | 228.5 M events/s | ~53 cycles, 228 ns |
| v2 (`prep` stage) | 262.6 MHz | 258.1 M events/s | ~57 cycles, 217 ns |

## 6. Correctness: never silently wrong

The ladder covers an $81.92 window. An order outside it (a stub quote at $1.01, or a price
far from the median) is kept in the order table but not on the ladder. If such an order is
the true best, the window cannot show it.

So each side counts its live out-of-window orders in two classes: **better** (a bid above the
window, an ask below it, or off-tick) and **worse**. A side gets the **fallback flag**
(bit 31 of its price) when a better one exists, or when the window side is empty and a worse
one exists. A flagged side is served by the host's software book. On the full NASDAQ day
7,048 of 92.9 million sides were flagged (0.0076%), none of them between 9:30 and 16:00: they
are pre-market and after-hours sides whose only quote is a far-away stub. On the BX day, 0.

Windows start at $1.00 or above. Sub-penny prices are only legal below $1 (SEC Rule 612), so no
off-tick price can land inside a window, and $0.0001 stub bids fall below it as "worse". With
windows allowed to start at $0, those stubs sat inside the window off-tick, counted as
"better", and flagged one side of a dozen low-priced symbols all day (7.9% of all sides).

Verification, at every level:

| Check | Where |
|---|---|
| FastBook (CPU model of the same algorithm) == RefBook (plain `std::map`) on every unflagged side | `cpu_book check` |
| Kernel == FastBook bit-exact, flags included, and == RefBook on unflagged sides | `hls/tb.cpp` (csim: full days; cosim: stress set) |
| FPGA on the card == CPU books, every op of every run | `host/host.cpp` |

## 7. Course concepts used

| Concept | Where |
|---|---|
| Pipelining, initiation interval | every stage loop, II=1 |
| Loop-carried dependencies and "why II blows up" | the read-modify-write stages; forwarding instead of a higher II |
| Array partitioning | forwarding histories in registers (`ARRAY_PARTITION complete`) |
| Memory customisation | URAM for big tables, duplicated RAMs for a third port |
| DATAFLOW and FIFOs | 11 processes connected by `hls::stream` |
| `m_axi` bursts, HBM channels | 512-bit reads and writes, ops and results on separate pseudo-channels |
| Host / XRT | `host/host.cpp` |
