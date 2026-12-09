#pragma once

// An obviously-correct, deliberately simple order book built only from the standard library. It plays two
// roles in the multi-symbol benchmark:
//
//   1. Oracle:   the fills it produces for a stream are the expected output of the real engine.
//   2. Baseline: it is timed on the same stream, so the engine's speed can be reported as a factor of it.
//
// Design (simple, not slow-on-purpose):
//   * each side is a flat std::vector indexed by (price - base), one std::list<Entry> per tick, FIFO
//   * a std::unordered_map from (clientId, orderId) to a list iterator finds orders to cancel
//   * a lower/upper bound on the best ask/bid avoids scanning the whole array from the far end
// Prices must lie inside [base, base + ticks): the benchmark generator guarantees that, and a violation
// aborts, because this class is meant to be trusted rather than defensive.
//
// Semantics mirror OrderBook::process():
//   LIMIT  : match against the opposite side while prices cross, rest any remainder
//   MARKET : match with no price limit, never rest
//   IOC    : match like LIMIT, never rest
//   CANCEL : remove (clientId, orderId) if it is still resting, otherwise do nothing
// Trades print at the resting order's price. The handler is called as handler(buyer, seller, price, qty).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <list>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/order.hpp"
#include "core/types.hpp"

namespace exchange::bench::multi
{
    using core::ClientId;
    using core::Order;
    using core::OrderId;
    using core::OrderType;
    using core::Price;
    using core::Quantity;
    using core::Side;

    struct Fill
    {
        ClientId buyerId;
        ClientId sellerId;
        Price price;
        Quantity quantity;

        bool operator==(const Fill &) const = default;
    };

    struct RefKey
    {
        ClientId clientId;
        OrderId orderId;

        bool operator==(const RefKey &) const = default;
    };

    struct RefKeyHash
    {
        std::size_t operator()(const RefKey &k) const noexcept
        {
            std::size_t h = k.orderId * 0x9E3779B97F4A7C15ULL;
            h ^= k.clientId + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
            return h;
        }
    };

    class ReferenceBook
    {
    public:
        ReferenceBook(Price base, std::int64_t ticks)
            : base_(base), ticks_(ticks), bids_(static_cast<std::size_t>(ticks)), asks_(static_cast<std::size_t>(ticks)),
              bidBest_(-1), askBest_(ticks)
        {
        }

        template <typename Handler>
        void process(const Order &in, Handler &&handler)
        {
            Order o = in;
            if (o.orderType == OrderType::CANCEL)
            {
                cancel({o.clientId, o.orderId});
                return;
            }

            if (o.side == Side::BUY)
            {
                const Price limit = o.orderType == OrderType::MARKET ? std::numeric_limits<Price>::max() : o.price;
                for (std::int64_t idx = askBest_; idx < ticks_ && o.quantity > 0; ++idx)
                {
                    const Price price = base_ + idx;
                    if (price > limit)
                    {
                        break;
                    }
                    match(asks_[static_cast<std::size_t>(idx)], askLevels_, o,
                          [&](ClientId resting, Quantity q) { handler(o.clientId, resting, price, q); });
                    if (asks_[static_cast<std::size_t>(idx)].empty() && idx == askBest_)
                    {
                        ++askBest_;
                    }
                }
            }
            else
            {
                const Price limit = o.orderType == OrderType::MARKET ? std::numeric_limits<Price>::min() : o.price;
                for (std::int64_t idx = bidBest_; idx >= 0 && o.quantity > 0; --idx)
                {
                    const Price price = base_ + idx;
                    if (price < limit)
                    {
                        break;
                    }
                    match(bids_[static_cast<std::size_t>(idx)], bidLevels_, o,
                          [&](ClientId resting, Quantity q) { handler(resting, o.clientId, price, q); });
                    if (bids_[static_cast<std::size_t>(idx)].empty() && idx == bidBest_)
                    {
                        --bidBest_;
                    }
                }
            }

            if (o.quantity > 0 && o.orderType == OrderType::LIMIT)
            {
                rest(o);
            }
        }

        std::size_t resting() const noexcept { return live_.size(); }
        std::size_t bidLevels() const noexcept { return bidLevels_; }
        std::size_t askLevels() const noexcept { return askLevels_; }

        // Live orders in no particular order; index with a random number to pick one uniformly.
        const std::vector<RefKey> &liveOrders() const noexcept { return live_; }

        std::optional<Price> bestBid()
        {
            while (bidBest_ >= 0 && bids_[static_cast<std::size_t>(bidBest_)].empty())
            {
                --bidBest_;
            }
            return bidBest_ >= 0 ? std::optional<Price>(base_ + bidBest_) : std::nullopt;
        }

        std::optional<Price> bestAsk()
        {
            while (askBest_ < ticks_ && asks_[static_cast<std::size_t>(askBest_)].empty())
            {
                ++askBest_;
            }
            return askBest_ < ticks_ ? std::optional<Price>(base_ + askBest_) : std::nullopt;
        }

    private:
        struct Entry
        {
            ClientId clientId;
            OrderId orderId;
            Quantity quantity;
        };
        using Level = std::list<Entry>;

        struct Location
        {
            Side side;
            std::int64_t idx;
            Level::iterator it;
            std::size_t liveIdx;
        };

        Price base_;
        std::int64_t ticks_;
        std::vector<Level> bids_; // index = price - base; the best bid is the highest non-empty index
        std::vector<Level> asks_; // the best ask is the lowest non-empty index
        std::int64_t bidBest_;    // upper bound on the highest non-empty bid index (-1: none)
        std::int64_t askBest_;    // lower bound on the lowest non-empty ask index (ticks_: none)
        std::size_t bidLevels_ = 0;
        std::size_t askLevels_ = 0;
        std::unordered_map<RefKey, Location, RefKeyHash> where_;
        std::vector<RefKey> live_;

        // Fill the aggressor `o` from the front of `level`. `emit(restingClient, quantity)` reports one trade.
        template <typename Emit>
        void match(Level &level, std::size_t &levelCount, Order &o, Emit emit)
        {
            if (level.empty())
            {
                return;
            }
            while (!level.empty() && o.quantity > 0)
            {
                Entry &head = level.front();
                const Quantity fill = std::min(o.quantity, head.quantity);
                emit(head.clientId, fill);
                o.quantity -= fill;
                head.quantity -= fill;
                if (head.quantity == 0)
                {
                    forget({head.clientId, head.orderId});
                    level.pop_front();
                }
            }
            if (level.empty())
            {
                --levelCount;
            }
        }

        void rest(const Order &o)
        {
            const std::int64_t idx = o.price - base_;
            if (idx < 0 || idx >= ticks_)
            {
                std::fprintf(stderr, "ReferenceBook: price %lld is outside [%lld, %lld)\n", static_cast<long long>(o.price),
                             static_cast<long long>(base_), static_cast<long long>(base_ + ticks_));
                std::abort();
            }
            const bool buy = o.side == Side::BUY;
            Level &level = (buy ? bids_ : asks_)[static_cast<std::size_t>(idx)];
            if (level.empty())
            {
                ++(buy ? bidLevels_ : askLevels_);
            }
            level.push_back({o.clientId, o.orderId, o.quantity});
            if (buy)
            {
                bidBest_ = std::max(bidBest_, idx);
            }
            else
            {
                askBest_ = std::min(askBest_, idx);
            }
            const RefKey key{o.clientId, o.orderId};
            where_[key] = Location{o.side, idx, std::prev(level.end()), live_.size()};
            live_.push_back(key);
        }

        void cancel(const RefKey &key)
        {
            const auto found = where_.find(key);
            if (found == where_.end())
            {
                return; // already filled, or never existed
            }
            const Location loc = found->second;
            const bool buy = loc.side == Side::BUY;
            Level &level = (buy ? bids_ : asks_)[static_cast<std::size_t>(loc.idx)];
            level.erase(loc.it);
            if (level.empty())
            {
                --(buy ? bidLevels_ : askLevels_);
            }
            forget(key);
        }

        // Remove from where_ and live_ (swap with the last live entry so removal is O(1)).
        void forget(const RefKey &key)
        {
            const auto found = where_.find(key);
            const std::size_t idx = found->second.liveIdx;
            where_.erase(found);
            if (idx + 1 != live_.size())
            {
                live_[idx] = live_.back();
                where_[live_[idx]].liveIdx = idx;
            }
            live_.pop_back();
        }
    };

    // One ReferenceBook per symbol, indexed directly by symbol id.
    class ReferenceExchange
    {
    public:
        ReferenceExchange(std::size_t symbols, Price base, std::int64_t ticks)
        {
            books_.reserve(symbols);
            for (std::size_t i = 0; i < symbols; ++i)
            {
                books_.emplace_back(base, ticks);
            }
        }

        template <typename Handler>
        void process(const Order &o, Handler &&handler)
        {
            books_[o.symbolId].process(o, handler);
        }

    private:
        std::vector<ReferenceBook> books_;
    };
}
