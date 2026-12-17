#pragma once

// Zero-intelligence order flow. Price is not an input: it comes out of orders arriving,
// trading and being cancelled.
//
// For each message: pick a symbol and a side, then
//   cancel a random resting order   with probability cancelAtTarget * N / N*   (capped)
//   send a market order             with probability marketShare
//   send a passive limit order      otherwise, d ticks from the opposite best, P(d) ~ d^-alpha
// where N is the symbol's resting order count and N* its target.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <random>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/constants.hpp"
#include "core/order.hpp"
#include "core/types.hpp"

namespace exchange::bench
{
    using core::ClientId;
    using core::Order;
    using core::OrderId;
    using core::OrderType;
    using core::Price;
    using core::Quantity;
    using core::Side;
    using core::SymbolId;

    struct FlowConfig
    {
        std::array<double, core::NUM_SYMBOLS> symbolWeights{0.1, 0.2, 0.3, 0.4};
        std::size_t targetDepth{1000}; // N*, resting orders per symbol
        double marketShare{0.04};
        double cancelAtTarget{0.46}; // (1 - marketShare) - cancelAtTarget is the limit share at N*
        double alpha{1.6};
        std::size_t maxDistance{1000}; // D_max, in ticks
        Quantity maxQuantity{10};      // sizes are uniform on [1, maxQuantity]
        Price startPrice{1'000'000};
        std::uint64_t seed{42};
    };

    // Describes the measured messages only (not the warm-up)
    struct FlowStats
    {
        std::size_t limits{0};
        std::size_t markets{0};
        std::size_t cancels{0};
        std::size_t fills{0};
        std::uint64_t filledQuantity{0};

        // Averaged over messages, for the symbol that received the message
        double meanDepth{0};
        double meanLevelsPerSide{0};
        double meanSpread{0}; // over messages where both sides were non-empty

        // Maxima over the whole run, warm-up included, to check the book's capacity
        std::size_t maxDepth{0};
        std::size_t maxLevelsPerSide{0};
    };

    struct Flow
    {
        std::vector<Order> warmup;   // takes empty books to a steady state
        std::vector<Order> measured; // replay after warmup, on the same books
        FlowStats stats;
    };

    namespace detail
    {
        // The generator's own book. It favours clarity over speed.
        class ReferenceBook
        {
        public:
            explicit ReferenceBook(const Price startPrice)
                : lastBid_(startPrice - 1), lastAsk_(startPrice + 1) {}

            std::size_t depth() const { return ids_.size(); }
            std::size_t levels(const Side side) const { return side == Side::BUY ? bids_.size() : asks_.size(); }
            bool twoSided() const { return !bids_.empty() && !asks_.empty(); }
            Price spread() const { return asks_.begin()->first - bids_.begin()->first; }

            // Best price on a side, or the last one seen if that side is empty
            Price best(const Side side) const
            {
                if (side == Side::BUY)
                {
                    return bids_.empty() ? lastBid_ : bids_.begin()->first;
                }
                return asks_.empty() ? lastAsk_ : asks_.begin()->first;
            }

            // The order must not cross the other side
            void add(const Order &o)
            {
                auto &queue = o.side == Side::BUY ? bids_[o.price] : asks_[o.price];
                queue.push_back(o);
                orders_.emplace(o.orderId, Location{std::prev(queue.end()), ids_.size()});
                ids_.push_back(o.orderId);
                remember();
            }

            // Returns the resting order at a uniformly random position, without removing it
            const Order &sample(std::mt19937_64 &rng) const
            {
                std::uniform_int_distribution<std::size_t> pick(0, ids_.size() - 1);
                return *orders_.at(ids_[pick(rng)]).position;
            }

            void cancel(const OrderId id)
            {
                const Location location = orders_.at(id);
                const Side side = location.position->side;
                const Price price = location.position->price;

                if (side == Side::BUY)
                {
                    eraseFrom(bids_, price, location.position);
                }
                else
                {
                    eraseFrom(asks_, price, location.position);
                }
                forget(id);
                remember();
            }

            void market(const Side aggressor, const Quantity quantity, FlowStats *stats)
            {
                if (aggressor == Side::BUY)
                {
                    match(asks_, quantity, stats);
                }
                else
                {
                    match(bids_, quantity, stats);
                }
                remember();
            }

        private:
            using Queue = std::list<Order>;

            struct Location
            {
                Queue::iterator position;
                std::size_t index; // into ids_
            };

            template <typename Levels>
            static void eraseFrom(Levels &levels, const Price price, const Queue::iterator position)
            {
                const auto level = levels.find(price);
                level->second.erase(position);
                if (level->second.empty())
                {
                    levels.erase(level);
                }
            }

            template <typename Levels>
            void match(Levels &levels, Quantity quantity, FlowStats *stats)
            {
                while (quantity && !levels.empty())
                {
                    const auto level = levels.begin();
                    Queue &queue = level->second;
                    Order &head = queue.front();
                    const Quantity traded = std::min(quantity, head.quantity);

                    quantity -= traded;
                    head.quantity -= traded;
                    if (stats)
                    {
                        ++stats->fills;
                        stats->filledQuantity += traded;
                    }

                    if (!head.quantity)
                    {
                        forget(head.orderId);
                        queue.pop_front();
                        if (queue.empty())
                        {
                            levels.erase(level);
                        }
                    }
                }
            }

            void forget(const OrderId id)
            {
                const std::size_t index = orders_.at(id).index;
                ids_[index] = ids_.back();
                orders_.at(ids_[index]).index = index;
                ids_.pop_back();
                orders_.erase(id);
            }

            void remember()
            {
                lastBid_ = best(Side::BUY);
                lastAsk_ = best(Side::SELL);
            }

            std::map<Price, Queue, std::greater<Price>> bids_;
            std::map<Price, Queue> asks_;
            std::unordered_map<OrderId, Location> orders_;
            std::vector<OrderId> ids_; // for uniform sampling
            Price lastBid_;
            Price lastAsk_;
        };
    }

    inline Flow generateFlow(const FlowConfig &config, const std::size_t warmupCount, const std::size_t measuredCount)
    {
        std::mt19937_64 rng(config.seed);

        std::vector<double> distanceWeights(config.maxDistance);
        for (std::size_t i = 0; i < distanceWeights.size(); ++i)
        {
            distanceWeights[i] = std::pow(static_cast<double>(i + 1), -config.alpha);
        }

        std::discrete_distribution<std::size_t> pickSymbol(config.symbolWeights.begin(), config.symbolWeights.end());
        std::discrete_distribution<std::size_t> pickDistance(distanceWeights.begin(), distanceWeights.end());
        std::uniform_int_distribution<Quantity> pickQuantity(1, config.maxQuantity);
        std::uniform_int_distribution<ClientId> pickClient(0, core::MAX_CLIENTS - 1);
        std::bernoulli_distribution pickBuy(0.5);
        std::uniform_real_distribution<double> pickEvent(0.0, 1.0);

        std::vector<detail::ReferenceBook> books;
        for (SymbolId s = 0; s < core::NUM_SYMBOLS; ++s)
        {
            books.emplace_back(config.startPrice);
        }

        Flow flow;
        flow.warmup.reserve(warmupCount);
        flow.measured.reserve(measuredCount);

        FlowStats &stats = flow.stats;
        std::size_t twoSidedCount = 0;
        OrderId nextOrderId = 1;

        for (std::size_t i = 0; i < warmupCount + measuredCount; ++i)
        {
            const bool measuring = i >= warmupCount;
            const SymbolId symbol = pickSymbol(rng);
            detail::ReferenceBook &book = books[symbol];

            const Side side = pickBuy(rng) ? Side::BUY : Side::SELL;
            const double pCancel = std::min(
                config.cancelAtTarget * static_cast<double>(book.depth()) / static_cast<double>(config.targetDepth),
                1.0 - config.marketShare);
            const double u = pickEvent(rng);

            Order o{};
            o.symbolId = symbol;

            if (u < pCancel) // pCancel is 0 when the book is empty
            {
                const Order &victim = book.sample(rng);
                o.orderType = OrderType::CANCEL;
                o.side = victim.side;
                o.orderId = victim.orderId;
                o.clientId = victim.clientId;
                book.cancel(o.orderId);
                stats.cancels += measuring;
            }
            else
            {
                o.side = side;
                o.quantity = pickQuantity(rng);
                o.orderId = nextOrderId++;
                o.clientId = pickClient(rng);

                if (u < pCancel + config.marketShare)
                {
                    o.orderType = OrderType::MARKET;
                    book.market(side, o.quantity, measuring ? &stats : nullptr);
                    stats.markets += measuring;
                }
                else
                {
                    const auto distance = static_cast<Price>(pickDistance(rng) + 1);
                    o.orderType = OrderType::LIMIT;
                    o.price = side == Side::BUY ? book.best(Side::SELL) - distance
                                                : book.best(Side::BUY) + distance;
                    book.add(o);
                    stats.limits += measuring;
                }
            }

            const std::size_t levels = std::max(book.levels(Side::BUY), book.levels(Side::SELL));
            stats.maxDepth = std::max(stats.maxDepth, book.depth());
            stats.maxLevelsPerSide = std::max(stats.maxLevelsPerSide, levels);

            if (measuring)
            {
                stats.meanDepth += static_cast<double>(book.depth());
                stats.meanLevelsPerSide +=
                    static_cast<double>(book.levels(Side::BUY) + book.levels(Side::SELL)) / 2.0;
                if (book.twoSided())
                {
                    stats.meanSpread += static_cast<double>(book.spread());
                    ++twoSidedCount;
                }
                flow.measured.push_back(o);
            }
            else
            {
                flow.warmup.push_back(o);
            }
        }

        if (measuredCount)
        {
            stats.meanDepth /= static_cast<double>(measuredCount);
            stats.meanLevelsPerSide /= static_cast<double>(measuredCount);
        }
        if (twoSidedCount)
        {
            stats.meanSpread /= static_cast<double>(twoSidedCount);
        }
        return flow;
    }
}
