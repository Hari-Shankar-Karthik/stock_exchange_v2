// Multi-symbol benchmark: the real engine's books against a simple standard-library reference book.
//
// One Google Benchmark per scenario (symbols x skew x working set, see support/multi_symbol_scenarios.hpp).
// Each invocation runs, on the same pre-generated stream and the same core:
//
//   ref      ReferenceBook per symbol        std::vector of ticks + std::list levels + std::unordered_map
//   sh_arr   engine, shared allocator,     books in an array indexed by symbol
//   sh_map   engine, shared allocator,     books in an unordered_map                (what MatchingEngine does today)
//   pb_arr   engine, allocator per symbol, books in an array
//   pb_map   engine, allocator per symbol, books in an unordered_map
//
// Every variant: fresh state -> warmup (untimed: ramp up, then churn so free lists are scrambled) -> measured
// orders, each timed alone with a fenced RDTSC pair. The timer's own cost (median of empty pairs) is
// subtracted. Trade queues are drained and every fill is compared with the reference's after each order,
// outside the timed region, so a variant that computes the wrong answer fails the benchmark instead of
// getting a number.
//
// Counters (ns): <variant>_{p50,p90,p99,p99.9,p99.99,max,mean} for every variant, and
//                x_<variant>_{...} = ref / variant, the speed factor at that percentile (>1: the engine is faster).
// Percentile ratios compare two distributions; they are not per-order ratios.
//
// The order of the variants rotates between invocations so that none systematically runs last.
// Do not use --benchmark_enable_random_interleaving: the scenario is regenerated whenever it changes.
//
// Capacity: built with a larger MAX_RESTING_ORDERS / MAX_LEVELS than the defaults (see bench/CMakeLists.txt),
// because at 1024 orders everything fits in L2 and no layout can be told apart from another.
#include <benchmark/benchmark.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "helper/types.hpp"
#include "support/engine_books.hpp"
#include "support/latency_histogram.hpp"
#include "support/multi_symbol_scenarios.hpp"
#include "support/reference_book.hpp"
#include "support/shadow_book.hpp"
#include "support/tsc_clock.hpp"

using namespace exchange::bench;
using namespace exchange::bench::multi;
using exchange::core::ExecutionId;
using exchange::core::TradeEvent;
using exchange::helper::TradeQueue;

namespace
{
    double g_tscPerNs = 0.0;
    std::uint64_t g_timerOverheadCycles = 0;

    double cyclesToNs(double cycles) { return cycles / g_tscPerNs; }

    // ---- what the engine does with a trade: assign an execution id, publish to both queues ------------

    class TradeSink
    {
    public:
        TradeSink(TradeQueue &trades, TradeQueue &marketData) noexcept : trades_(trades), marketData_(marketData) {}

        void operator()(ClientId buyer, ClientId seller, Price price, Quantity quantity) noexcept
        {
            const TradeEvent e{++lastExec_, buyer, seller, price, quantity};
            trades_.push(e);
            marketData_.push(e);
        }

    private:
        TradeQueue &trades_;
        TradeQueue &marketData_;
        ExecutionId lastExec_ = 0;
    };

    // Compares the published fills with the oracle's, in order. Called outside the timed region.
    class FillChecker
    {
    public:
        FillChecker(const std::vector<Fill> &expected, TradeQueue &trades, TradeQueue &marketData) noexcept
            : expected_(expected), trades_(trades), marketData_(marketData)
        {
        }

        void poll() noexcept
        {
            TradeEvent e;
            while (trades_.pop(e))
            {
                const bool ok = index_ < expected_.size() && e.execId == index_ + 1 &&
                                expected_[index_] == Fill{e.buyerId, e.sellerId, e.price, e.quantity};
                if (!ok && firstBad_ == NONE)
                {
                    firstBad_ = index_;
                }
                ++index_;
            }
            while (marketData_.pop(e))
            {
            }
        }

        // Empty when every expected fill was produced, exactly once, in order.
        std::string verdict() const
        {
            if (firstBad_ != NONE)
            {
                return "fill #" + std::to_string(firstBad_) + " differs from the reference";
            }
            if (index_ != expected_.size())
            {
                return "produced " + std::to_string(index_) + " fills, the reference " + std::to_string(expected_.size());
            }
            return {};
        }

    private:
        static constexpr std::size_t NONE = ~std::size_t{0};
        const std::vector<Fill> &expected_;
        TradeQueue &trades_;
        TradeQueue &marketData_;
        std::size_t index_ = 0;
        std::size_t firstBad_ = NONE;
    };

    struct Metrics
    {
        double p50, p90, p99, p999, p9999, max, mean; // ns
    };

    struct RunResult
    {
        Metrics metrics{};
        std::string error;
    };

    // Warm up (untimed), then time every measured order alone. The impl must be fresh.
    template <typename Impl>
    RunResult runVariant(Impl &impl, const Scenario &sc)
    {
        auto trades = std::make_unique<TradeQueue>();
        auto marketData = std::make_unique<TradeQueue>();
        auto hist = std::make_unique<LatencyHistogram>();
        TradeSink sink(*trades, *marketData);
        FillChecker checker(sc.expected, *trades, *marketData);

        for (const Order &o : sc.warmup)
        {
            impl.process(o, sink);
            checker.poll();
        }

        std::uint64_t total = 0;
        for (const Order &o : sc.measured)
        {
            const auto t0 = tscStart();
            impl.process(o, sink);
            const auto t1 = tscStop();
            const std::uint64_t raw = t1 - t0;
            const std::uint64_t cycles = raw > g_timerOverheadCycles ? raw - g_timerOverheadCycles : 0;
            hist->record(cycles);
            total += cycles;
            checker.poll();
        }

        RunResult r;
        r.error = checker.verdict();
        auto ns = [&](std::uint64_t cycles) { return cyclesToNs(static_cast<double>(cycles)); };
        r.metrics = Metrics{ns(hist->quantile(0.50)),   ns(hist->quantile(0.90)),  ns(hist->quantile(0.99)),
                            ns(hist->quantile(0.999)),  ns(hist->quantile(0.9999)), ns(hist->max()),
                            cyclesToNs(static_cast<double>(total)) / static_cast<double>(sc.measured.size())};
        return r;
    }

    // ---- scenario cache: only the most recent scenario is kept (they are tens of MB each) ---------------

    std::string g_cachedKey;
    std::shared_ptr<Scenario> g_cached;

    std::shared_ptr<Scenario> scenarioFor(const Spec &spec)
    {
        const std::string key = spec.name();
        if (g_cachedKey != key)
        {
            g_cached.reset();
            g_cached = std::make_shared<Scenario>(buildScenario(spec));
            g_cachedKey = key;
        }
        return g_cached;
    }

    // ---- the benchmark ----------------------------------------------------------------------------------

    struct Variant
    {
        const char *prefix;
        std::function<RunResult(const Scenario &)> run;
    };

    template <typename Impl, typename... Args>
    std::function<RunResult(const Scenario &)> engineVariant()
    {
        return [](const Scenario &sc)
        {
            auto impl = std::make_unique<Impl>(sc.symbols);
            return runVariant(*impl, sc);
        };
    }

    struct ReferenceUnderTest
    {
        explicit ReferenceUnderTest(std::size_t symbols) : exchange(symbols, BASE, TICKS) {}

        template <typename Handler>
        void process(const Order &o, Handler &handler)
        {
            exchange.process(o, handler);
        }

        ReferenceExchange exchange;
    };

    void report(benchmark::State &state, const std::string &name, const Metrics &m)
    {
        state.counters[name + "_p50"] = m.p50;
        state.counters[name + "_p90"] = m.p90;
        state.counters[name + "_p99"] = m.p99;
        state.counters[name + "_p99.9"] = m.p999;
        state.counters[name + "_p99.99"] = m.p9999;
        state.counters[name + "_max"] = m.max;
        state.counters[name + "_mean"] = m.mean;
    }

    void reportRatio(benchmark::State &state, const std::string &name, const Metrics &ref, const Metrics &m)
    {
        auto ratio = [](double a, double b) { return b > 0 ? a / b : 0.0; };
        state.counters["x_" + name + "_p50"] = ratio(ref.p50, m.p50);
        state.counters["x_" + name + "_p90"] = ratio(ref.p90, m.p90);
        state.counters["x_" + name + "_p99"] = ratio(ref.p99, m.p99);
        state.counters["x_" + name + "_p99.9"] = ratio(ref.p999, m.p999);
        state.counters["x_" + name + "_p99.99"] = ratio(ref.p9999, m.p9999);
        state.counters["x_" + name + "_max"] = ratio(ref.max, m.max);
        state.counters["x_" + name + "_mean"] = ratio(ref.mean, m.mean);
    }

    void runScenario(benchmark::State &state, const Spec &spec, const std::shared_ptr<std::size_t> &calls)
    {
        const auto sc = scenarioFor(spec);
        if (!sc->error.empty())
        {
            state.SkipWithError(sc->error);
            return;
        }

        using SharedArray = EngineUnderTest<Layout::Shared, Dispatch::Array>;
        using SharedMap = EngineUnderTest<Layout::Shared, Dispatch::UnorderedMap>;
        using PerBookArray = EngineUnderTest<Layout::PerBook, Dispatch::Array>;
        using PerBookMap = EngineUnderTest<Layout::PerBook, Dispatch::UnorderedMap>;

        std::vector<Variant> variants;
        variants.push_back({"ref", engineVariant<ReferenceUnderTest>()});
        variants.push_back({"sh_arr", engineVariant<SharedArray>()});
        variants.push_back({"sh_map", engineVariant<SharedMap>()});
        variants.push_back({"pb_arr", engineVariant<PerBookArray>()});
        variants.push_back({"pb_map", engineVariant<PerBookMap>()});

        for (auto _ : state)
        {
            std::vector<std::pair<std::string, RunResult>> results(variants.size());
            const std::size_t rotate = (*calls)++ % variants.size();
            for (std::size_t k = 0; k < variants.size(); ++k)
            {
                const std::size_t i = (k + rotate) % variants.size();
                results[i] = {variants[i].prefix, variants[i].run(*sc)};
            }

            for (const auto &[name, r] : results)
            {
                if (!r.error.empty())
                {
                    state.SkipWithError(name + ": " + r.error);
                    return;
                }
            }

            const Metrics &ref = results[0].second.metrics;
            for (const auto &[name, r] : results)
            {
                report(state, name, r.metrics);
                if (name != "ref")
                {
                    reportRatio(state, name, ref, r.metrics);
                }
            }
            // The "Time" column shows the currently deployed configuration (shared allocator, unordered_map).
            state.SetIterationTime(results[2].second.metrics.mean * 1e-9 * static_cast<double>(sc->measured.size()));
        }

        state.counters["symbols"] = static_cast<double>(sc->symbols);
        state.counters["orders"] = static_cast<double>(sc->measured.size());
        state.counters["trades"] = static_cast<double>(sc->measuredTrades);
        state.counters["peak_resting"] = static_cast<double>(sc->peakResting);
        state.counters["peak_levels"] = static_cast<double>(sc->peakLevels);
    }

    // ---- start-up checks --------------------------------------------------------------------------------

    std::uint64_t measureTimerOverhead()
    {
        std::vector<std::uint64_t> samples(200'000);
        for (auto &s : samples)
        {
            const auto t0 = tscStart();
            const auto t1 = tscStop();
            s = t1 - t0;
        }
        std::nth_element(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(samples.size() / 2), samples.end());
        return samples[samples.size() / 2];
    }

    // How often does an *empty* timed region take more than 10 us on this core? Interrupts, timer ticks and
    // scheduler activity do that regardless of the code under test; the p99.99 and max columns cannot be
    // better than this noise floor. Recorded in the output's context so a result can be read in its light.
    double measureNoiseStallsPerSecond()
    {
        const auto window = static_cast<std::uint64_t>(0.5e9 * g_tscPerNs);
        const auto threshold = static_cast<std::uint64_t>(10'000.0 * g_tscPerNs);
        const std::uint64_t begin = tscStart();
        std::uint64_t stalls = 0;
        std::uint64_t now = begin;
        while (now - begin < window)
        {
            const auto t0 = tscStart();
            const auto t1 = tscStop();
            if (t1 - t0 > threshold)
            {
                ++stalls;
            }
            now = t1;
        }
        return static_cast<double>(stalls) / (static_cast<double>(now - begin) / (g_tscPerNs * 1e9));
    }

    // The reference is only an oracle if it is itself right. Check it against ShadowBook, the independently
    // written model from the single-book benchmark, on a stream that exercises every order type.
    bool referenceAgreesWithShadowBook()
    {
        Spec spec{1, Skew::Uniform, WorkingSet{"selfcheck", 512}};
        spec.measuredOrders = 50'000;
        const Scenario sc = buildScenario(spec);

        ShadowBook shadow;
        std::vector<ShadowTrade> trades;
        for (const Order &o : sc.warmup)
        {
            shadow.process(o, trades);
        }
        for (const Order &o : sc.measured)
        {
            shadow.process(o, trades);
        }
        if (trades.size() != sc.expected.size())
        {
            std::fprintf(stderr, "self-check: ShadowBook produced %zu trades, ReferenceBook %zu\n", trades.size(), sc.expected.size());
            return false;
        }
        for (std::size_t i = 0; i < trades.size(); ++i)
        {
            const Fill f{trades[i].buyerId, trades[i].sellerId, trades[i].price, trades[i].quantity};
            if (!(f == sc.expected[i]))
            {
                std::fprintf(stderr, "self-check: trade #%zu differs between ShadowBook and ReferenceBook\n", i);
                return false;
            }
        }
        std::fprintf(stderr, "self-check: ReferenceBook and ShadowBook agree on %zu trades over %zu orders\n", trades.size(),
                     sc.warmup.size() + sc.measured.size());
        return true;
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
    g_timerOverheadCycles = measureTimerOverhead();
    benchmark::AddCustomContext("tsc_ghz", std::to_string(g_tscPerNs));
    benchmark::AddCustomContext("timer_overhead_cycles", std::to_string(g_timerOverheadCycles));
    benchmark::AddCustomContext("noise_stalls_gt_10us_per_s", std::to_string(measureNoiseStallsPerSecond()));
    benchmark::AddCustomContext("MAX_RESTING_ORDERS", std::to_string(exchange::core::MAX_RESTING_ORDERS));
    benchmark::AddCustomContext("MAX_LEVELS", std::to_string(exchange::core::MAX_LEVELS));

    if (!referenceAgreesWithShadowBook())
    {
        return 1;
    }

    std::vector<Spec> specs;
    for (const std::size_t symbols : {std::size_t{1}, std::size_t{4}, std::size_t{16}, std::size_t{64}})
    {
        std::vector<Skew> skews{Skew::Uniform};
        if (symbols >= 4)
        {
            skews.push_back(Skew::Zipf);
        }
        if (symbols >= 16)
        {
            skews.push_back(Skew::Hot);
        }
        for (const Skew skew : skews)
        {
            for (const WorkingSet &ws : WORKING_SETS)
            {
                specs.push_back(Spec{symbols, skew, ws});
                if (skew == Skew::Hot)
                {
                    Spec bursty{symbols, skew, ws};
                    bursty.bursts = true;
                    specs.push_back(bursty);
                }
            }
        }
    }

    for (const Spec &spec : specs)
    {
        auto calls = std::make_shared<std::size_t>(0);
        benchmark::RegisterBenchmark("MultiSymbol/" + spec.name(),
                                     [spec, calls](benchmark::State &s) { runScenario(s, spec, calls); })
            ->UseManualTime()
            ->Iterations(1)
            ->Unit(benchmark::kMillisecond);
    }

    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
    return 0;
}
