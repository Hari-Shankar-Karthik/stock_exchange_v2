#!/usr/bin/env bash
# Build the order book benchmark (Release) and run it pinned to one CPU, saving JSON results.
#
# usage: bench/run.sh [label] [cpu] [extra benchmark flags...]
#   label  prefix for the result file (default: baseline), e.g. "after-slab-change"
#   cpu    the CPU to pin to (default: 2). Pick one that is isolated (see below) and whose SMT sibling is idle.
#   extra  passed straight to the benchmark, e.g. --benchmark_filter='Mixed|Sweep'
#
# Results: build/bench/results/<label>_<timestamp>.json
# Compare two runs (needs python3 with numpy + scipy):
#   build/bench/_deps/googlebenchmark-src/tools/compare.py benchmarks old.json new.json
#
# This script only *reads* system settings and warns. It never changes them. On the benchmark machine,
# for numbers you can trust (all need root, all are reversible; undo by rebooting / setting them back):
#
#   1. Fixed frequency, no turbo: otherwise the clock wanders with temperature and load.
#        sudo cpupower frequency-set -g performance
#        echo 1 | sudo tee /sys/devices/system/cpu/intel_pstate/no_turbo     # Intel (intel_pstate)
#        echo 0 | sudo tee /sys/devices/system/cpu/cpufreq/boost              # AMD / acpi-cpufreq
#   2. Isolate the benchmark CPU from the scheduler, timer ticks and RCU callbacks (kernel cmdline, reboot):
#        isolcpus=2 nohz_full=2 rcu_nocbs=2
#      and keep its SMT sibling idle too (find it with `lscpu -e` or
#      /sys/devices/system/cpu/cpu2/topology/thread_siblings_list), or turn SMT off:
#        echo off | sudo tee /sys/devices/system/cpu/smt/control
#   3. Move interrupts off it:  echo <mask-without-cpu-2> | sudo tee /proc/irq/default_smp_affinity
#      (and per-IRQ /proc/irq/*/smp_affinity), or stop irqbalance and set them once.
#   4. Disable ASLR for the run only (no root needed):  setarch "$(uname -m)" -R <command>
#      This script does that automatically when setarch is available.
#
# Also see https://github.com/google/benchmark/blob/main/docs/reducing_variance.md
set -euo pipefail

label="${1:-baseline}"
cpu="${2:-2}"
shift $(( $# > 2 ? 2 : $# ))

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build="$root/build/bench"
out="$build/results"

warn() { echo "warning: $*" >&2; }

# ---- read-only environment checks --------------------------------------------------------------------
gov_file="/sys/devices/system/cpu/cpu${cpu}/cpufreq/scaling_governor"
if [[ -r "$gov_file" ]] && [[ "$(cat "$gov_file")" != "performance" ]]; then
    warn "cpu${cpu} governor is '$(cat "$gov_file")', not 'performance'"
fi
if [[ -r /sys/devices/system/cpu/intel_pstate/no_turbo ]] && [[ "$(cat /sys/devices/system/cpu/intel_pstate/no_turbo)" == "0" ]]; then
    warn "turbo boost is on (intel_pstate/no_turbo = 0)"
fi
if [[ -r /sys/devices/system/cpu/cpufreq/boost ]] && [[ "$(cat /sys/devices/system/cpu/cpufreq/boost)" == "1" ]]; then
    warn "frequency boost is on (cpufreq/boost = 1)"
fi
if [[ -r /sys/devices/system/cpu/isolated ]] && ! grep -qw "$cpu" <(tr ',' '\n' < /sys/devices/system/cpu/isolated | \
        awk -F- '{ if (NF == 2) for (i = $1; i <= $2; i++) print i; else if ($1 != "") print $1 }'); then
    warn "cpu${cpu} is not in isolcpus ($(cat /sys/devices/system/cpu/isolated))"
fi
siblings="/sys/devices/system/cpu/cpu${cpu}/topology/thread_siblings_list"
if [[ -r "$siblings" ]] && [[ "$(cat "$siblings")" != "$cpu" ]]; then
    warn "cpu${cpu} shares a physical core with CPUs $(cat "$siblings"); keep the sibling idle"
fi

# ---- build -------------------------------------------------------------------------------------------
generator=()
command -v ninja > /dev/null && generator=(-G Ninja)
cmake -S "$root" -B "$build" "${generator[@]}" -DCMAKE_BUILD_TYPE=Release \
    -DEXCHANGE_BUILD_BENCH=ON -DEXCHANGE_BUILD_TESTS=OFF
cmake --build "$build" --target order_book_bench
mkdir -p "$out"

# ---- run ---------------------------------------------------------------------------------------------
norandom=()
command -v setarch > /dev/null && norandom=(setarch "$(uname -m)" -R)

result="$out/${label}_$(date +%Y%m%d-%H%M%S).json"
echo "=== order_book_bench on cpu ${cpu} -> ${result}"
"${norandom[@]}" taskset -c "$cpu" "$build/bench/order_book_bench" \
    --benchmark_repetitions=10 \
    --benchmark_enable_random_interleaving=true \
    --benchmark_min_warmup_time=0.2 \
    --benchmark_min_time=0.5s \
    --benchmark_report_aggregates_only=true \
    --benchmark_out="$result" \
    --benchmark_out_format=json \
    "$@"
echo "results in $result"
