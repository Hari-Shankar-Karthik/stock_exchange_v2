#pragma once

#include <cstddef>

#include "core/types.hpp"

namespace exchange::core
{
    constexpr std::size_t INCOMING_BUFFER_SIZE = 1 << 10; // 1 << 20
    constexpr std::size_t EVENT_BUFFER_SIZE = 1 << 10;    // 1 << 20

    // The capacities can be overridden at compile time (-DEXCHANGE_MAX_LEVELS=... -DEXCHANGE_MAX_RESTING_ORDERS=...),
    // so benchmarks can size the books beyond the CPU caches without touching the defaults used by everything else.
#ifndef EXCHANGE_MAX_LEVELS
#define EXCHANGE_MAX_LEVELS (1 << 10)
#endif
#ifndef EXCHANGE_MAX_RESTING_ORDERS
#define EXCHANGE_MAX_RESTING_ORDERS (1 << 10)
#endif

    constexpr std::size_t MAX_LEVELS = EXCHANGE_MAX_LEVELS;                 // 10'000
    constexpr std::size_t MAX_RESTING_ORDERS = EXCHANGE_MAX_RESTING_ORDERS; // 100'000'000

    constexpr std::size_t MAX_CLIENTS = 8; // TODO: Review this number
    // constexpr std::size_t MAX_QUEUED_EVENTS = 16; // TODO: Review this number

    constexpr std::uint64_t PAGE_SIZE_BYTES = 4096;
    static_assert(!(PAGE_SIZE_BYTES & (PAGE_SIZE_BYTES - 1)), "Page size should be a power of 2");

    constexpr std::uint64_t REPLAY_LOG_PAGES = 2;

    constexpr SymbolId NUM_SYMBOLS = 4;
}