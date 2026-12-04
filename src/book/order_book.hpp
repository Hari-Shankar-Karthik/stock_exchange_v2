#pragma once

#include <map>
#include <unordered_map>

#include "book/price_level.hpp"
#include "book/resting_order.hpp"
#include "core/constants.hpp"
#include "core/types.hpp"
#include "helper/types.hpp"
#include "utils/cache_aligned.hpp"
#include "utils/pair_hash.hpp"
#include "utils/slab_allocator.hpp"

namespace exchange::book
{
    using namespace helper;
    using core::ExecutionId;
    using core::MAX_LEVELS;
    using core::MAX_RESTING_ORDERS;
    using core::OrderId;
    using core::OrderType;
    using core::Price;
    using core::Side;
    using utils::CacheAligned;
    using utils::SlabAllocator;

    class OrderBook
    {
    public:
        OrderBook(TradeQueue &_tradeEvents, TradeQueue &_marketData) noexcept
            : tradeEvents(_tradeEvents), marketData(_marketData)
        {
        }

        // TODO: Clean and speed this code up
        void process(Order o) noexcept
        {
            // std::cerr << "[ENGINE] Processing " << o << std::endl;
            if (o.orderType == OrderType::CANCEL)
            {
                const auto key = std::make_pair(o.clientId, o.orderId);

                // It's possible that the order got traded before the cancel came through
                auto it = activeOrders.find(key);
                if (it != activeOrders.end())
                {
                    RestingOrder *ptr = it->second;
                    const Side side = ptr->o.side;
                    const Price price = ptr->o.price;
                    activeOrders.erase(it);

                    if (side == Side::BUY)
                    {
                        bidHalf[price].erase(ptr);
                        if (bidHalf[price].empty())
                        {
                            bidHalf.erase(price);
                        }
                    }
                    else if (side == Side::SELL)
                    {
                        askHalf[price].erase(ptr);
                        if (askHalf[price].empty())
                        {
                            askHalf.erase(price);
                        }
                    }

                    restingOrderAllocator.deallocate(static_cast<AlignedRestingOrder *>(ptr), 1);
                }
            }
            else if (o.side == Side::BUY)
            {
                if (o.orderType == OrderType::MARKET)
                {
                    o.price = INT64_MAX;
                }
                for (auto it = askHalf.begin(); it != askHalf.end() && it->first <= o.price && o.quantity;)
                {
                    PriceLevel &priceLevel = it->second;
                    while (!priceLevel.empty() && o.quantity)
                    {
                        RestingOrder *head = priceLevel.head();
                        if (o.quantity >= head->o.quantity)
                        {
                            publishTrade(o.clientId, head->o.clientId, it->first, head->o.quantity);
                            o.quantity -= head->o.quantity;
                            priceLevel.erase(head);
                            activeOrders.erase({head->o.clientId, head->o.orderId});
                            restingOrderAllocator.deallocate(static_cast<AlignedRestingOrder *>(head), 1);
                        }
                        else
                        {
                            publishTrade(o.clientId, head->o.clientId, it->first, o.quantity);
                            head->o.quantity -= o.quantity;
                            o.quantity = 0;
                        }
                    }

                    if (!priceLevel.empty())
                    {
                        break;
                    }
                    it = askHalf.erase(it);
                }

                if (o.quantity && o.orderType == OrderType::LIMIT)
                {
                    RestingOrder *ptr = restingOrderAllocator.allocate(1);
                    std::construct_at(ptr, o);
                    bidHalf[o.price].insert(ptr);
                    activeOrders[{o.clientId, o.orderId}] = ptr;
                }
            }
            else if (o.side == Side::SELL)
            {
                if (o.orderType == OrderType::MARKET)
                {
                    o.price = INT64_MIN;
                }
                for (auto it = bidHalf.begin(); it != bidHalf.end() && it->first >= o.price && o.quantity;)
                {
                    PriceLevel &priceLevel = it->second;
                    while (!priceLevel.empty() && o.quantity)
                    {
                        RestingOrder *head = priceLevel.head();
                        if (o.quantity >= head->o.quantity)
                        {
                            publishTrade(head->o.clientId, o.clientId, it->first, head->o.quantity);
                            o.quantity -= head->o.quantity;
                            priceLevel.erase(head);
                            activeOrders.erase({head->o.clientId, head->o.orderId});
                            restingOrderAllocator.deallocate(static_cast<AlignedRestingOrder *>(head), 1);
                        }
                        else
                        {
                            publishTrade(head->o.clientId, o.clientId, it->first, o.quantity);
                            head->o.quantity -= o.quantity;
                            o.quantity = 0;
                        }
                    }

                    if (!priceLevel.empty())
                    {
                        break;
                    }
                    it = bidHalf.erase(it);
                }

                if (o.quantity && o.orderType == OrderType::LIMIT)
                {
                    RestingOrder *ptr = restingOrderAllocator.allocate(1);
                    std::construct_at(ptr, o);
                    askHalf[o.price].insert(ptr);
                    activeOrders[{o.clientId, o.orderId}] = ptr;
                }
            }
        }

    private:
        // Events represent individual fill reports, market data is broadcast to all subscribers
        ExecutionId currExecId{0};
        TradeQueue &tradeEvents;
        TradeQueue &marketData;

        using Level = std::pair<const Price, PriceLevel>;
        using LevelAlloc = SlabAllocator<Level, MAX_LEVELS>;

        template <typename Compare>
        using LevelMap = std::map<Price, PriceLevel, Compare, LevelAlloc>;

        // TODO: [META] Maybe both maps should share an allocator? Better cache locality?
        LevelMap<std::less<Price>> askHalf;
        LevelMap<std::greater<Price>> bidHalf;

        template <typename K, typename V, std::size_t N, typename Hash = std::hash<K>>
        using SlabUnorderedMap = std::unordered_map<K, V, Hash, std::equal_to<K>, SlabAllocator<std::pair<const K, V>, N>>;

        // TODO: [FUTURE] Have a common allocator across symbols for better cache locality.
        SlabAllocator<AlignedRestingOrder, MAX_RESTING_ORDERS> restingOrderAllocator;

        SlabUnorderedMap<std::pair<ClientId, OrderId>, RestingOrder *, MAX_RESTING_ORDERS, PairHash> activeOrders;

        void publishTrade(const ClientId buyerId, const ClientId sellerId, const Price price, const Quantity quantity) noexcept
        {
            TradeEvent e{++currExecId, buyerId, sellerId, price, quantity};
            tradeEvents.push(e);
            marketData.push(e);
        }
    };
}