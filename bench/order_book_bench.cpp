// Benchmarks for exchange::book::OrderBook::process().
//
// Every scenario (see support/scenarios.hpp) is registered twice:
//
//   .../latency     Each process() call is timed on its own with a fenced RDTSC pair. Reports the
//                   distribution (p50 ... p99.99, max) as counters. The mean includes the timer's own
//                   cost; compare against Baseline/TimerOverhead, which times an empty region.
//   .../throughput  Consecutive process() calls are timed as one block, with the trade queues drained
//                   between blocks (untimed). No per-call timer cost, so `ns_per_order` here is the
//                   cleaner average. No distribution.
//
// Both use manual timing: only process() calls are inside the timed region. Building the book and the
// prefill stream happen every iteration but are not timed.
//
// Columns:
//   Time          manual time per iteration (one pass over the measured stream); prefer ns_per_order
//   ns_per_order  mean time of one process() call
//   p50_ns ...    latency percentiles of one process() call (latency mode only)
//   orders        orders in the measured stream; trades = fills those orders produce
//
#include <benchmark/benchmark.h>

#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "support/book_harness.hpp"
#include "support/latency_histogram.hpp"
#include "support/scenarios.hpp"
#include "support/tsc_clock.hpp"

using namespace exchange::bench;

namespace
{
    double g_tscPerNs = 0.0;

    double cyclesToNs(double cycles) { return cycles / g_tscPerNs; }

    void reportHistogram(benchmark::State &state, const LatencyHistogram &h)
    {
        auto ns = [&](std::uint64_t cycles) { return cyclesToNs(static_cast<double>(cycles)); };
        state.counters["p50_ns"] = ns(h.quantile(0.50));
        state.counters["p90_ns"] = ns(h.quantile(0.90));
        state.counters["p99_ns"] = ns(h.quantile(0.99));
        state.counters["p99.9_ns"] = ns(h.quantile(0.999));
        state.counters["p99.99_ns"] = ns(h.quantile(0.9999));
        state.counters["max_ns"] = ns(h.max());
    }

    void reportCommon(benchmark::State &state, const Scenario &sc, std::uint64_t totalCycles)
    {
        const auto orders = static_cast<double>(state.iterations()) * static_cast<double>(sc.measured.size());
        state.SetItemsProcessed(static_cast<std::int64_t>(orders));
        state.counters["ns_per_order"] = cyclesToNs(static_cast<double>(totalCycles)) / orders;
        state.counters["orders"] = static_cast<double>(sc.measured.size());
        state.counters["trades"] = static_cast<double>(sc.measuredTrades);
        state.counters["peak_resting"] = static_cast<double>(sc.peakResting);
    }

    void prepare(BookHarness &h, const Scenario &sc)
    {
        h.reset();
        for (const Order &o : sc.prefill)
        {
            h->process(o);
            h.drain();
        }
    }

    void runLatency(benchmark::State &state, const Scenario &sc)
    {
        if (!sc.error.empty())
        {
            state.SkipWithError(sc.error);
            return;
        }
        BookHarness h;
        LatencyHistogram hist;
        std::uint64_t total = 0;
        for (auto _ : state)
        {
            prepare(h, sc);
            std::uint64_t iteration = 0;
            for (const Order &o : sc.measured)
            {
                const auto t0 = tscStart();
                h->process(o);
                const auto t1 = tscStop();
                hist.record(t1 - t0);
                iteration += t1 - t0;
                h.drain();
            }
            total += iteration;
            state.SetIterationTime(cyclesToNs(static_cast<double>(iteration)) * 1e-9);
        }
        reportCommon(state, sc, total);
        reportHistogram(state, hist);
    }

    void runThroughput(benchmark::State &state, const Scenario &sc)
    {
        if (!sc.error.empty())
        {
            state.SkipWithError(sc.error);
            return;
        }
        BookHarness h;
        std::uint64_t total = 0;
        for (auto _ : state)
        {
            prepare(h, sc);
            std::uint64_t iteration = 0;
            std::size_t begin = 0;
            for (const std::size_t end : sc.chunkEnds)
            {
                const auto t0 = tscStart();
                for (std::size_t i = begin; i < end; ++i)
                {
                    h->process(sc.measured[i]);
                }
                const auto t1 = tscStop();
                iteration += t1 - t0;
                h.drain();
                begin = end;
            }
            total += iteration;
            state.SetIterationTime(cyclesToNs(static_cast<double>(iteration)) * 1e-9);
        }
        reportCommon(state, sc, total);
    }

    // ---- Baselines: what the measurement itself costs -------------------------------------------------

    constexpr std::size_t BASELINE_SAMPLES = 1024;

    // An empty timed region: the floor under every latency-mode number.
    void timerOverhead(benchmark::State &state)
    {
        LatencyHistogram hist;
        std::uint64_t total = 0;
        for (auto _ : state)
        {
            std::uint64_t iteration = 0;
            for (std::size_t i = 0; i < BASELINE_SAMPLES; ++i)
            {
                const auto t0 = tscStart();
                const auto t1 = tscStop();
                hist.record(t1 - t0);
                iteration += t1 - t0;
            }
            total += iteration;
            state.SetIterationTime(cyclesToNs(static_cast<double>(iteration)) * 1e-9);
        }
        state.counters["ns_per_order"] =
            cyclesToNs(static_cast<double>(total)) / static_cast<double>(state.iterations() * BASELINE_SAMPLES);
        reportHistogram(state, hist);
    }

    std::vector<std::shared_ptr<Scenario>> buildScenarios()
    {
        std::vector<Scenario> all;
        for (std::size_t levels : {std::size_t{1}, std::size_t{16}, std::size_t{256}})
        {
            all.push_back(addToExistingLevel(levels));
        }
        for (std::size_t levels : {std::size_t{1}, std::size_t{64}, std::size_t{512}})
        {
            all.push_back(addNewLevel(levels));
        }
        for (std::size_t levels : {std::size_t{1}, std::size_t{32}, ORDER_BUDGET})
        {
            all.push_back(cancelResting(levels));
        }
        all.push_back(cancelUnknown());
        for (std::size_t levels : {std::size_t{1}, std::size_t{32}, ORDER_BUDGET})
        {
            all.push_back(fillOneOrder(levels));
        }
        all.push_back(partialFill());
        for (std::size_t depth : {std::size_t{1}, std::size_t{4}, std::size_t{16}, std::size_t{64}, std::size_t{256}})
        {
            all.push_back(sweep(depth));
        }
        for (std::uint64_t seed : {std::uint64_t{42}, std::uint64_t{7}})
        {
            all.push_back(mixed(seed));
        }

        std::vector<std::shared_ptr<Scenario>> out;
        for (Scenario &sc : all)
        {
            finalize(sc);
            out.push_back(std::make_shared<Scenario>(std::move(sc)));
        }
        return out;
    }
}

int main(int argc, char **argv)
{
    benchmark::Initialize(&argc, argv);
    if (benchmark::ReportUnrecognizedArguments(argc, argv))
    {
        return 1;
    }

    if (!hasInvariantTsc())
    {
        std::cerr << "warning: CPU does not report an invariant TSC; cycle counts may not convert to time\n";
    }
    g_tscPerNs = calibrateTscPerNs();
    benchmark::AddCustomContext("tsc_ghz", std::to_string(g_tscPerNs));
    benchmark::AddCustomContext("invariant_tsc", hasInvariantTsc() ? "yes" : "no");
    benchmark::AddCustomContext("MAX_RESTING_ORDERS", std::to_string(MAX_RESTING_ORDERS));
    benchmark::AddCustomContext("MAX_LEVELS", std::to_string(MAX_LEVELS));
    benchmark::AddCustomContext("EVENT_BUFFER_SIZE", std::to_string(EVENT_BUFFER_SIZE));

    benchmark::RegisterBenchmark("Baseline/TimerOverhead", timerOverhead)->UseManualTime();

    for (const auto &sc : buildScenarios())
    {
        if (!sc->error.empty())
        {
            std::cerr << "scenario " << sc->name << " is invalid and will be skipped: " << sc->error << '\n';
        }
        benchmark::RegisterBenchmark("OrderBook/" + sc->name + "/latency",
                                     [sc](benchmark::State &s) { runLatency(s, *sc); })
            ->UseManualTime()
            ->Unit(benchmark::kMicrosecond);
        benchmark::RegisterBenchmark("OrderBook/" + sc->name + "/throughput",
                                     [sc](benchmark::State &s) { runThroughput(s, *sc); })
            ->UseManualTime()
            ->Unit(benchmark::kMicrosecond);
    }

    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
    return 0;
}
