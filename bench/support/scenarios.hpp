#pragma once

// Workloads for OrderBook::process().
//
// A Scenario is two order streams:
//   prefill  : processed untimed at the start of every benchmark iteration, to put the book in a known shape
//   measured : the orders whose process() calls are timed
// Every iteration starts from a fresh, empty book, so each iteration sees exactly the same work.
//
// Capacity: the book's slabs hold MAX_RESTING_ORDERS resting orders and MAX_LEVELS price levels per side
// (both 1024 as of 7819215). Running out makes allocate() return nullptr and process() crash, so
// finalize() replays each scenario through ShadowBook and refuses any scenario that would exceed them.
// Sizes below are written relative to those constants, so they scale if the constants grow.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "book_harness.hpp"
#include "core/constants.hpp"
#include "shadow_book.hpp"

namespace exchange::bench
{
    using core::EVENT_BUFFER_SIZE;
    using core::ExecutionId;
    using core::MAX_LEVELS;
    using core::MAX_RESTING_ORDERS;
    using core::SequenceNumber;

    struct Scenario
    {
        std::string name;
        std::vector<Order> prefill;
        std::vector<Order> measured;

        // Filled in by finalize():
        std::vector<std::size_t> chunkEnds; // throughput mode drains the queues at these indices into `measured`
        std::size_t measuredTrades = 0;
        std::size_t peakResting = 0;
        std::size_t peakLevels = 0; // max over both sides
        std::string error;          // non-empty: the scenario is invalid and the benchmark skips with this message
    };

    // Unique, increasing order ids and sequence numbers; client ids rotate over a few clients.
    class OrderFactory
    {
    public:
        static constexpr ClientId NUM_CLIENTS = 8;

        Order limit(Side side, Price price, Quantity quantity)
        {
            return Order{OrderType::LIMIT, side, quantity, ++lastId, ++lastSeq, nextClient(), price};
        }

        Order market(Side side, Quantity quantity)
        {
            return Order{OrderType::MARKET, side, quantity, ++lastId, ++lastSeq, nextClient(), 0};
        }

        Order cancel(OrderKey key)
        {
            // side/quantity/price are ignored for CANCEL
            return Order{OrderType::CANCEL, Side::BUY, 0, key.orderId, ++lastSeq, key.clientId, 0};
        }

        Order cancel(const Order &target) { return cancel(OrderKey{target.clientId, target.orderId}); }

        // An id that was never issued: models a cancel that arrives after the order already filled.
        OrderKey unknownKey() { return OrderKey{1, ~OrderId{0} - (++lastUnknown)}; }

    private:
        OrderId lastId = 0;
        SequenceNumber lastSeq = 0;
        ClientId lastClient = 0;
        OrderId lastUnknown = 0;

        ClientId nextClient() { return 1 + (lastClient++ % NUM_CLIENTS); }
    };

    constexpr Price MID = 1'000'000;
    // Leave headroom under the hard limits.
    constexpr std::size_t ORDER_BUDGET = MAX_RESTING_ORDERS - MAX_RESTING_ORDERS / 16; // 960 of 1024

    // ---------------------------------------------------------------------------------------------------
    // Validation: replay through ShadowBook, check capacity, then dry-run the real book and compare fills.
    // ---------------------------------------------------------------------------------------------------

    inline void finalize(Scenario &sc)
    {
        ShadowBook shadow;
        std::vector<ShadowTrade> expected;
        std::vector<std::size_t> tradesPerOrder;

        auto track = [&]
        {
            sc.peakResting = std::max(sc.peakResting, shadow.resting());
            sc.peakLevels = std::max({sc.peakLevels, shadow.bidLevels(), shadow.askLevels()});
        };
        for (const Order &o : sc.prefill)
        {
            shadow.process(o, expected);
            track();
        }
        const std::size_t prefillTrades = expected.size();
        for (const Order &o : sc.measured)
        {
            const std::size_t before = expected.size();
            shadow.process(o, expected);
            tradesPerOrder.push_back(expected.size() - before);
            track();
        }
        sc.measuredTrades = expected.size() - prefillTrades;

        if (sc.peakResting > MAX_RESTING_ORDERS)
        {
            sc.error = "needs " + std::to_string(sc.peakResting) + " resting orders, MAX_RESTING_ORDERS is " +
                       std::to_string(MAX_RESTING_ORDERS);
            return;
        }
        if (sc.peakLevels > MAX_LEVELS)
        {
            sc.error = "needs " + std::to_string(sc.peakLevels) + " price levels on one side, MAX_LEVELS is " +
                       std::to_string(MAX_LEVELS);
            return;
        }

        // Chunks for throughput mode: as many consecutive orders as fit without overflowing the trade queue.
        std::size_t inChunk = 0;
        for (std::size_t i = 0; i < tradesPerOrder.size(); ++i)
        {
            if (tradesPerOrder[i] > EVENT_BUFFER_SIZE)
            {
                sc.error = "order " + std::to_string(i) + " produces " + std::to_string(tradesPerOrder[i]) +
                           " trades, more than EVENT_BUFFER_SIZE";
                return;
            }
            if (inChunk + tradesPerOrder[i] > EVENT_BUFFER_SIZE)
            {
                sc.chunkEnds.push_back(i);
                inChunk = 0;
            }
            inChunk += tradesPerOrder[i];
        }
        sc.chunkEnds.push_back(sc.measured.size());

        // Dry run on the real book. Drain after every order so nothing is dropped.
        BookHarness h;
        std::vector<ShadowTrade> actual;
        TradeEvent e;
        ExecutionId lastExec = 0;
        auto run = [&](const Order &o)
        {
            h->process(o);
            while (h.trades().pop(e))
            {
                if (e.execId != lastExec + 1)
                {
                    sc.error = "OrderBook execIds are not consecutive";
                }
                lastExec = e.execId;
                actual.push_back({e.buyerId, e.sellerId, e.price, e.quantity});
            }
            h.drain();
        };
        for (const Order &o : sc.prefill)
        {
            run(o);
        }
        for (const Order &o : sc.measured)
        {
            run(o);
        }
        if (!sc.error.empty())
        {
            return;
        }
        if (actual != expected)
        {
            std::size_t i = 0;
            while (i < actual.size() && i < expected.size() && actual[i] == expected[i])
            {
                ++i;
            }
            sc.error = "OrderBook fills differ from the reference model at trade #" + std::to_string(i) +
                       " (book produced " + std::to_string(actual.size()) + " trades, model " +
                       std::to_string(expected.size()) + ")";
        }
    }

    // ---------------------------------------------------------------------------------------------------
    // Scenarios. Each isolates one code path of process().
    // ---------------------------------------------------------------------------------------------------

    // Passive limit orders joining the back of an existing level (map lookup + list append + hash insert).
    // `levels` = number of price levels per side already in the book.
    inline Scenario addToExistingLevel(std::size_t levels, std::uint64_t seed = 1)
    {
        Scenario sc;
        sc.name = "AddToExistingLevel/levels:" + std::to_string(levels);
        OrderFactory f;
        std::mt19937_64 rng(seed);
        for (std::size_t i = 0; i < levels; ++i)
        {
            sc.prefill.push_back(f.limit(Side::BUY, MID - 1 - static_cast<Price>(i), 10));
            sc.prefill.push_back(f.limit(Side::SELL, MID + 1 + static_cast<Price>(i), 10));
        }
        const std::size_t count = ORDER_BUDGET - 2 * levels;
        std::uniform_int_distribution<std::size_t> pick(0, levels - 1);
        for (std::size_t i = 0; i < count; ++i)
        {
            sc.measured.push_back(f.limit(Side::BUY, MID - 1 - static_cast<Price>(pick(rng)), 10));
        }
        return sc;
    }

    // Passive limit orders that each create a new price level (map node insert), interleaved with
    // `levels` levels already present.
    inline Scenario addNewLevel(std::size_t levels, std::uint64_t seed = 1)
    {
        Scenario sc;
        sc.name = "AddNewLevel/levels:" + std::to_string(levels);
        OrderFactory f;
        std::mt19937_64 rng(seed);
        for (std::size_t i = 0; i < levels; ++i)
        {
            sc.prefill.push_back(f.limit(Side::BUY, MID - 1 - 2 * static_cast<Price>(i), 10)); // odd offsets
        }
        const std::size_t count = std::min<std::size_t>(256, MAX_LEVELS - MAX_LEVELS / 16 - levels);
        std::vector<Price> prices;
        for (std::size_t j = 0; j < count; ++j)
        {
            prices.push_back(MID - 2 - 2 * static_cast<Price>(j)); // even offsets: always a new level
        }
        std::shuffle(prices.begin(), prices.end(), rng);
        for (Price p : prices)
        {
            sc.measured.push_back(f.limit(Side::BUY, p, 10));
        }
        return sc;
    }

    // Cancel every resting order in random order. With levels:1 every cancel unlinks from the middle of
    // one long list; with levels == count every cancel also erases a map node.
    inline Scenario cancelResting(std::size_t levels, std::uint64_t seed = 1)
    {
        Scenario sc;
        sc.name = "CancelResting/levels:" + std::to_string(levels);
        OrderFactory f;
        std::mt19937_64 rng(seed);
        std::vector<Order> resting;
        for (std::size_t i = 0; i < ORDER_BUDGET; ++i)
        {
            resting.push_back(f.limit(Side::BUY, MID - 1 - static_cast<Price>(i % levels), 10));
        }
        sc.prefill = resting;
        std::shuffle(resting.begin(), resting.end(), rng);
        for (const Order &o : resting)
        {
            sc.measured.push_back(f.cancel(o));
        }
        return sc;
    }

    // Cancels for orders the book does not know (e.g. already filled): the hash-miss path.
    inline Scenario cancelUnknown()
    {
        Scenario sc;
        sc.name = "CancelUnknown";
        OrderFactory f;
        for (std::size_t i = 0; i < ORDER_BUDGET / 2; ++i)
        {
            sc.prefill.push_back(f.limit(Side::BUY, MID - 1 - static_cast<Price>(i % 64), 10));
        }
        for (std::size_t i = 0; i < ORDER_BUDGET; ++i)
        {
            sc.measured.push_back(f.cancel(f.unknownKey()));
        }
        return sc;
    }

    // Aggressive orders that each exactly fill the resting order at the head of the best level:
    // one trade, one list unlink, one hash erase, one slab free (and a map erase when the level empties).
    inline Scenario fillOneOrder(std::size_t levels)
    {
        Scenario sc;
        sc.name = "FillOneOrder/levels:" + std::to_string(levels);
        OrderFactory f;
        for (std::size_t i = 0; i < ORDER_BUDGET; ++i)
        {
            sc.prefill.push_back(f.limit(Side::SELL, MID + 1 + static_cast<Price>(i % levels), 10));
        }
        for (std::size_t i = 0; i < ORDER_BUDGET; ++i)
        {
            sc.measured.push_back(f.limit(Side::BUY, MID + static_cast<Price>(levels), 10));
        }
        return sc;
    }

    // Aggressive orders that partially fill one huge resting order: the cheapest matching path
    // (one trade, quantity decrement, nothing freed).
    inline Scenario partialFill()
    {
        Scenario sc;
        sc.name = "PartialFill";
        OrderFactory f;
        sc.prefill.push_back(f.limit(Side::SELL, MID + 1, 1'000'000'000));
        for (std::size_t i = 0; i < ORDER_BUDGET; ++i)
        {
            sc.measured.push_back(f.limit(Side::BUY, MID + 1, 1));
        }
        return sc;
    }

    // Aggressive orders that each sweep exactly `depth` levels (one resting order per level).
    inline Scenario sweep(std::size_t depth)
    {
        Scenario sc;
        sc.name = "Sweep/depth:" + std::to_string(depth);
        OrderFactory f;
        const std::size_t aggressors = std::max<std::size_t>(1, ORDER_BUDGET / depth);
        const std::size_t levels = aggressors * depth;
        for (std::size_t i = 0; i < levels; ++i)
        {
            sc.prefill.push_back(f.limit(Side::SELL, MID + 1 + static_cast<Price>(i), 10));
        }
        for (std::size_t i = 0; i < aggressors; ++i)
        {
            sc.measured.push_back(
                f.limit(Side::BUY, MID + static_cast<Price>(levels), static_cast<Quantity>(10 * depth)));
        }
        return sc;
    }

    // A rough stand-in for real order flow: mostly passive adds near the touch, many cancels, some
    // marketable orders, and a mid price that drifts. Not calibrated to any real market; use it to see
    // how the paths combine (cache behaviour, branch prediction), not as "the" latency number.
    //
    //   50% passive limit, 1 + Geometric(0.25) ticks behind the mid (capped at 50), qty 1..100
    //   30% cancel: 90% of a random live order, 10% of an order the book no longer has
    //   20% aggressive: 80% limit up to 3 ticks through the opposite best, 20% market; qty 1..300
    //   mid moves +-1 tick with probability 5% per order
    // Resting orders are capped at ORDER_BUDGET (above it the generator only cancels).
    inline Scenario mixed(std::uint64_t seed)
    {
        Scenario sc;
        sc.name = "Mixed/seed:" + std::to_string(seed);
        OrderFactory f;
        ShadowBook model; // the generator's view of the book, so cancels target live orders
        std::vector<ShadowTrade> ignored;
        std::mt19937_64 rng(seed);
        std::uniform_real_distribution<double> u(0.0, 1.0);
        std::geometric_distribution<int> behind(0.25);
        std::uniform_int_distribution<Quantity> passiveQty(1, 100), aggressiveQty(1, 300);
        std::uniform_int_distribution<int> through(0, 3);
        Price mid = MID;

        auto side = [&] { return u(rng) < 0.5 ? Side::BUY : Side::SELL; };
        auto passive = [&]
        {
            const Side s = side();
            const Price offset = 1 + std::min(behind(rng), 49);
            return f.limit(s, s == Side::BUY ? mid - offset : mid + offset, passiveQty(rng));
        };
        auto cancel = [&]
        {
            const auto &live = model.liveOrders();
            if (live.empty() || u(rng) < 0.1)
            {
                return f.cancel(f.unknownKey());
            }
            std::uniform_int_distribution<std::size_t> pick(0, live.size() - 1);
            return f.cancel(live[pick(rng)]);
        };
        auto aggressive = [&]
        {
            const Side s = side();
            if (u(rng) < 0.2)
            {
                return f.market(s, aggressiveQty(rng));
            }
            const auto best = s == Side::BUY ? model.bestAsk() : model.bestBid();
            const Price ref = best ? *best : (s == Side::BUY ? mid + 1 : mid - 1);
            const Price p = s == Side::BUY ? ref + through(rng) : ref - through(rng);
            return f.limit(s, p, aggressiveQty(rng));
        };
        auto next = [&]
        {
            if (u(rng) < 0.05)
            {
                mid += u(rng) < 0.5 ? 1 : -1;
            }
            if (model.resting() >= ORDER_BUDGET)
            {
                return cancel();
            }
            const double r = u(rng);
            return r < 0.5 ? passive() : r < 0.8 ? cancel() : aggressive();
        };

        for (std::size_t i = 0; i < ORDER_BUDGET / 2; ++i)
        {
            sc.prefill.push_back(passive());
            model.process(sc.prefill.back(), ignored);
        }
        for (std::size_t i = 0; i < 4096; ++i)
        {
            sc.measured.push_back(next());
            model.process(sc.measured.back(), ignored);
        }
        return sc;
    }
}
