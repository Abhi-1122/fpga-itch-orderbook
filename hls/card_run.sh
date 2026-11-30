#!/bin/bash
# card_run.sh <dataset dir> [reps]: run build/hw/ob.xclbin + build/host on the U50 through the
# course gate (fpga-submit). Results land in hls/card/<dataset>-<time>/ (meta/, out/metrics.txt).
# The dataset dir holds syms.txt and ops.bin or ops.bin.zst (zstd -19, for days over the upload cap).
set -euo pipefail
cd "$(dirname "$0")"
DS=$(cd "$1" && pwd); REPS=${2:-5}
SUBMIT=~/fpga-client/fpga-client/fpga-submit
OPS=$(ls "$DS"/ops.bin.zst 2>/dev/null || echo "$DS/ops.bin")
mkdir -p card && cd card
$SUBMIT --check ../build/hw/ob.xclbin ../build/host --input "$OPS" --input "$DS/syms.txt"
$SUBMIT ../build/hw/ob.xclbin ../build/host --input "$OPS" --input "$DS/syms.txt" -- design.xclbin "$REPS"
R=$(ls -td fpga-results-* | head -1)
mv "$R" "$(basename "$DS")-${R#fpga-results-}"
cat "$(basename "$DS")-${R#fpga-results-}"/meta/status "$(basename "$DS")-${R#fpga-results-}"/out/metrics.txt 2>/dev/null || true
