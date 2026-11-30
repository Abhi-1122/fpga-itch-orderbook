#!/bin/bash
# prep_data.sh <itch.gz> <outdir> [n_syms=64] [levels=8192]
#   ITCH day -> <outdir>/{ops.bin, ts.bin, syms.txt, tob_ref.bin} and the CPU-book check.
#   Also builds the hazard stress set in data/stress.
set -euo pipefail
cd "$(dirname "$0")/.."
GZ=$1; OUT=$2; NS=${3:-64}; LV=${4:-8192}
make -s
mkdir -p "$OUT" data/stress
zcat "$GZ" | build/itch_conv stats > "$OUT/stats.tsv"
zcat "$GZ" | build/itch_conv ops "$OUT/stats.tsv" "$NS" "$LV" "$OUT"
build/cpu_book check "$OUT" "$LV"
build/stress_gen data/stress 400000 1 "$LV"
build/cpu_book check data/stress "$LV"
