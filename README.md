# FPGA Limit Order Book: a full NASDAQ day on an AMD Alveo U50

A 64-symbol limit order book written in **Vitis HLS (C++)** that processes **one market-data
event per clock cycle** on an AMD Alveo U50. It replays a **full trading day of real NASDAQ
TotalView-ITCH 5.0 data (46.5 million order events) in 180 ms**. Every one of the 46.5 million
top-of-book outputs is checked against two independent CPU order books, with **zero mismatches**.

| Full NASDAQ day, 2019-12-30, 64 most active symbols | Result |
|---|---|
| Order events | **46,466,952** (adds, executions, cancels, deletes, replaces) |
| FPGA throughput (U50, 262.6 MHz) | **258.1 M events/s**, 180.1 ms for the whole day (median of 5 runs) |
| vs best CPU book, same server (Xeon E5-2640 v4) | **13.9×** (18.6 M events/s) |
| vs best CPU book, modern laptop core (i7-12650H) | **7.4×** (34.9 M events/s) |
| vs `std::map` book, same server | **49×** (5.3 M events/s) |
| Mismatches vs CPU reference, all 5 runs | **0** of 46,466,952 × 5 |
| Cycles per event, including kernel launches | **1.02** |
| Book pipeline latency | **~57 cycles ≈ 217 ns**, the same for every event |
| CPU book latency, same server: p50 / p99.99 / max | 67 ns / 6.4 µs / **20 ms** |
| FPGA resources | 4.3% LUT, 3.0% FF, 9.5% BRAM, 70% URAM, 16 DSP |

The raw output from the card is in [`results/card/`](results/card/).

## What it does

A market-data feed is a stream of order events: add an order, execute part of it, cancel
part of it, delete it, replace it. After each event, a trading system needs the **top of book**
for that symbol: best bid price and size, best ask price and size. Executions and cancels
carry only the order's reference number, not its price or side, so the book keeps an
**order table** (reference → side, price level, remaining shares) next to the **price ladder**
(level → total shares), and has to find the new best level after every change.

On the FPGA this is a chain of hardware stages connected by FIFOs (Vitis HLS `DATAFLOW`).
Every stage is a loop pipelined at **II=1**, so a new event enters each cycle:

```
HBM ─► split ─► prep ─► orders ─► ladder ─► l0_update ─► l1_update ─► best_read ─► assemble ─► HBM
                hashes, hash table  shares     L0 bitmap    L1 bitmap +    best L0     best qty,
                /100     (URAM)     per level  word         best word      word        both sides
                         2×64K×4    (URAM)
```

## The hard parts

**1. Read-after-write hazards at one event per cycle.** Each book stage does a read-modify-write
on its memory every cycle. Back-to-back events often hit the same order or price level, and the
next read happens before the previous write has landed (a loop-carried dependency). Each stage
keeps its last 6 writes in registers and **forwards** the newest matching one in place of the
stale memory value, like a CPU pipeline. HLS is then told the memory has no inter-iteration
dependency, so it schedules II=1. Stalling instead was measured on real data and would cost
13–42% of throughput ([`tools/stall_study.cpp`](tools/stall_study.cpp)).

**2. Finding the best price in O(1).** Each side has 8,192 price levels ($0.01 apart). A
two-level bitmap (one bit per level, one bit per 64-level word) plus count-leading-zeros finds
the best non-empty level in a fixed number of cycles, however many levels are occupied. Asks
are stored mirrored so bids and asks share the same search.

**3. An order table that never overflows.** A two-choice (d-left) hash table of 2 × 65,536
buckets × 4 ways in UltraRAM. All 8 candidate slots are checked in parallel in one cycle. On the
full NASDAQ day (165,333 live orders at peak), a single hash table overflows 2.8 million times;
this one overflows **0** times ([`tools/hash_study.cpp`](tools/hash_study.cpp)).

**4. Timing closure.** The first synthesis put the order-table stage at 10.7 ns against a
3.33 ns target. Fixes:
- an AND-OR forwarding mux with address-only select signals;
- updating all 8 ways in parallel and selecting at the end;
- splitting the bitmap into three stages;
- free-running pipelines (`style=frp`);
- an exact divide-by-100 by reciprocal multiply instead of a 36-cycle divider, checked for
  all 2^20 inputs in [`tools/div100_check.cpp`](tools/div100_check.cpp);
- moving all per-event math (hashes, divide, window checks) out of the one-cycle recurrence
  into its own stage. After place-and-route this lifted the clock from 232.7 to 262.6 MHz and
  cut per-event latency from 228 ns (~53 cycles) to 217 ns (~57 cycles at the faster clock). Both
  builds were run on the card: [`results/card/`](results/card/).

**5. Fitting the chip.** The first bitstream failed placement: 608 UltraRAMs needed, 544
available. Packing two 32-bit price levels per 72-bit URAM word brought it to 448.

**6. Never silently wrong.** The ladder covers an $81.92 window per symbol. An order outside it
is still tracked, and when it could be the true best, that side of the output carries a
**fallback flag** for software to serve. On the NASDAQ day that is 7,048 of 92.9 million sides
(0.0076%), all outside 9:30–16:00.

Every design decision, and the course concept it comes from, is in
[`docs/DESIGN.md`](docs/DESIGN.md).

## Verification

| Level | Check | Data |
|---|---|---|
| CPU | `FastBook` (C++ model of the FPGA algorithm) == `RefBook` (`std::map`) on every unflagged side | full BX and NASDAQ days |
| C simulation | kernel == `FastBook` bit for bit (flags included), and == `RefBook` on unflagged sides | stress set, full BX day, full NASDAQ day |
| C/RTL co-simulation | same checks on the cycle-accurate RTL, which is where a missing forward would show | 16K-event adversarial stress set |
| Hardware | same checks on every output of every run on the U50 | full BX and NASDAQ days, 5 runs each |

C simulation cannot catch a forwarding bug, because in C every write is visible at once.
[`tools/stress_gen.cpp`](tools/stress_gen.cpp) generates an adversarial stream for the
co-simulation:
- refs built by inverting the hash so they collide in the same buckets of both tables;
- back-to-back events on one order;
- the best level emptied over and over;
- prices on bitmap word boundaries;
- out-of-window orders.

## Benchmarks

All numbers come from the U50 server: the FPGA kernel and both CPU books run on the same
machine (Intel Xeon E5-2640 v4 @ 2.40 GHz) and the same data, the full NASDAQ day.

| | Throughput | p50 | p99 | p99.9 | p99.99 | max |
|---|---|---|---|---|---|---|
| **FPGA kernel** (U50, 262.6 MHz) | **258.1 M/s** | 217 ns | 217 ns | 217 ns | 217 ns | 217 ns |
| `FastBook` (flat ladder + bitmaps + open addressing) | 18.6 M/s | 67 ns | 136 ns | 231 ns | 6.4 µs | 20 ms |
| `RefBook` (`std::map` + `unordered_map`) | 5.3 M/s | 189 ns | 413 ns | 561 ns | 15.4 µs | 21 ms |

The CPU books run single-threaded. Their tails vary from run to run on this shared server:
across three runs, `FastBook`'s p99.99 ranged from 394 ns to 6.4 µs and its max from 20 to
22 ms. A modern laptop core is faster and quieter:

| Same data, laptop i7-12650H (pinned core) | Throughput | p50 | p99 | p99.9 | p99.99 | max |
|---|---|---|---|---|---|---|
| `FastBook` | 34.9 M/s | 37 ns | 94 ns | 246 ns | 2.3 µs | 73 µs |
| `RefBook` | 11.8 M/s | 91 ns | 222 ns | 377 ns | 5.5 µs | 1.3 ms |

How the numbers are measured:
- **FPGA throughput** is kernel execution time over the whole day, which is uploaded to HBM in
  8M-event chunks. The book stays in on-chip RAM between calls; the PCIe copies between chunks
  are not timed.
- **FPGA latency** is the pipeline depth from the HLS schedule: 51 cycles of stage pipelines
  plus about 6 FIFO hops, at the achieved 262.6 MHz. The pipelines are free-running with no
  data-dependent stalls, so every event takes the same time.
- **CPU latency** is per-event `rdtsc` around each update, calibrated against `steady_clock`,
  with no trimming of outliers.

What these numbers are not: they are not wire-to-wire. Events come from HBM, not from a network
port, and a host-driven call costs ~52 µs of PCIe round trip (measured, `pcie_roundtrip_4ops_us`).
The CPU's median per-event latency on a hot cache (37–67 ns) beats the FPGA pipeline (217 ns).
The FPGA's wins are throughput and its tail: its worst case is its typical case.

## Repository layout

| Path | What |
|---|---|
| `hls/ob_kernel.cpp`, `hls/ob.h` | the FPGA kernel |
| `hls/tb.cpp` | C-sim / co-sim testbench |
| `hls/*.cfg`, `hls/Makefile`, `hls/slurm.sh` | build flow |
| `host/host.cpp` | XRT host: runs the card, verifies every output, CPU baselines |
| `ref/ref_book.h` | `RefBook`, the specification: plain `std::map` book |
| `ref/fast_book.h` | `FastBook`: the FPGA algorithm in C++, also the fast CPU baseline |
| `ref/cpu_book.cpp` | CPU check and benchmark driver |
| `tools/itch_conv.cpp` | ITCH 5.0 parser: symbol selection and fixed 16-byte events |
| `tools/stress_gen.cpp` | adversarial hazard stress generator |
| `tools/*_study.cpp`, `tools/div100_check.cpp` | measurements behind the design decisions |
| `docs/DESIGN.md` | design walkthrough |
| `results/card/` | raw output of the hardware runs |
| `legacy/` | the earlier CPU-only version of this project (NSE tick data) |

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

The BX day used for the second dataset is
`https://emi.nasdaq.com/ITCH/Nasdaq%20BX%20ITCH/20190730.BX_ITCH_50.gz`.
