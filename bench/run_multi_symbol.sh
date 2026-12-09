#!/usr/bin/env bash
# Build and run the multi-symbol benchmark pinned to one CPU, saving JSON; then print the summary table.
#
# usage: bench/run_multi_symbol.sh [label] [cpu] [extra benchmark flags...]
#   label  prefix for the result file (default: multi)
#   cpu    CPU to pin to (default: 2)
#   extra  e.g. --benchmark_filter='sym:16/skew:hot4' or --benchmark_repetitions=10
#
# Notes:
#   * A scenario holds its books in memory: up to ~3 GB at 64 symbols with the per-symbol allocator layout.
#   * Don't pass --benchmark_enable_random_interleaving: scenarios are regenerated whenever they change.
#   * p99.99 and max are only as good as the machine's noise floor (see "noise_stalls_gt_10us_per_s" in the
#     JSON context). For a clean tail, isolate the CPU as described at the top of bench/run.sh.
set -euo pipefail

label="${1:-multi}"
cpu="${2:-2}"
shift $(( $# > 2 ? 2 : $# ))

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build="$root/build/bench"
out="$build/results"

generator=()
command -v ninja > /dev/null && generator=(-G Ninja)
cmake -S "$root" -B "$build" "${generator[@]}" -DCMAKE_BUILD_TYPE=Release \
    -DEXCHANGE_BUILD_BENCH=ON -DEXCHANGE_BUILD_TESTS=OFF > /dev/null
cmake --build "$build" --target multi_symbol_bench
mkdir -p "$out"

norandom=()
command -v setarch > /dev/null && norandom=(setarch "$(uname -m)" -R)

result="$out/${label}_$(date +%Y%m%d-%H%M%S).json"
echo "=== multi_symbol_bench on cpu ${cpu} -> ${result}"
"${norandom[@]}" taskset -c "$cpu" "$build/bench/multi_symbol_bench" \
    --benchmark_repetitions=5 \
    --benchmark_report_aggregates_only=true \
    --benchmark_out="$result" \
    --benchmark_out_format=json \
    "$@" > /dev/null
python3 "$root/bench/summarize_multi_symbol.py" "$result"
