#!/usr/bin/env python3
"""Summarise a multi_symbol_bench JSON result as speed-factor tables.

usage: summarize_multi_symbol.py result.json [--metric p50|p90|p99|p99.9|p99.99|max|mean]...

One row per scenario, one column per engine variant. A cell is the speed factor of that variant over the
std-library reference book at that percentile (>1: the engine is faster than the reference). With
repetitions the median across repetitions is used. Absolute reference latencies are shown beside it, because a
ratio of two tiny numbers means little.
"""
import argparse
import json
import sys

VARIANTS = [("sh_arr", "shared+array"), ("sh_map", "shared+umap"), ("pb_arr", "perbook+array"), ("pb_map", "perbook+umap")]


def load(path):
    with open(path) as f:
        data = json.load(f)
    ctx = data.get("context", {})
    rows = {}
    for b in data["benchmarks"]:
        if b.get("error_occurred"):
            print(f"!! {b['name']}: {b.get('error_message')}", file=sys.stderr)
            continue
        agg = b.get("aggregate_name")
        if agg is not None and agg != "median":
            continue
        name = b["name"].split("/iterations:")[0].removeprefix("MultiSymbol/")
        rows[name] = b
    return ctx, rows


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("result")
    ap.add_argument("--metric", action="append", default=None)
    args = ap.parse_args()
    metrics = args.metric or ["p50", "p99", "p99.9", "p99.99", "mean"]

    ctx, rows = load(args.result)
    noise = ctx.get("noise_stalls_gt_10us_per_s")
    if noise is not None:
        print(f"noise floor: {float(noise):.0f} stalls >10us per second on the pinned core "
              f"(p99.99 and max cannot beat this)\n")

    for metric in metrics:
        print(f"speed factor at {metric}  (reference / engine, higher is better; reference absolute ns in the last column)")
        print(f"{'scenario':40s}" + "".join(f"{label:>15s}" for _, label in VARIANTS) + f"{'ref ns':>10s}")
        for name in sorted(rows, key=lambda n: (rows[n]["symbols"], n)):
            b = rows[name]
            cells = "".join(f"{b.get(f'x_{v}_{metric}', float('nan')):15.2f}" for v, _ in VARIANTS)
            print(f"{name:40s}{cells}{b.get(f'ref_{metric}', float('nan')):10.0f}")
        print()


if __name__ == "__main__":
    main()
