#pragma once

#include "core/order.hpp"
#include "core/types.hpp"
#include "utils/cache_aligned.hpp"

namespace exchange::book
{
    using core::ClientId;
    using core::Order;
    using core::Quantity;
    using utils::CacheAligned;

    struct RestingOrder
    {
        RestingOrder(Order _o) noexcept : o(_o), prev(nullptr), next(nullptr) {}

        Order o;
        RestingOrder *prev;
        RestingOrder *next;
    };

    using AlignedRestingOrder = CacheAligned<RestingOrder>;

    static_assert(std::is_nothrow_constructible_v<RestingOrder, Order>);
    static_assert(std::is_trivially_destructible_v<RestingOrder>);
    static_assert(sizeof(AlignedRestingOrder) <= 64U, "Resting order does not fit in a cache line");
}