#pragma once

#include <unordered_map>

#include "book/resting_order.hpp"
#include "core/constants.hpp"
#include "core/order.hpp"
#include "core/types.hpp"
#include "book/order_book.hpp"
#include "helper/types.hpp"
#include "sync/sync_variables.hpp"
#include "utils/cache_aligned.hpp"
#include "utils/slab_allocator.hpp"

namespace exchange::matching
{
    using namespace helper;
    using book::AlignedRestingOrder;
    using book::OrderBook;
    using core::ClientId;
    using core::MAX_RESTING_ORDERS;
    using core::NUM_SYMBOLS;
    using core::Price;
    using core::Quantity;
    using core::SymbolId;
    using sync::isIncomingClosed;
    using sync::isProcessingClosed;
    using utils::CacheAligned;
    using utils::SlabAllocator;

    class MatchingEngine
    {
    public:
        MatchingEngine(OrderQueue &_incoming, ReplayLog &_log, TradeQueue &_tradeEvents, TradeQueue &_marketData) noexcept
            : incoming(_incoming), log(_log), tradeEvents(_tradeEvents), marketData(_marketData)
        {
            for (SymbolId symbolId = 0; symbolId < NUM_SYMBOLS; ++symbolId)
            {
                orderBooks.try_emplace(symbolId);
            }
        }

        void run() noexcept
        {
            AlignedOrder o;
            while (!isIncomingClosed.load(std::memory_order_acquire))
            {
                if (!incoming.pop(o))
                {
                    continue;
                }

                // TODO: Pre-trade risk/other checks?

                // sequence it
                o.sequenceNumber = ++currSequenceNumber;

                // log it
                log.push(o);

                // process it (the validity of symbolId has already been checked above)
                orderBooks[o.symbolId].process(
                    o,
                    restingOrderAllocator,
                    [this](const ClientId buyerId, const ClientId sellerId, const Price price, const Quantity quantity)
                    {
                        TradeEvent e{++currExecId, buyerId, sellerId, price, quantity};
                        tradeEvents.push(e);
                        marketData.push(e);
                    });
            }

            isProcessingClosed.store(true, std::memory_order_release);
        }

    private:
        OrderQueue &incoming;
        ReplayLog &log;

        // Events go to individual fill reports, market data is broadcast to all subscribers
        std::uint64_t currExecId{0};
        TradeQueue &tradeEvents;
        TradeQueue &marketData;

        std::uint64_t currSequenceNumber{0};

        using AlignedOrderBook = CacheAligned<OrderBook>;
        std::unordered_map<SymbolId, AlignedOrderBook> orderBooks;

        // A common allocator across symbols for lean books and better cache locality
        SlabAllocator<AlignedRestingOrder, MAX_RESTING_ORDERS> restingOrderAllocator;
    };
}