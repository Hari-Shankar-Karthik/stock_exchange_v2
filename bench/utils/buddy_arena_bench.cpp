#include <benchmark/benchmark.h>

#include "utils/buddy_allocator.hpp"

constexpr static std::size_t N = 1ULL << 15;
using Arena = exchange::utils::BuddyArena<N>;

// static void BM_BuddyArenaTypicalWorkload(benchmark::State &s);

static void BM_BuddyArenaWorstCaseWorkload(benchmark::State &s)
{
    Arena a;

    for (auto _ : s)
    {
        auto ptr = a.allocate(1);
        benchmark::DoNotOptimize(ptr);
        a.deallocate(ptr, 1);
    }
}

BENCHMARK(BM_BuddyArenaWorstCaseWorkload);
