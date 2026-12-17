// Replays a pre-generated order flow (workload/order_flow.hpp) through OrderBook::process().
// The argument is N*, the target number of resting orders per symbol.
//
// sec_per_msg is the mean time per measured message (printed as, e.g., 126ns).

#include <benchmark/benchmark.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <memory>

#include "book/order_book.hpp"
#include "utils/slab_allocator.hpp"
#include "workload/order_flow.hpp"

namespace
{
    using namespace exchange;

    constexpr std::size_t MEASURED_MESSAGES = 1'000'000;

    struct Exchange
    {
        std::array<book::OrderBook, core::NUM_SYMBOLS> books;
        utils::SlabAllocator<book::AlignedRestingOrder, core::MAX_RESTING_ORDERS> allocator;
        std::size_t fills{0};
        std::uint64_t filledQuantity{0};

        void replay(const std::vector<core::Order> &messages) noexcept
        {
            for (const core::Order &o : messages)
            {
                books[o.symbolId].process(
                    o, allocator,
                    [this](core::ClientId, core::ClientId, core::Price, core::Quantity quantity)
                    {
                        ++fills;
                        filledQuantity += quantity;
                    });
            }
        }
    };

    // The book does not handle pool exhaustion, so refuse to run a flow that might not fit.
    // Both kinds of map node round up to a 64 byte buddy block; the hash map also needs
    // room for its bucket arrays, hence the factor of 2.
    bool fits(const bench::FlowStats &stats)
    {
        const std::size_t levelNodes = std::bit_ceil(24 * core::MAX_LEVELS) / 64;
        const std::size_t orderNodes = std::bit_ceil(24 * core::MAX_RESTING_ORDERS) / 64 / 2;

        return stats.maxLevelsPerSide < levelNodes &&
               stats.maxDepth < orderNodes &&
               stats.maxDepth * core::NUM_SYMBOLS < core::MAX_RESTING_ORDERS;
    }

    void BM_OrderFlow(benchmark::State &state)
    {
        bench::FlowConfig config;
        config.targetDepth = static_cast<std::size_t>(state.range(0));

        // Depth relaxes over about N* messages per symbol, and the rarest symbol gets 1 in 10
        const std::size_t warmup = std::max<std::size_t>(100 * config.targetDepth, 100'000);
        const bench::Flow flow = bench::generateFlow(config, warmup, MEASURED_MESSAGES);
        const bench::FlowStats &stats = flow.stats;

        if (!fits(stats))
        {
            state.SkipWithError("Book capacity too small: raise EXCHANGE_MAX_LEVELS / EXCHANGE_MAX_RESTING_ORDERS");
            return;
        }

        for (auto _ : state)
        {
            auto ex = std::make_unique<Exchange>();
            ex->replay(flow.warmup);
            ex->fills = 0;
            ex->filledQuantity = 0;

            const auto start = std::chrono::steady_clock::now();
            ex->replay(flow.measured);
            benchmark::ClobberMemory();
            const auto end = std::chrono::steady_clock::now();

            state.SetIterationTime(std::chrono::duration<double>(end - start).count());

            // The book must trade exactly as the generator's reference book did
            if (ex->fills != stats.fills || ex->filledQuantity != stats.filledQuantity)
            {
                state.SkipWithError("OrderBook fills differ from the reference book");
                break;
            }
        }

        const auto messages = static_cast<double>(MEASURED_MESSAGES);
        state.counters["sec_per_msg"] = benchmark::Counter(
            messages,
            benchmark::Counter::kIsIterationInvariantRate | benchmark::Counter::kInvert);
    }
}

BENCHMARK(BM_OrderFlow)->Arg(100)->Arg(1000)->Arg(10000)->UseManualTime()->Unit(benchmark::kMillisecond);
