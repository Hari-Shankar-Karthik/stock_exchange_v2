#pragma once

// The real engine's book storage, parameterised on the two design choices under test:
//
//   Layout   Shared  : one resting-order allocator for all symbols (what MatchingEngine does today)
//            PerBook : one allocator per symbol, each the full MAX_RESTING_ORDERS
//                      (the capacity needed to survive a skewed symbol; memory is N times larger)
//   Dispatch Array        : books in a contiguous array indexed by symbolId
//            UnorderedMap : std::unordered_map<SymbolId, CacheAligned<OrderBook>> (what MatchingEngine does today)
//
// The books, allocators and OrderBook::process() are the production code; only the wiring differs. The
// publish handler is supplied by the caller, as MatchingEngine supplies its lambda.

#include <cstddef>
#include <memory>
#include <unordered_map>

#include "book/order_book.hpp"
#include "book/resting_order.hpp"
#include "core/constants.hpp"
#include "core/order.hpp"
#include "core/types.hpp"
#include "utils/cache_aligned.hpp"
#include "utils/slab_allocator.hpp"

namespace exchange::bench::multi
{
    enum class Layout
    {
        Shared,
        PerBook,
    };

    enum class Dispatch
    {
        Array,
        UnorderedMap,
    };

    template <Layout L, Dispatch D>
    class EngineUnderTest
    {
    public:
        explicit EngineUnderTest(std::size_t symbols)
        {
            if constexpr (L == Layout::Shared)
            {
                shared_ = std::make_unique<Alloc>();
            }
            else
            {
                perBook_ = std::make_unique<Alloc[]>(symbols);
            }

            if constexpr (D == Dispatch::Array)
            {
                array_ = std::make_unique<AlignedBook[]>(symbols);
            }
            else
            {
                for (core::SymbolId id = 0; id < symbols; ++id)
                {
                    map_.try_emplace(id);
                }
            }
        }

        template <typename Handler>
        void process(const core::Order &o, Handler &handler) noexcept
        {
            book(o.symbolId).process(o, allocator(o.symbolId), handler);
        }

    private:
        using Alloc = utils::SlabAllocator<book::AlignedRestingOrder, core::MAX_RESTING_ORDERS>;
        using AlignedBook = utils::CacheAligned<book::OrderBook>;

        std::unique_ptr<Alloc> shared_;
        std::unique_ptr<Alloc[]> perBook_;
        std::unique_ptr<AlignedBook[]> array_;
        std::unordered_map<core::SymbolId, AlignedBook> map_;

        Alloc &allocator(core::SymbolId id) noexcept
        {
            if constexpr (L == Layout::Shared)
            {
                return *shared_;
            }
            else
            {
                return perBook_[id];
            }
        }

        AlignedBook &book(core::SymbolId id) noexcept
        {
            if constexpr (D == Dispatch::Array)
            {
                return array_[id];
            }
            else
            {
                return map_[id];
            }
        }
    };
}
