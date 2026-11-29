#pragma once

// A deliberately naive price-time-priority book used only while *building* benchmark workloads.
// Nothing here is timed. It exists so that a workload generator can ask "which orders are still live?"
// and "how many resting orders / levels will the real book hold?" without poking into OrderBook's
// private state, and so the harness can check (once, before timing) that the real book produces the
// same fills as this model. If the two ever disagree, the benchmark refuses to run, because the
// numbers would describe a workload other than the one we think we are running.
//
// Semantics mirror OrderBook::process() as of commit 7819215:
//   LIMIT  : match against the opposite side while prices cross, rest any remainder
//   MARKET : match with no price limit, never rest
//   IOC    : match like LIMIT, never rest
//   CANCEL : remove (clientId, orderId) if it is still resting, otherwise do nothing
// Trades print at the resting order's price.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <utility>
#include <vector>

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

    struct ShadowTrade
    {
        ClientId buyerId;
        ClientId sellerId;
        Price price;
        Quantity quantity;

        bool operator==(const ShadowTrade &) const = default;
    };

    struct OrderKey
    {
        ClientId clientId;
        OrderId orderId;

        auto operator<=>(const OrderKey &) const = default;
    };

    class ShadowBook
    {
    public:
        void process(Order o, std::vector<ShadowTrade> &trades)
        {
            if (o.orderType == OrderType::CANCEL)
            {
                cancel({o.clientId, o.orderId});
                return;
            }
            if (o.side == Side::BUY)
            {
                if (o.orderType == OrderType::MARKET)
                {
                    o.price = std::numeric_limits<Price>::max();
                }
                match(asks, o, trades, [](Price level, Price limit) { return level <= limit; });
            }
            else
            {
                if (o.orderType == OrderType::MARKET)
                {
                    o.price = std::numeric_limits<Price>::min();
                }
                match(bids, o, trades, [](Price level, Price limit) { return level >= limit; });
            }
            if (o.quantity > 0 && o.orderType == OrderType::LIMIT)
            {
                rest(o);
            }
        }

        std::size_t resting() const noexcept { return live.size(); }
        std::size_t bidLevels() const noexcept { return bids.size(); }
        std::size_t askLevels() const noexcept { return asks.size(); }

        std::optional<Price> bestBid() const
        {
            return bids.empty() ? std::nullopt : std::optional<Price>(bids.begin()->first);
        }
        std::optional<Price> bestAsk() const
        {
            return asks.empty() ? std::nullopt : std::optional<Price>(asks.begin()->first);
        }

        // Live orders in no particular order; index with a random number to pick one uniformly.
        const std::vector<OrderKey> &liveOrders() const noexcept { return live; }

        bool isLive(OrderKey k) const { return location.contains(k); }

    private:
        struct Entry
        {
            OrderKey key;
            Quantity quantity;
        };
        struct Location
        {
            Side side;
            Price price;
            std::size_t liveIndex;
        };
        using Level = std::deque<Entry>;

        std::map<Price, Level, std::greater<Price>> bids; // best (highest) first
        std::map<Price, Level, std::less<Price>> asks;    // best (lowest) first
        std::map<OrderKey, Location> location;
        std::vector<OrderKey> live;

        template <typename Half, typename Crosses>
        void match(Half &half, Order &o, std::vector<ShadowTrade> &trades, Crosses crosses)
        {
            for (auto it = half.begin(); it != half.end() && o.quantity > 0 && crosses(it->first, o.price);)
            {
                Level &level = it->second;
                while (!level.empty() && o.quantity > 0)
                {
                    Entry &head = level.front();
                    const Quantity fill = std::min(o.quantity, head.quantity);
                    if (o.side == Side::BUY)
                    {
                        trades.push_back({o.clientId, head.key.clientId, it->first, fill});
                    }
                    else
                    {
                        trades.push_back({head.key.clientId, o.clientId, it->first, fill});
                    }
                    o.quantity -= fill;
                    head.quantity -= fill;
                    if (head.quantity == 0)
                    {
                        forget(head.key);
                        level.pop_front();
                    }
                }
                it = level.empty() ? half.erase(it) : std::next(it);
                if (o.quantity == 0)
                {
                    break;
                }
            }
        }

        void rest(const Order &o)
        {
            const OrderKey key{o.clientId, o.orderId};
            location[key] = Location{o.side, o.price, live.size()};
            live.push_back(key);
            if (o.side == Side::BUY)
            {
                bids[o.price].push_back({key, o.quantity});
            }
            else
            {
                asks[o.price].push_back({key, o.quantity});
            }
        }

        void cancel(OrderKey key)
        {
            const auto it = location.find(key);
            if (it == location.end())
            {
                return;
            }
            const Location loc = it->second;
            auto eraseFrom = [&](auto &half)
            {
                auto levelIt = half.find(loc.price);
                Level &level = levelIt->second;
                level.erase(std::find_if(level.begin(), level.end(), [&](const Entry &e) { return e.key == key; }));
                if (level.empty())
                {
                    half.erase(levelIt);
                }
            };
            if (loc.side == Side::BUY)
            {
                eraseFrom(bids);
            }
            else
            {
                eraseFrom(asks);
            }
            forget(key);
        }

        // Remove from `location` and `live` (swap-with-last so removal is O(1)).
        void forget(OrderKey key)
        {
            const auto it = location.find(key);
            const std::size_t idx = it->second.liveIndex;
            location.erase(it);
            if (idx + 1 != live.size())
            {
                live[idx] = live.back();
                location[live[idx]].liveIndex = idx;
            }
            live.pop_back();
        }
    };
}
