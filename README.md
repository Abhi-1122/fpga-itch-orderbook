# FPGA Limit Order Book: a full NASDAQ day in 180 ms

A 64-symbol limit order book in **Vitis HLS (C++)**, running on an **AMD Alveo U50** at
**one market-data event per clock cycle**. It replays a full trading day of real NASDAQ
TotalView-ITCH 5.0 data, **46.5 million order events, in 180 ms**. All 46.5 million
top-of-book outputs are verified against two independent CPU order books on every run:
**zero mismatches**.

| Full NASDAQ day, 2019-12-30, 64 most active symbols | Result |
|---|---|
| Order events | **46,466,950** adds, executions, cancels, deletes and replaces |
| Throughput on the U50 at 262.6 MHz | **258.1 M events/s**, the whole day in **180.1 ms** |
| Speed-up over an optimized C++ book on one laptop core (i7-12650H) | **7.4×** |
| Speed-up over the same book on one core of the U50's host server (Xeon E5-2640 v4) | **13.9×** |
| Speed-up over a `std::map` book on the same server core | **49×** |
| Correctness | **0 mismatches** on every output of 5 runs |
| Latency | **217 ns**, fixed: every event takes exactly the same time |
| Clock cycles per event, kernel launches included | **1.02** |
| Chip used | 4.3% LUT, 3.0% FF, 9.5% BRAM, 70% URAM, 16 DSP |

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/throughput-dark.svg">
  <img alt="Throughput on the full NASDAQ day in million events per second: FPGA 258.1; FastBook 34.9 on a laptop core and 18.6 on a server core; RefBook 11.8 on a laptop core and 5.3 on a server core" src="docs/throughput-light.svg">
</picture>

## Highlights

- **Real data, end to end.** Full trading days of NASDAQ and NASDAQ BX ITCH 5.0 data, parsed
  from the raw exchange files, not synthetic benchmarks.
- **One event per cycle, sustained.** Eleven hardware stages run concurrently, each a
  pipeline with an initiation interval of 1, for 46 million events with no stalls.
- **Deterministic latency.** Every event takes the same 57 cycles, so the worst case equals
  the typical case.
- **Exact.** Every output is checked bit for bit against a C++ model and a `std::map`
  reference book, in C simulation, RTL co-simulation and on the hardware.
- **Small.** The whole book uses 4% of the chip's logic.

## Architecture

The book is a chain of hardware stages connected by FIFOs (Vitis HLS `DATAFLOW`). A new event
enters every stage on every clock cycle:

```
HBM ─► split ─► prep ─► orders ─► ladder ─► l0_update ─► l1_update ─► best_read ─► assemble ─► HBM
                hashes, hash table  shares     L0 bitmap    L1 bitmap +    best L0     best qty,
                /100     (URAM)     per level  word         best word      word        both sides
                         2×64K×4    (URAM)
```

Executions and cancels carry only an order's reference number, so the book keeps an
**order table** (reference → side, price level, remaining shares) next to a **price ladder**
(level → total shares) and finds the new best bid and ask after every event.

## Engineering

**Hazard forwarding at one event per cycle.** Every book stage does a read-modify-write on
its memory each cycle, and back-to-back events often hit the same order or price level. Each
stage keeps its last 6 writes in registers and forwards the newest match in place of the
stale memory value, the same technique a CPU pipeline uses. This keeps the pipeline at full
rate where stalling would cost 13–42% of throughput on real data
([`tools/stall_study.cpp`](tools/stall_study.cpp)).

**Constant-time best price.** Each side has 8,192 price levels. A two-level bitmap with
count-leading-zeros finds the best non-empty level in a fixed number of cycles, however many
levels are occupied. Asks are stored mirrored so both sides share one search circuit.

**An order table that never overflows.** A two-choice hash table of 2 × 65,536 buckets ×
4 ways in UltraRAM checks all 8 candidate slots in parallel in one cycle. At the NASDAQ day's
peak of 165,333 live orders it overflows **0** times, where a single table would overflow
2.8 million times ([`tools/hash_study.cpp`](tools/hash_study.cpp)).

**Timing closure from 10.7 ns to 3.8 ns.** The order-table stage first synthesized at
10.7 ns. It was brought to a 262.6 MHz clock by:
- an AND-OR forwarding mux driven by address-only select signals;
- updating all 8 hash ways in parallel and selecting at the end;
- splitting the bitmap search into three stages;
- free-running pipelines (`style=frp`);
- an exact divide-by-100 by reciprocal multiply, proven for all 2^20 inputs
  ([`tools/div100_check.cpp`](tools/div100_check.cpp));
- a dedicated `prep` stage for all per-event arithmetic, which raised the clock from 232.7 to
  262.6 MHz and cut latency from 228 to 217 ns.

**Dense on-chip memory.** Two 32-bit price levels are packed into each UltraRAM word, which
fits the whole book for 64 symbols in on-chip memory.

**Complete coverage.** The ladder spans $81.92 per symbol and side. Orders outside that
window stay in the order table, and when one could be the best price the output carries a
flag for a software path. During market hours (9:30–16:00) no output needs it.

The full design walkthrough is in [`docs/DESIGN.md`](docs/DESIGN.md).

## Verification

| Level | Check | Data |
|---|---|---|
| CPU | `FastBook` (C++ model of the FPGA algorithm) equals `RefBook` (`std::map`) on every unflagged output | full BX and NASDAQ days |
| C simulation | kernel equals `FastBook` bit for bit and `RefBook` on every unflagged output | stress set, full BX and NASDAQ days |
| C/RTL co-simulation | the same checks on the cycle-accurate RTL | 16K-event adversarial stress set |
| Hardware | the same checks on every output of every run on the U50 | full BX and NASDAQ days, 5 runs each |

[`tools/stress_gen.cpp`](tools/stress_gen.cpp) builds an adversarial event stream to exercise
every forwarding path in RTL co-simulation:
- order references built by inverting the hash so they collide in both tables;
- back-to-back events on one order;
- the best level emptied over and over;
- prices on bitmap word boundaries;
- out-of-window orders.

## Results

| Dataset (64 symbols) | Events | FPGA time | Throughput | Mismatches |
|---|---|---|---|---|
| NASDAQ, 2019-12-30 | 46,466,950 | 180.1 ms | **258.1 M/s** | **0** |
| NASDAQ BX, 2019-07-30 | 5,914,274 | 22.9 ms | **257.7 M/s** | **0** |

Medians of 5 runs on the U50; raw output is in [`results/card/`](results/card/). Throughput
is kernel execution time over the full day. Latency is the pipeline depth from the HLS
schedule at the achieved clock. The CPU books were measured on the same data, single-threaded,
with per-event `rdtsc` timing.

## Repository layout

| Path | What |
|---|---|
| `hls/ob_kernel.cpp`, `hls/ob.h` | the FPGA kernel |
| `hls/tb.cpp` | C-sim / co-sim testbench |
| `hls/*.cfg`, `hls/Makefile`, `hls/slurm.sh` | build flow |
| `host/host.cpp` | XRT host: runs the card, verifies every output, CPU baselines |
| `ref/ref_book.h` | `RefBook`, the specification: a plain `std::map` book |
| `ref/fast_book.h` | `FastBook`: the FPGA algorithm in C++, also the optimized CPU baseline |
| `ref/cpu_book.cpp` | CPU check and benchmark driver |
| `tools/itch_conv.cpp` | ITCH 5.0 parser: symbol selection and fixed 16-byte events |
| `tools/stress_gen.cpp` | adversarial hazard stress generator |
| `tools/*_study.cpp`, `tools/div100_check.cpp` | measurements behind the design decisions |
| `scripts/plot_throughput.py` | regenerates the chart above |
| `docs/DESIGN.md` | design walkthrough |
| `results/card/` | raw output of the hardware runs |

## Reproducing

CPU side (any Linux machine):

```bash
make && make studies
scripts/fetch.sh 'https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/12302019.NASDAQ_ITCH50.gz' 3524013057 data/raw/nasdaq_20191230.gz 12
scripts/prep_data.sh data/raw/nasdaq_20191230.gz data/itch_nasdaq    # parse, pick 64 symbols, CPU check
build/cpu_book bench data/itch_nasdaq 8192                            # CPU benchmarks
OB_DATA=$PWD/data build/tb itch_nasdaq                                # kernel C simulation, full day
```

FPGA side (Vitis 2025.1, platform `xilinx_u50_gen3x16_xdma_5_202210_1`):

```bash
cd hls
make csim cosim       # C simulation, then C/RTL co-simulation on the stress set
make hw host          # bitstream (~2.5 h) and XRT host
zstd -19 ../data/itch_nasdaq/ops.bin -o <dir>/ops.bin.zst && cp ../data/itch_nasdaq/syms.txt <dir>/
./card_run.sh <dir> 5 # run on the card through the cluster's submission gate
```

The BX day is `https://emi.nasdaq.com/ITCH/Nasdaq%20BX%20ITCH/20190730.BX_ITCH_50.gz`.
