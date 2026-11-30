#!/bin/bash
# card_run.sh <dataset dir> [reps]: run build/hw/ob.xclbin + build/host on the U50 through the
# course gate (fpga-submit). Results land in hls/card/<dataset>-<time>/ (meta/, out/metrics.txt).
set -euo pipefail
cd "$(dirname "$0")"
DS=$(cd "$1" && pwd); REPS=${2:-5}
SUBMIT=~/fpga-client/fpga-client/fpga-submit
mkdir -p card && cd card
$SUBMIT --check ../build/hw/ob.xclbin ../build/host --input "$DS/ops.bin" --input "$DS/syms.txt"
$SUBMIT ../build/hw/ob.xclbin ../build/host --input "$DS/ops.bin" --input "$DS/syms.txt" -- design.xclbin "$REPS"
R=$(ls -td fpga-results-* | head -1)
mv "$R" "$(basename "$DS")-${R#fpga-results-}"
cat "$(basename "$DS")-${R#fpga-results-}"/meta/status "$(basename "$DS")-${R#fpga-results-}"/out/metrics.txt 2>/dev/null || true
