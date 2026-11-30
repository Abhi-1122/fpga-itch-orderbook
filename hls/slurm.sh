#!/usr/bin/env bash
# slurm.sh <make target>: run a make target on an RCE compute node (never the login node).
#   ./slurm.sh csynth csim cosim   (targets run in order, in one job)
# Log: build/logs/<target>-<jobid>.log
set -euo pipefail
cd "$(dirname "$0")"
T="${*:?usage: ./slurm.sh <make target>...}"
case "$T" in *hw*) TIME=04:00:00 ;; *) TIME=01:00:00 ;; esac
mkdir -p build/logs
sbatch --job-name="ob-${T// /-}" -A cs2401 --partition=debug -x node04,node05 --nodes=1 --ntasks=1 \
       --cpus-per-task=8 --mem=32G --time="$TIME" --output="build/logs/${T// /-}-%j.log" --wrap="make $T"
