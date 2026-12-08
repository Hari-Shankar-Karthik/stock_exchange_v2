#pragma once

#include <iostream>
#include <type_traits>

#include "core/types.hpp"
#include "utils/cache_aligned.hpp"

namespace exchange::core
{
    struct Order
    {
        SymbolId symbolId;
        OrderType orderType;
        Side side;                     // irrelevant for CANCEL orders
        Quantity quantity;             // irrelevant for CANCEL orders
        OrderId orderId;               // set by the client - used to cancel/modify orders
        SequenceNumber sequenceNumber; // set by the exchange
        ClientId clientId;             // set by the exchange
        Price price;                   // only relevant for LIMIT orders
    };

    using utils::CacheAligned;
    using AlignedOrder = CacheAligned<Order>;

    inline std::ostream &operator<<(std::ostream &os, const Order &o)
    {
        os << "Order(symbolId=" << o.symbolId
           << ", orderType=" << o.orderType
           << ", side=" << o.side
           << ", quantity=" << o.quantity
           << ", orderId=" << o.orderId
           << ", sequenceNumber=" << o.sequenceNumber
           << ", clientId=" << o.clientId
           << ", price=" << o.price << ")";

        return os;
    }

    static_assert(std::is_trivially_default_constructible_v<Order>);
    static_assert(std::is_standard_layout_v<Order>);
    static_assert(std::is_trivially_copyable_v<Order>);
    static_assert(sizeof(AlignedOrder) == alignof(AlignedOrder), "Order may straddle cache lines");
    static_assert(sizeof(AlignedOrder) <= 64U, "Order does not fit in a cache line");
}