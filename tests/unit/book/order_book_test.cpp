#include <gtest/gtest.h>

#include "book/order_book.hpp"
#include "core/constants.hpp"
#include "core/order.hpp"
#include "core/trade_event.hpp"
#include "helper/types.hpp"
#include "utils/slab_allocator.hpp"

using exchange::book::AlignedRestingOrder;
using exchange::book::OrderBook;
using exchange::core::ClientId;
using exchange::core::ExecutionId;
using exchange::core::MAX_RESTING_ORDERS;
using exchange::core::Order;
using exchange::core::OrderId;
using exchange::core::OrderType;
using exchange::core::Price;
using exchange::core::Quantity;
using exchange::core::SequenceNumber;
using exchange::core::Side;
using exchange::core::SymbolId;
using exchange::core::TradeEvent;
using exchange::helper::TradeQueue;
using exchange::utils::SlabAllocator;

struct OrderBookTest : public ::testing::Test
{
    static constexpr SymbolId SYMBOL = 0;

    void processLimitOrder(Side side, Quantity quantity, OrderId orderId, SequenceNumber seqNum, ClientId clientId, Price price)
    {
        process(Order{SYMBOL, OrderType::LIMIT, side, quantity, orderId, seqNum, clientId, price});
    }

    void cancelOrder(OrderId orderId, SequenceNumber seqNum, ClientId clientId)
    {
        // side, quantity and price are irrelevant for CANCEL
        process(Order{SYMBOL, OrderType::CANCEL, Side::BUY, 0, orderId, seqNum, clientId, 0});
    }

    void process(const Order &o)
    {
        book.process(
            o,
            restingOrderAllocator,
            [this](const ClientId buyerId, const ClientId sellerId, const Price price, const Quantity quantity)
            {
                tradeEvents.push(TradeEvent{++currExecId, buyerId, sellerId, price, quantity});
            });
    }

    ExecutionId currExecId{0};
    TradeQueue tradeEvents;
    SlabAllocator<AlignedRestingOrder, MAX_RESTING_ORDERS> restingOrderAllocator;
    OrderBook book;
};

TEST_F(OrderBookTest, CrossingSellFillsRestingBuy)
{
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    processLimitOrder(Side::SELL, 10, 2, 2, 2, 99);

    TradeEvent e;
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 1);
    EXPECT_EQ(e.sellerId, 2);
    EXPECT_EQ(e.price, 100);
    EXPECT_EQ(e.quantity, 10);
}

TEST_F(OrderBookTest, CrossingBuyFillsRestingSell)
{
    processLimitOrder(Side::SELL, 10, 1, 1, 1, 100);
    processLimitOrder(Side::BUY, 10, 2, 2, 2, 101);

    TradeEvent e;
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 2);
    EXPECT_EQ(e.sellerId, 1);
    EXPECT_EQ(e.price, 100);
    EXPECT_EQ(e.quantity, 10);
}

TEST_F(OrderBookTest, CrossingSellFillsMultipleRestingBuys)
{
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    processLimitOrder(Side::BUY, 20, 2, 2, 2, 100);
    processLimitOrder(Side::BUY, 30, 3, 3, 3, 100);
    processLimitOrder(Side::SELL, 60, 4, 4, 4, 99);

    TradeEvent e;

    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 1);
    EXPECT_EQ(e.sellerId, 4);
    EXPECT_EQ(e.price, 100);
    EXPECT_EQ(e.quantity, 10);

    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 2);
    EXPECT_EQ(e.sellerId, 4);
    EXPECT_EQ(e.price, 100);
    EXPECT_EQ(e.quantity, 20);

    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 3);
    EXPECT_EQ(e.sellerId, 4);
    EXPECT_EQ(e.price, 100);
    EXPECT_EQ(e.quantity, 30);
}

TEST_F(OrderBookTest, CrossingBuyFillsMultipleRestingSells)
{
    processLimitOrder(Side::SELL, 10, 1, 1, 1, 100);
    processLimitOrder(Side::SELL, 20, 2, 2, 2, 100);
    processLimitOrder(Side::SELL, 30, 3, 3, 3, 100);
    processLimitOrder(Side::BUY, 60, 4, 4, 4, 101);

    TradeEvent e;

    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 4);
    EXPECT_EQ(e.sellerId, 1);
    EXPECT_EQ(e.price, 100);
    EXPECT_EQ(e.quantity, 10);

    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 4);
    EXPECT_EQ(e.sellerId, 2);
    EXPECT_EQ(e.price, 100);
    EXPECT_EQ(e.quantity, 20);

    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 4);
    EXPECT_EQ(e.sellerId, 3);
    EXPECT_EQ(e.price, 100);
    EXPECT_EQ(e.quantity, 30);
}

TEST_F(OrderBookTest, SpilloverSellRestsOnBook)
{
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    processLimitOrder(Side::SELL, 20, 2, 2, 2, 99);
    processLimitOrder(Side::BUY, 10, 3, 3, 3, 100);

    TradeEvent e;

    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 1);
    EXPECT_EQ(e.sellerId, 2);
    EXPECT_EQ(e.price, 100);
    EXPECT_EQ(e.quantity, 10);

    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 3);
    EXPECT_EQ(e.sellerId, 2);
    EXPECT_EQ(e.price, 99);
    EXPECT_EQ(e.quantity, 10);
}

TEST_F(OrderBookTest, SpilloverBuyRestsOnBook)
{
    processLimitOrder(Side::SELL, 10, 1, 1, 1, 100);
    processLimitOrder(Side::BUY, 20, 2, 2, 2, 101);
    processLimitOrder(Side::SELL, 10, 3, 3, 3, 100);

    TradeEvent e;

    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 2);
    EXPECT_EQ(e.sellerId, 1);
    EXPECT_EQ(e.price, 100);
    EXPECT_EQ(e.quantity, 10);

    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 2);
    EXPECT_EQ(e.sellerId, 3);
    EXPECT_EQ(e.price, 101);
    EXPECT_EQ(e.quantity, 10);
}

TEST_F(OrderBookTest, PricePriorityAmongSells)
{
    processLimitOrder(Side::SELL, 10, 1, 1, 1, 101);
    processLimitOrder(Side::SELL, 10, 2, 2, 2, 100);
    processLimitOrder(Side::BUY, 10, 3, 3, 3, 101);

    TradeEvent e;
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 3);
    EXPECT_EQ(e.sellerId, 2);
    EXPECT_EQ(e.price, 100);
    EXPECT_EQ(e.quantity, 10);
}

TEST_F(OrderBookTest, PricePriorityAmongBuys)
{
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 99);
    processLimitOrder(Side::BUY, 10, 2, 2, 2, 100);
    processLimitOrder(Side::SELL, 10, 3, 3, 3, 99);

    TradeEvent e;
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 2);
    EXPECT_EQ(e.sellerId, 3);
    EXPECT_EQ(e.price, 100);
    EXPECT_EQ(e.quantity, 10);
}


TEST_F(OrderBookTest, CancelRemovesRestingBuy)
{
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    cancelOrder(1, 2, 1);
    processLimitOrder(Side::SELL, 10, 2, 3, 2, 100);

    TradeEvent e;
    EXPECT_FALSE(tradeEvents.pop(e));
}

TEST_F(OrderBookTest, CancelRemovesRestingSell)
{
    processLimitOrder(Side::SELL, 10, 1, 1, 1, 100);
    cancelOrder(1, 2, 1);
    processLimitOrder(Side::BUY, 10, 2, 3, 2, 100);

    TradeEvent e;
    EXPECT_FALSE(tradeEvents.pop(e));
}

TEST_F(OrderBookTest, CancelUnknownOrderIdIsNoOp)
{
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    cancelOrder(99, 2, 1);
    processLimitOrder(Side::SELL, 10, 2, 3, 2, 100);

    TradeEvent e;
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 1);
    EXPECT_EQ(e.sellerId, 2);
    EXPECT_EQ(e.quantity, 10);
}

TEST_F(OrderBookTest, CancelFromDifferentClientIsNoOp)
{
    // (clientId, orderId) is the key: client 2 cannot cancel client 1's order 1
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    cancelOrder(1, 2, 2);
    processLimitOrder(Side::SELL, 10, 1, 3, 3, 100);

    TradeEvent e;
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 1);
    EXPECT_EQ(e.sellerId, 3);
}

TEST_F(OrderBookTest, CancelAfterFullFillIsNoOp)
{
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    processLimitOrder(Side::SELL, 10, 1, 2, 2, 100);

    TradeEvent e;
    ASSERT_TRUE(tradeEvents.pop(e));

    cancelOrder(1, 3, 1); // already filled
    cancelOrder(1, 4, 2); // the aggressor never rested

    // Book is empty and still works
    processLimitOrder(Side::SELL, 10, 2, 5, 3, 100);
    EXPECT_FALSE(tradeEvents.pop(e));
    processLimitOrder(Side::BUY, 10, 2, 6, 4, 100);
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 4);
    EXPECT_EQ(e.sellerId, 3);
}

TEST_F(OrderBookTest, CancelAfterPartialFillRemovesRemainder)
{
    processLimitOrder(Side::BUY, 20, 1, 1, 1, 100);
    processLimitOrder(Side::SELL, 10, 1, 2, 2, 100);

    TradeEvent e;
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.quantity, 10);

    cancelOrder(1, 3, 1);
    processLimitOrder(Side::SELL, 10, 2, 4, 3, 100);
    EXPECT_FALSE(tradeEvents.pop(e));
}

TEST_F(OrderBookTest, DoubleCancelIsNoOp)
{
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    cancelOrder(1, 2, 1);
    cancelOrder(1, 3, 1);
    processLimitOrder(Side::SELL, 10, 2, 4, 2, 100);

    TradeEvent e;
    EXPECT_FALSE(tradeEvents.pop(e));
}

TEST_F(OrderBookTest, CancelMiddleOfQueuePreservesFifo)
{
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    processLimitOrder(Side::BUY, 10, 2, 2, 2, 100);
    processLimitOrder(Side::BUY, 10, 3, 3, 3, 100);
    cancelOrder(2, 4, 2);
    processLimitOrder(Side::SELL, 30, 4, 5, 4, 100);

    TradeEvent e;
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 1);
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 3);
    EXPECT_FALSE(tradeEvents.pop(e));
}

TEST_F(OrderBookTest, CancelHeadOfQueue)
{
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    processLimitOrder(Side::BUY, 10, 2, 2, 2, 100);
    processLimitOrder(Side::BUY, 10, 3, 3, 3, 100);
    cancelOrder(1, 4, 1);
    processLimitOrder(Side::SELL, 30, 4, 5, 4, 100);

    TradeEvent e;
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 2);
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 3);
    EXPECT_FALSE(tradeEvents.pop(e));
}

TEST_F(OrderBookTest, CancelTailOfQueue)
{
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    processLimitOrder(Side::BUY, 10, 2, 2, 2, 100);
    processLimitOrder(Side::BUY, 10, 3, 3, 3, 100);
    cancelOrder(3, 4, 3);
    processLimitOrder(Side::SELL, 30, 4, 5, 4, 100);

    TradeEvent e;
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 1);
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 2);
    EXPECT_FALSE(tradeEvents.pop(e));
}

TEST_F(OrderBookTest, CancelOnlyOrderAtLevelLeavesOtherLevelsIntact)
{
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    processLimitOrder(Side::BUY, 10, 2, 2, 2, 99);
    cancelOrder(1, 3, 1);
    processLimitOrder(Side::SELL, 10, 3, 4, 3, 99);

    TradeEvent e;
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 2);
    EXPECT_EQ(e.price, 99);
}

TEST_F(OrderBookTest, OrderIdCanBeReusedAfterCancel)
{
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    cancelOrder(1, 2, 1);
    processLimitOrder(Side::BUY, 5, 1, 3, 1, 101);
    processLimitOrder(Side::SELL, 5, 2, 4, 2, 101);

    TradeEvent e;
    ASSERT_TRUE(tradeEvents.pop(e));
    EXPECT_EQ(e.buyerId, 1);
    EXPECT_EQ(e.price, 101);
    EXPECT_EQ(e.quantity, 5);
}

TEST_F(OrderBookTest, CancelReleasesSlabSlot)
{
    // Rest then cancel more orders than the slab holds. Fails until cancel deallocates.
    for (OrderId i = 1; i <= MAX_RESTING_ORDERS + 1; ++i)
    {
        processLimitOrder(Side::BUY, 10, i, i, 1, 100);
        cancelOrder(i, i, 1);
    }
    processLimitOrder(Side::BUY, 10, 1, 1, 1, 100);
    processLimitOrder(Side::SELL, 10, 2, 2, 2, 100);

    TradeEvent e;
    EXPECT_TRUE(tradeEvents.pop(e));
}
