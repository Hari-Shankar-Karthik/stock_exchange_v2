#pragma once

// Owns an OrderBook and the two queues it publishes to.
//
// The queues are bounded (EVENT_BUFFER_SIZE) and OrderBook::publishTrade() silently drops events when
// they are full, so the harness drains them *outside* the timed region. Without that, every fill after
// the first EVENT_BUFFER_SIZE would take the cheap "queue full" path and the numbers would be fiction.
//
// Note: in this single-threaded setup the queue cache lines stay hot in this core's L1. In the real
// engine a consumer on another core pulls those lines away, so push() there costs a cache-line transfer
// that this benchmark does not see. That is a property of the pipeline, not of process(), and belongs in
// a separate cross-thread benchmark.

#include <memory>

#include "book/order_book.hpp"
#include "core/trade_event.hpp"
#include "helper/types.hpp"

namespace exchange::bench
{
    using book::OrderBook;
    using core::TradeEvent;
    using helper::TradeQueue;

    class BookHarness
    {
    public:
        BookHarness()
            : tradeEvents(std::make_unique<TradeQueue>()),
              marketData(std::make_unique<TradeQueue>())
        {
            reset();
        }

        // Fresh, empty book. Destroy first so the new slabs can reuse the old memory.
        void reset()
        {
            book.reset();
            drain();
            book = std::make_unique<OrderBook>(*tradeEvents, *marketData);
        }

        OrderBook &operator*() noexcept { return *book; }
        OrderBook *operator->() noexcept { return book.get(); }

        void drain() noexcept
        {
            TradeEvent e;
            while (tradeEvents->pop(e))
            {
            }
            while (marketData->pop(e))
            {
            }
        }

        TradeQueue &trades() noexcept { return *tradeEvents; }

    private:
        std::unique_ptr<TradeQueue> tradeEvents;
        std::unique_ptr<TradeQueue> marketData;
        std::unique_ptr<OrderBook> book;
    };
}
