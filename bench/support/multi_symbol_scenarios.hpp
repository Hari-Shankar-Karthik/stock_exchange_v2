#pragma once

// Multi-symbol order streams for the engine-vs-reference benchmark.
//
// A Scenario is one pre-generated stream in two parts:
//   warmup   : ramp the books up to the target population, then churn so the allocators' free lists are
//              scrambled (a fresh book hands out slots in address order, which flatters any locality story)
//   measured : the orders whose process() calls are timed, at steady state
// Both are replayed through a ReferenceBook per symbol while generating; the fills that produces are stored
// in `expected` and every implementation under test is checked against them (see multi_symbol_bench.cpp).
//
// Shape of the flow (not calibrated to any real market):
//   * symbol drawn per order from a skew: uniform, Zipf(1), or "hot": 4 symbols take 95% of the flow
//   * each symbol steers its live-order count toward `resting * weight`: below target it mostly adds,
//     above target it mostly cancels, so the population hovers around the target
//   * adds : limit orders 1 + Geometric ticks behind the symbol's mid (qty 1..100)
//   * cancel: 90% a uniformly random live order of that symbol, 10% an order that no longer exists
//   * aggressive: 20% market, else limit up to 3 ticks through the opposite best (20% of those IOC), qty 1..150
//   * mid moves +-1 tick with probability 5% per order, kept within +-MID_WANDER of MID
//   * optional bursts: every 4096th measured order is a large IOC sweep in symbol 0
// Cancels pick uniformly among *all* live orders, so a large population means cold cancels.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "core/constants.hpp"
#include "core/order.hpp"
#include "core/types.hpp"
#include "reference_book.hpp"

namespace exchange::bench::multi
{
    using core::EVENT_BUFFER_SIZE;
    using core::MAX_LEVELS;
    using core::MAX_RESTING_ORDERS;
    using core::SequenceNumber;
    using core::SymbolId;

    constexpr Price MID = 1'000'000;
    constexpr std::int64_t TICKS = 8192; // the reference book's price window
    constexpr Price BASE = MID - TICKS / 2;
    constexpr Price MID_WANDER = 1000;
    constexpr int MAX_OFFSET = 200;
    constexpr Quantity BURST_QUANTITY = 10'000;
    constexpr std::size_t BURST_EVERY = 4096;

    enum class Skew
    {
        Uniform,
        Zipf,
        Hot,
    };

    struct WorkingSet
    {
        const char *label;
        std::size_t resting; // total live orders across all symbols
    };

    // Each live order costs about 128 bytes (its own cache line plus its hash node), plus tree nodes:
    // 256 orders ~ L1 (32 KB), 2048 ~ L2 (256 KB), 32768 ~ L3 (8 MB), 245760 ~ well past L3.
    constexpr WorkingSet WORKING_SETS[] = {{"L1", 256}, {"L2", 2048}, {"L3", 32768}, {"DRAM", 245760}};

    struct Spec
    {
        std::size_t symbols;
        Skew skew;
        WorkingSet workingSet;
        bool bursts = false;
        std::size_t measuredOrders = 300'000;
        std::uint64_t seed = 42;

        std::string name() const
        {
            const char *skewName = skew == Skew::Uniform ? "uniform" : skew == Skew::Zipf ? "zipf" : "hot4";
            return "sym:" + std::to_string(symbols) + "/skew:" + skewName + "/ws:" + workingSet.label +
                   (bursts ? "/burst" : "");
        }
    };

    struct Scenario
    {
        std::string name;
        std::size_t symbols = 0;
        std::vector<Order> warmup;
        std::vector<Order> measured;
        std::vector<Fill> expected; // fills of warmup followed by measured, in order

        std::size_t measuredTrades = 0;
        std::size_t peakResting = 0; // across all symbols
        std::size_t peakLevels = 0;  // max over symbols and sides
        std::string error;           // non-empty: the scenario cannot run on the real engine
    };

    inline std::vector<double> weights(Skew skew, std::size_t n)
    {
        std::vector<double> w(n, 1.0);
        if (skew == Skew::Zipf)
        {
            for (std::size_t i = 0; i < n; ++i)
            {
                w[i] = 1.0 / static_cast<double>(i + 1);
            }
        }
        else if (skew == Skew::Hot)
        {
            const std::size_t hot = std::min<std::size_t>(4, n);
            for (std::size_t i = 0; i < n; ++i)
            {
                w[i] = i < hot ? 0.95 / static_cast<double>(hot) : 0.05 / static_cast<double>(n - hot);
            }
        }
        double sum = 0;
        for (double x : w)
        {
            sum += x;
        }
        for (double &x : w)
        {
            x /= sum;
        }
        return w;
    }

    class Generator
    {
    public:
        explicit Generator(const Spec &spec) : spec_(spec), rng_(spec.seed), pick_(), weights_(weights(spec.skew, spec.symbols))
        {
            pick_ = std::discrete_distribution<std::size_t>(weights_.begin(), weights_.end());
            syms_.reserve(spec.symbols);
            for (std::size_t i = 0; i < spec.symbols; ++i)
            {
                const double target = static_cast<double>(spec.workingSet.resting) * weights_[i];
                const double meanOffset = std::clamp(target / 1000.0, 4.0, 40.0);
                syms_.push_back(Sym{ReferenceBook(BASE, TICKS), MID, target, std::geometric_distribution<int>(1.0 / (1.0 + meanOffset))});
            }
        }

        Scenario build()
        {
            Scenario sc;
            sc.name = spec_.name();
            sc.symbols = spec_.symbols;
            const std::size_t target = spec_.workingSet.resting;

            // Ramp: passive adds until the books reach (almost) their target population.
            const std::size_t rampLimit = 20 * target + 100'000;
            std::size_t emitted = 0;
            while (static_cast<double>(totalLive_) < 0.97 * static_cast<double>(target) && emitted < rampLimit)
            {
                emit(sc, sc.warmup, pick_(rng_), Mode::Ramp);
                ++emitted;
            }
            // Churn: scramble the free lists and settle into the steady-state mix.
            const std::size_t churn = std::max<std::size_t>(100'000, target);
            for (std::size_t i = 0; i < churn; ++i)
            {
                emit(sc, sc.warmup, pick_(rng_), Mode::Steady);
            }

            const std::size_t fillsBefore = sc.expected.size();
            for (std::size_t i = 0; i < spec_.measuredOrders; ++i)
            {
                if (spec_.bursts && i % BURST_EVERY == BURST_EVERY / 2)
                {
                    emit(sc, sc.measured, 0, Mode::Burst);
                }
                else
                {
                    emit(sc, sc.measured, pick_(rng_), Mode::Steady);
                }
            }
            sc.measuredTrades = sc.expected.size() - fillsBefore;

            if (sc.error.empty() && sc.peakResting > MAX_RESTING_ORDERS)
            {
                sc.error = "needs " + std::to_string(sc.peakResting) + " resting orders, MAX_RESTING_ORDERS is " +
                           std::to_string(MAX_RESTING_ORDERS);
            }
            if (sc.error.empty() && sc.peakLevels > MAX_LEVELS)
            {
                sc.error = "needs " + std::to_string(sc.peakLevels) + " price levels on one side, MAX_LEVELS is " +
                           std::to_string(MAX_LEVELS);
            }
            return sc;
        }

    private:
        enum class Mode
        {
            Ramp,
            Steady,
            Burst,
        };

        struct Sym
        {
            ReferenceBook book;
            Price mid;
            double target;
            std::geometric_distribution<int> behind;
        };

        const Spec spec_;
        std::mt19937_64 rng_;
        std::discrete_distribution<std::size_t> pick_;
        std::vector<double> weights_;
        std::vector<Sym> syms_;
        std::uniform_real_distribution<double> uniform_{0.0, 1.0};
        std::int64_t totalLive_ = 0;
        core::OrderId lastId_ = 0;
        SequenceNumber lastSeq_ = 0;
        ClientId lastClient_ = 0;
        core::OrderId lastUnknown_ = 0;

        double u() { return uniform_(rng_); }
        Side randomSide() { return u() < 0.5 ? Side::BUY : Side::SELL; }
        ClientId nextClient() { return 1 + (lastClient_++ % 8); }

        Order makeOrder(std::size_t symbol, OrderType type, Side side, Quantity quantity, Price price)
        {
            Order o{};
            o.symbolId = symbol;
            o.orderType = type;
            o.side = side;
            o.quantity = quantity;
            o.orderId = ++lastId_;
            o.sequenceNumber = ++lastSeq_;
            o.clientId = nextClient();
            o.price = price;
            return o;
        }

        Order makeCancel(std::size_t symbol, ClientId client, core::OrderId id)
        {
            Order o{};
            o.symbolId = symbol;
            o.orderType = OrderType::CANCEL;
            o.side = Side::BUY; // ignored for CANCEL
            o.quantity = 0;
            o.orderId = id;
            o.sequenceNumber = ++lastSeq_;
            o.clientId = client;
            o.price = 0;
            return o;
        }

        Order passive(std::size_t id)
        {
            Sym &s = syms_[id];
            const Side side = randomSide();
            const Price offset = 1 + std::min(s.behind(rng_), MAX_OFFSET - 1);
            std::uniform_int_distribution<Quantity> qty(1, 100);
            return makeOrder(id, OrderType::LIMIT, side, qty(rng_), side == Side::BUY ? s.mid - offset : s.mid + offset);
        }

        Order cancel(std::size_t id)
        {
            const auto &live = syms_[id].book.liveOrders();
            if (live.empty() || u() < 0.1)
            {
                // an id that was never issued: a cancel arriving after the order already filled
                return makeCancel(id, 1, ~core::OrderId{0} - (++lastUnknown_));
            }
            std::uniform_int_distribution<std::size_t> pickLive(0, live.size() - 1);
            const RefKey key = live[pickLive(rng_)];
            return makeCancel(id, key.clientId, key.orderId);
        }

        Order aggressive(std::size_t id)
        {
            Sym &s = syms_[id];
            const Side side = randomSide();
            std::uniform_int_distribution<Quantity> qty(1, 150);
            if (u() < 0.2)
            {
                return makeOrder(id, OrderType::MARKET, side, qty(rng_), 0);
            }
            const auto best = side == Side::BUY ? s.book.bestAsk() : s.book.bestBid();
            const Price ref = best ? *best : (side == Side::BUY ? s.mid + 1 : s.mid - 1);
            std::uniform_int_distribution<int> through(0, 3);
            const Price price = side == Side::BUY ? ref + through(rng_) : ref - through(rng_);
            return makeOrder(id, u() < 0.2 ? OrderType::IOC : OrderType::LIMIT, side, qty(rng_), price);
        }

        Order burst(std::size_t id)
        {
            Sym &s = syms_[id];
            const Side side = randomSide();
            const auto best = side == Side::BUY ? s.book.bestAsk() : s.book.bestBid();
            const Price ref = best ? *best : s.mid;
            return makeOrder(id, OrderType::IOC, side, BURST_QUANTITY, side == Side::BUY ? ref + 30 : ref - 30);
        }

        Order make(std::size_t id, Mode mode)
        {
            Sym &s = syms_[id];
            if (u() < 0.05)
            {
                s.mid = std::clamp<Price>(s.mid + (u() < 0.5 ? 1 : -1), MID - MID_WANDER, MID + MID_WANDER);
            }
            if (mode == Mode::Burst)
            {
                return burst(id);
            }
            const bool below = static_cast<double>(s.book.resting()) < s.target;
            double pPassive;
            double pCancel;
            if (mode == Mode::Ramp && below)
            {
                pPassive = 1.0;
                pCancel = 0.0;
            }
            else if (below)
            {
                pPassive = 0.60;
                pCancel = 0.15;
            }
            else
            {
                pPassive = 0.35;
                pCancel = 0.35;
            }
            const double r = u();
            return r < pPassive ? passive(id) : r < pPassive + pCancel ? cancel(id) : aggressive(id);
        }

        void emit(Scenario &sc, std::vector<Order> &out, std::size_t symbol, Mode mode)
        {
            const Order o = make(symbol, mode);
            ReferenceBook &book = syms_[symbol].book;
            const auto before = static_cast<std::int64_t>(book.resting());
            std::size_t fills = 0;
            book.process(o,
                         [&](ClientId buyer, ClientId seller, Price price, Quantity quantity)
                         {
                             sc.expected.push_back({buyer, seller, price, quantity});
                             ++fills;
                         });
            totalLive_ += static_cast<std::int64_t>(book.resting()) - before;
            sc.peakResting = std::max(sc.peakResting, static_cast<std::size_t>(totalLive_));
            sc.peakLevels = std::max({sc.peakLevels, book.bidLevels(), book.askLevels()});
            if (fills > EVENT_BUFFER_SIZE && sc.error.empty())
            {
                sc.error = "an order produces " + std::to_string(fills) + " trades, more than EVENT_BUFFER_SIZE";
            }
            out.push_back(o);
        }
    };

    inline Scenario buildScenario(const Spec &spec)
    {
        return Generator(spec).build();
    }
}
