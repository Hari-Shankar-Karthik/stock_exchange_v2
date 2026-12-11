#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "utils/buddy_allocator.hpp"

using exchange::utils::BuddyAllocator;
using exchange::utils::BuddyArena;

namespace
{
    // Small arena so exhaustion / full coalescing can be checked exactly.
    // Every size below is derived from the arena's minimum block, so the tests don't depend on the slot layout.
    constexpr std::size_t N = 2048;

    using Arena = BuddyArena<N>;

    constexpr std::size_t MIN_BLOCK = Arena::MIN_BLOCK;
    constexpr std::size_t MIN_BLOCKS = N / MIN_BLOCK;

    // The mixed-size tests (cycles, random stress) need room for several multi-block requests at once.
    static_assert(MIN_BLOCKS >= 32, "Arena too small relative to MIN_BLOCK for these tests");

    std::size_t blockSize(const std::size_t requested)
    {
        return std::max(std::bit_ceil(requested), MIN_BLOCK);
    }

    // Allocates `size` bytes until the arena runs dry. The cap guards against an allocator that never says no.
    std::vector<std::byte *> drain(Arena &a, const std::size_t size)
    {
        std::vector<std::byte *> blocks;
        for (std::size_t i = 0; i <= N; ++i)
        {
            std::byte *p = a.allocate(size);
            if (!p)
            {
                break;
            }
            blocks.push_back(p);
        }
        return blocks;
    }

    // Takes every minimum block of a fresh arena, sorted by address so blocks[i] is the i-th slot.
    std::vector<std::byte *> takeAllMinBlocks(Arena &a)
    {
        auto blocks = drain(a, MIN_BLOCK);
        std::sort(blocks.begin(), blocks.end());
        return blocks;
    }

    void freeAll(Arena &a, const std::vector<std::byte *> &blocks, const std::size_t size)
    {
        for (std::byte *p : blocks)
        {
            a.deallocate(p, size);
        }
    }

    void fill(std::byte *p, const std::size_t size, const unsigned char tag)
    {
        std::memset(p, tag, size);
    }

    bool holds(const std::byte *p, const std::size_t size, const unsigned char tag)
    {
        return std::all_of(p, p + size, [tag](const std::byte b)
                           { return b == static_cast<std::byte>(tag); });
    }

    // After everything is freed the whole arena must be one block again.
    void expectWholeArenaFree(Arena &a)
    {
        std::byte *p = a.allocate(N);
        EXPECT_NE(p, nullptr) << "arena did not coalesce back into a single block";
        if (p)
        {
            a.deallocate(p, N);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// A. Basics
// ---------------------------------------------------------------------------------------------

TEST(BuddyArena, ReturnsWordAlignedNonNullPointers)
{
    Arena a;
    for (std::size_t size : {std::size_t{1}, MIN_BLOCK, MIN_BLOCK + 1, N / 2})
    {
        std::byte *p = a.allocate(size);
        ASSERT_NE(p, nullptr);
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(p) % alignof(void *), 0u);
        a.deallocate(p, size);
    }
}

TEST(BuddyArena, HandsOutDistinctBlocksUntilExhausted)
{
    Arena a;
    std::vector<std::byte *> blocks = drain(a, MIN_BLOCK);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);

    std::sort(blocks.begin(), blocks.end());
    EXPECT_EQ(std::adjacent_find(blocks.begin(), blocks.end()), blocks.end()) << "block handed out twice";
    EXPECT_EQ(a.allocate(MIN_BLOCK), nullptr);
}

TEST(BuddyArena, BlocksTileTheArenaContiguously)
{
    Arena a;
    auto blocks = takeAllMinBlocks(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);
    for (std::size_t i = 1; i < blocks.size(); ++i)
    {
        EXPECT_EQ(blocks[i] - blocks[i - 1], static_cast<std::ptrdiff_t>(MIN_BLOCK));
    }
}

TEST(BuddyArena, ReusesFreedBlock)
{
    Arena a;
    auto blocks = takeAllMinBlocks(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);

    a.deallocate(blocks[7], MIN_BLOCK);
    EXPECT_EQ(a.allocate(MIN_BLOCK), blocks[7]);
    EXPECT_EQ(a.allocate(MIN_BLOCK), nullptr);
}

TEST(BuddyArena, OversizedRequestFailsAndArenaStaysUsable)
{
    Arena a;
    EXPECT_EQ(a.allocate(N + 1), nullptr);
    EXPECT_EQ(a.allocate(N * 4), nullptr);
    expectWholeArenaFree(a);
}

TEST(BuddyArena, WholeArenaAsOneBlock)
{
    Arena a;
    std::byte *whole = a.allocate(N);
    ASSERT_NE(whole, nullptr);
    EXPECT_EQ(a.allocate(N), nullptr);
    EXPECT_EQ(a.allocate(MIN_BLOCK), nullptr);

    a.deallocate(whole, N);
    EXPECT_NE(a.allocate(N), nullptr);
}

// ---------------------------------------------------------------------------------------------
// B. Size rounding
// ---------------------------------------------------------------------------------------------

TEST(BuddyArena, SizesUpToMinBlockConsumeOneMinBlock)
{
    for (std::size_t size : {std::size_t{1}, MIN_BLOCK / 2, MIN_BLOCK - 1, MIN_BLOCK})
    {
        SCOPED_TRACE(size);
        Arena a;
        EXPECT_EQ(drain(a, size).size(), MIN_BLOCKS);
    }
}

TEST(BuddyArena, NonPowerOfTwoSizesRoundUp)
{
    // For every block size: an exact power stays put, anything just above it or between powers rounds up.
    for (std::size_t size = MIN_BLOCK; size < N; size <<= 1)
    {
        const std::pair<std::size_t, std::size_t> cases[] = {
            {size, size}, {size + 1, 2 * size}, {size + size / 2, 2 * size}};
        for (const auto &[requested, rounded] : cases)
        {
            SCOPED_TRACE(requested);
            Arena a;
            EXPECT_EQ(drain(a, requested).size(), N / rounded);
        }
    }
}

TEST(BuddyArena, DeallocateRoundsLikeAllocate)
{
    for (std::size_t size : {std::size_t{1}, MIN_BLOCK + 1, 2 * MIN_BLOCK + 1, 3 * MIN_BLOCK, N / 4 + 1, N / 2 + 1})
    {
        SCOPED_TRACE(size);
        Arena a;
        std::byte *p = a.allocate(size);
        ASSERT_NE(p, nullptr);
        a.deallocate(p, size);
        expectWholeArenaFree(a);
    }
}

// ---------------------------------------------------------------------------------------------
// C. Splitting
// ---------------------------------------------------------------------------------------------

TEST(BuddyArena, SplitLeavesEveryBuddyUsable)
{
    Arena a;
    ASSERT_NE(a.allocate(MIN_BLOCK), nullptr);

    // What is left is exactly MIN_BLOCK + 2 * MIN_BLOCK + ... + N / 2 bytes, one block of each size.
    for (std::size_t size = MIN_BLOCK; size < N; size <<= 1)
    {
        EXPECT_NE(a.allocate(size), nullptr) << "missing split remainder of size " << size;
    }
    EXPECT_EQ(a.allocate(MIN_BLOCK), nullptr);
}

TEST(BuddyArena, BlocksAreNaturallyAligned)
{
    Arena a;
    std::byte *base = a.allocate(N);
    ASSERT_NE(base, nullptr);
    a.deallocate(base, N);

    for (std::size_t size = MIN_BLOCK; size < N; size <<= 1)
    {
        SCOPED_TRACE(size);
        auto blocks = drain(a, size);
        ASSERT_EQ(blocks.size(), N / size);
        for (std::byte *p : blocks)
        {
            const auto offset = static_cast<std::size_t>(p - base);
            EXPECT_LT(offset, N);
            EXPECT_EQ(offset % size, 0u);
        }
        freeAll(a, blocks, size);
    }
}

// ---------------------------------------------------------------------------------------------
// D. Merging
// ---------------------------------------------------------------------------------------------

TEST(BuddyArena, CoalescesWhenFreedForward)
{
    Arena a;
    auto blocks = takeAllMinBlocks(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);
    freeAll(a, blocks, MIN_BLOCK);
    expectWholeArenaFree(a);
}

TEST(BuddyArena, CoalescesWhenFreedInReverse)
{
    Arena a;
    auto blocks = takeAllMinBlocks(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);
    std::reverse(blocks.begin(), blocks.end());
    freeAll(a, blocks, MIN_BLOCK);
    expectWholeArenaFree(a);
}

TEST(BuddyArena, CoalescesWhenFreedShuffled)
{
    for (unsigned seed = 0; seed < 8; ++seed)
    {
        SCOPED_TRACE(seed);
        Arena a;
        auto blocks = takeAllMinBlocks(a);
        ASSERT_EQ(blocks.size(), MIN_BLOCKS);
        std::mt19937 rng(seed);
        std::shuffle(blocks.begin(), blocks.end(), rng);
        freeAll(a, blocks, MIN_BLOCK);
        expectWholeArenaFree(a);
    }
}

TEST(BuddyArena, BuddiesMergeIntoParent)
{
    Arena a;
    auto blocks = takeAllMinBlocks(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);

    a.deallocate(blocks[0], MIN_BLOCK);
    a.deallocate(blocks[1], MIN_BLOCK);
    EXPECT_EQ(a.allocate(2 * MIN_BLOCK), blocks[0]);
}

TEST(BuddyArena, BuddiesMergeWhenUpperIsFreedFirst)
{
    Arena a;
    auto blocks = takeAllMinBlocks(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);

    a.deallocate(blocks[1], MIN_BLOCK);
    a.deallocate(blocks[0], MIN_BLOCK);
    EXPECT_EQ(a.allocate(2 * MIN_BLOCK), blocks[0]);
}

TEST(BuddyArena, BuddiesInUpperHalfMerge)
{
    // Blocks 2 and 3 are buddies; the merged block must start at 2, not at 3 or beyond.
    Arena a;
    auto blocks = takeAllMinBlocks(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);

    a.deallocate(blocks[3], MIN_BLOCK);
    a.deallocate(blocks[2], MIN_BLOCK);
    EXPECT_EQ(a.allocate(2 * MIN_BLOCK), blocks[2]);
}

TEST(BuddyArena, NonBuddyNeighboursDoNotMerge)
{
    // Blocks 1 and 2 are adjacent but belong to different parents.
    Arena a;
    auto blocks = takeAllMinBlocks(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);

    a.deallocate(blocks[1], MIN_BLOCK);
    a.deallocate(blocks[2], MIN_BLOCK);
    EXPECT_EQ(a.allocate(2 * MIN_BLOCK), nullptr);

    std::set<std::byte *> got{a.allocate(MIN_BLOCK), a.allocate(MIN_BLOCK)};
    EXPECT_EQ(got, (std::set<std::byte *>{blocks[1], blocks[2]}));
    EXPECT_EQ(a.allocate(MIN_BLOCK), nullptr);
}

TEST(BuddyArena, MergeCascadesUpThroughLevels)
{
    Arena a;
    auto blocks = takeAllMinBlocks(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);

    // Free blocks 0..3 in a scrambled order: two pair merges, then one merge into a 4-block parent.
    for (std::size_t i : {2u, 0u, 3u, 1u})
    {
        a.deallocate(blocks[i], MIN_BLOCK);
    }
    EXPECT_EQ(a.allocate(4 * MIN_BLOCK), blocks[0]);
}

TEST(BuddyArena, PartialCoalesceStopsAtLiveBuddy)
{
    Arena a;
    auto blocks = takeAllMinBlocks(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);

    // 0, 1 and 2 are free; 3 is live, so 0..3 must not become one 4 * MIN_BLOCK block.
    for (std::size_t i : {0u, 1u, 2u})
    {
        a.deallocate(blocks[i], MIN_BLOCK);
    }
    EXPECT_EQ(a.allocate(4 * MIN_BLOCK), nullptr);
    EXPECT_EQ(a.allocate(2 * MIN_BLOCK), blocks[0]);
    EXPECT_EQ(a.allocate(MIN_BLOCK), blocks[2]);
    EXPECT_EQ(a.allocate(MIN_BLOCK), nullptr);
}

TEST(BuddyArena, FragmentationThenRecovery)
{
    Arena a;
    auto blocks = takeAllMinBlocks(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);

    // Free every other block: half the arena is free but nothing bigger than MIN_BLOCK fits.
    for (std::size_t i = 0; i < blocks.size(); i += 2)
    {
        a.deallocate(blocks[i], MIN_BLOCK);
    }
    EXPECT_EQ(a.allocate(2 * MIN_BLOCK), nullptr);

    for (std::size_t i = 1; i < blocks.size(); i += 2)
    {
        a.deallocate(blocks[i], MIN_BLOCK);
    }
    EXPECT_NE(a.allocate(2 * MIN_BLOCK), nullptr);
    EXPECT_NE(a.allocate(N / 2), nullptr);
}

// ---------------------------------------------------------------------------------------------
// E. Mixed sizes, different orders
// ---------------------------------------------------------------------------------------------

namespace
{
    // MIN_BLOCK, MIN_BLOCK, 2 * MIN_BLOCK, ..., N / 2: these add up to exactly N, so every allocation order must
    // fit without failures. Sorted ascending, so next_permutation visits every order.
    std::vector<std::size_t> makeExactFit()
    {
        std::vector<std::size_t> sizes{MIN_BLOCK};
        for (std::size_t size = MIN_BLOCK; size < N; size <<= 1)
        {
            sizes.push_back(size);
        }
        return sizes;
    }

    const std::vector<std::size_t> EXACT_FIT = makeExactFit();
}

TEST(BuddyArena, ExactFitSucceedsInEveryAllocationOrder)
{
    Arena a;
    std::vector<std::size_t> sizes = EXACT_FIT; // sorted ascending, so next_permutation visits every order
    do
    {
        std::vector<std::byte *> blocks;
        for (std::size_t i = 0; i < sizes.size(); ++i)
        {
            std::byte *p = a.allocate(sizes[i]);
            ASSERT_NE(p, nullptr) << "allocation " << i << " of size " << sizes[i] << " failed";
            fill(p, sizes[i], static_cast<unsigned char>(i + 1));
            blocks.push_back(p);
        }
        EXPECT_EQ(a.allocate(MIN_BLOCK), nullptr);

        // Nobody overwrote anybody else.
        for (std::size_t i = 0; i < sizes.size(); ++i)
        {
            ASSERT_TRUE(holds(blocks[i], sizes[i], static_cast<unsigned char>(i + 1)))
                << "block " << i << " of size " << sizes[i] << " was clobbered";
        }

        for (std::size_t i = 0; i < sizes.size(); ++i)
        {
            a.deallocate(blocks[i], sizes[i]);
        }
        expectWholeArenaFree(a);
        if (::testing::Test::HasFailure())
        {
            return;
        }
    } while (std::next_permutation(sizes.begin(), sizes.end()));
}

TEST(BuddyArena, ExactFitFreesCleanlyInEveryFreeOrder)
{
    Arena a;
    std::vector<std::size_t> order(EXACT_FIT.size());
    std::iota(order.begin(), order.end(), 0);
    do
    {
        // Allocate largest to smallest, free in the permuted order.
        std::vector<std::size_t> sizes(EXACT_FIT.rbegin(), EXACT_FIT.rend());
        std::vector<std::byte *> blocks;
        for (std::size_t size : sizes)
        {
            std::byte *p = a.allocate(size);
            ASSERT_NE(p, nullptr);
            blocks.push_back(p);
        }
        for (std::size_t i : order)
        {
            a.deallocate(blocks[i], sizes[i]);
        }
        expectWholeArenaFree(a);
        if (::testing::Test::HasFailure())
        {
            return;
        }
    } while (std::next_permutation(order.begin(), order.end()));
}

TEST(BuddyArena, AscendingSizesThenFreeLargestFirst)
{
    Arena a;
    std::vector<std::size_t> sizes;
    for (std::size_t size = MIN_BLOCK; size <= N / 4; size <<= 1)
    {
        sizes.push_back(size);
    }
    std::vector<std::byte *> blocks;
    for (std::size_t size : sizes)
    {
        std::byte *p = a.allocate(size);
        ASSERT_NE(p, nullptr);
        blocks.push_back(p);
    }
    for (std::size_t i = blocks.size(); i-- > 0;)
    {
        a.deallocate(blocks[i], sizes[i]);
    }
    expectWholeArenaFree(a);
}

TEST(BuddyArena, SmallThenLargeThenSmallReusesSpace)
{
    Arena a;
    const std::size_t small = 2 * MIN_BLOCK;
    auto smalls = drain(a, small);
    ASSERT_EQ(smalls.size(), N / small);

    // Free half of them (the lower half in address order): an N / 2 block should appear.
    std::sort(smalls.begin(), smalls.end());
    for (std::size_t i = 0; i < smalls.size() / 2; ++i)
    {
        a.deallocate(smalls[i], small);
    }
    EXPECT_EQ(a.allocate(N / 2), smalls[0]);
    EXPECT_EQ(a.allocate(N / 2), nullptr);
}

TEST(BuddyArena, RepeatedCyclesDoNotLeakCapacity)
{
    Arena a;
    // A mix of exact, sub-minimum and in-between sizes; their rounded total is well under N.
    const std::size_t sizes[] = {MIN_BLOCK / 2, MIN_BLOCK + MIN_BLOCK / 2, 3 * MIN_BLOCK, 6 * MIN_BLOCK,
                                 MIN_BLOCK - 1, 2 * MIN_BLOCK};
    for (int cycle = 0; cycle < 1000; ++cycle)
    {
        std::vector<std::byte *> blocks;
        for (std::size_t size : sizes)
        {
            std::byte *p = a.allocate(size);
            ASSERT_NE(p, nullptr) << "cycle " << cycle;
            blocks.push_back(p);
        }
        // Rotate the free order each cycle so every order eventually gets used.
        std::rotate(blocks.begin(), blocks.begin() + (cycle % blocks.size()), blocks.end());
        std::vector<std::size_t> rotated(std::begin(sizes), std::end(sizes));
        std::rotate(rotated.begin(), rotated.begin() + (cycle % rotated.size()), rotated.end());
        for (std::size_t i = 0; i < blocks.size(); ++i)
        {
            a.deallocate(blocks[i], rotated[i]);
        }
    }
    expectWholeArenaFree(a);
}

namespace
{
    void runRandomStress(const unsigned seed)
    {
        struct Live
        {
            std::byte *ptr;
            std::size_t requested;
            unsigned char tag;
        };

        Arena a;
        std::mt19937 rng(seed);
        std::vector<Live> live;
        std::map<std::uintptr_t, std::size_t> intervals; // start -> rounded size

        auto release = [&](const std::size_t idx)
        {
            const Live l = live[idx];
            ASSERT_TRUE(holds(l.ptr, l.requested, l.tag)) << "live block was clobbered";
            intervals.erase(reinterpret_cast<std::uintptr_t>(l.ptr));
            a.deallocate(l.ptr, l.requested);
            live[idx] = live.back();
            live.pop_back();
        };

        for (int step = 0; step < 5000; ++step)
        {
            if (live.empty() || rng() % 100 < 55)
            {
                const std::size_t requested = 1 + rng() % (8 * MIN_BLOCK);
                std::byte *p = a.allocate(requested);
                if (!p)
                {
                    continue; // legitimately full or fragmented
                }
                const auto start = reinterpret_cast<std::uintptr_t>(p);
                const std::size_t size = blockSize(requested);

                auto next = intervals.lower_bound(start);
                ASSERT_TRUE(next == intervals.end() || start + size <= next->first) << "overlaps a later block";
                if (next != intervals.begin())
                {
                    auto prev = std::prev(next);
                    ASSERT_LE(prev->first + prev->second, start) << "overlaps an earlier block";
                }
                intervals[start] = size;

                const auto tag = static_cast<unsigned char>(rng());
                fill(p, requested, tag);
                live.push_back({p, requested, tag});
            }
            else
            {
                release(rng() % live.size());
                if (::testing::Test::HasFatalFailure())
                {
                    return;
                }
            }
        }

        while (!live.empty())
        {
            release(live.size() - 1);
            if (::testing::Test::HasFatalFailure())
            {
                return;
            }
        }
        expectWholeArenaFree(a);
    }
}

TEST(BuddyArena, RandomStressNeverOverlapsAndAlwaysRecovers)
{
    for (unsigned seed = 1; seed <= 20; ++seed)
    {
        SCOPED_TRACE(seed);
        runRandomStress(seed);
        if (::testing::Test::HasFailure())
        {
            return;
        }
    }
}

// ---------------------------------------------------------------------------------------------
// F. BuddyAllocator<T, N>
// ---------------------------------------------------------------------------------------------

namespace
{
    using Small = std::array<std::byte, MIN_BLOCK>;      // exactly one minimum block
    using Medium = std::array<std::byte, 2 * MIN_BLOCK>; // a different, larger type to rebind to
    using SmallAlloc = BuddyAllocator<Small, N>;
    using MediumAlloc = BuddyAllocator<Medium, N>;

    std::vector<Small *> drain(SmallAlloc &a)
    {
        std::vector<Small *> blocks;
        for (std::size_t i = 0; i <= MIN_BLOCKS + 1; ++i)
        {
            Small *p = a.allocate(1);
            if (!p)
            {
                break;
            }
            blocks.push_back(p);
        }
        return blocks;
    }
}

TEST(BuddyAllocator, AllocatesStorageForNObjects)
{
    BuddyAllocator<std::string, 4096> a;
    std::string *p = a.allocate(3);
    ASSERT_NE(p, nullptr);

    std::construct_at(p + 0, "first string that is long enough to leave the small-string buffer");
    std::construct_at(p + 1, "second string that is long enough to leave the small-string buffer");
    std::construct_at(p + 2, "third string that is long enough to leave the small-string buffer");
    EXPECT_EQ(p[0], "first string that is long enough to leave the small-string buffer");
    EXPECT_EQ(p[2], "third string that is long enough to leave the small-string buffer");

    std::destroy_n(p, 3);
    a.deallocate(p, 3);
}

TEST(BuddyAllocator, CapacityMatchesPoolSize)
{
    SmallAlloc a;
    EXPECT_EQ(drain(a).size(), MIN_BLOCKS);
}

TEST(BuddyAllocator, CopiesShareOneArena)
{
    SmallAlloc a;
    SmallAlloc b(a);

    auto blocks = drain(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);
    EXPECT_EQ(b.allocate(1), nullptr) << "copy sees a different pool";

    b.deallocate(blocks[3], 1);
    EXPECT_EQ(a.allocate(1), blocks[3]) << "free through the copy was not visible to the original";
}

TEST(BuddyAllocator, RebindCopiesShareOneArena)
{
    SmallAlloc a;
    MediumAlloc m(a);

    auto blocks = drain(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);
    EXPECT_EQ(m.allocate(1), nullptr);

    for (Small *p : blocks)
    {
        a.deallocate(p, 1);
    }
    Medium *p = m.allocate(1);
    EXPECT_NE(p, nullptr);
}

TEST(BuddyAllocator, EqualityFollowsArenaIdentity)
{
    SmallAlloc a;
    SmallAlloc copy(a);
    MediumAlloc rebound(a);
    SmallAlloc other;

    EXPECT_TRUE(a == copy);
    EXPECT_TRUE(a == rebound);
    EXPECT_TRUE(rebound == a);
    EXPECT_FALSE(a == other);
    EXPECT_TRUE(a != other);
}

TEST(BuddyAllocator, TemporaryRebindDoesNotFreeTheArena)
{
    // Regression: containers build and destroy rebound allocator temporaries internally.
    SmallAlloc a;
    {
        MediumAlloc temporary(a);
        (void)temporary;
    }
    Small *p = a.allocate(1);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0xAB, sizeof(Small)); // would be a use-after-free (caught by ASan) if the arena was released
    a.deallocate(p, 1);
}

TEST(BuddyAllocator, IndependentAllocatorsHaveSeparateArenas)
{
    SmallAlloc a;
    SmallAlloc b;

    auto blocks = drain(a);
    ASSERT_EQ(blocks.size(), MIN_BLOCKS);
    EXPECT_NE(b.allocate(1), nullptr);
}

TEST(BuddyAllocator, ArenaOutlivesTheOriginalAllocator)
{
    auto original = std::make_unique<SmallAlloc>();
    SmallAlloc copy(*original);
    original.reset();

    Small *p = copy.allocate(1);
    ASSERT_NE(p, nullptr);
    std::memset(p, 0xCD, sizeof(Small));
    copy.deallocate(p, 1);
}

TEST(BuddyAllocator, MoveConstructedAllocatorWorks)
{
    SmallAlloc a;
    SmallAlloc b(std::move(a));

    auto blocks = drain(b);
    EXPECT_EQ(blocks.size(), MIN_BLOCKS);
}

// ---------------------------------------------------------------------------------------------
// G. Standard container integration (most useful under ASan)
// ---------------------------------------------------------------------------------------------

namespace
{
    constexpr std::size_t POOL = 1 << 18;

    template <typename T>
    using Pool = BuddyAllocator<T, POOL>;
}

TEST(BuddyAllocatorContainers, MapMatchesReference)
{
    std::map<int, int, std::less<int>, Pool<std::pair<const int, int>>> m;
    std::map<int, int> ref;

    std::vector<int> keys(2000);
    std::iota(keys.begin(), keys.end(), 0);
    std::mt19937 rng(42);
    std::shuffle(keys.begin(), keys.end(), rng);

    for (int k : keys)
    {
        m[k] = k * 3;
        ref[k] = k * 3;
    }
    for (std::size_t i = 0; i < keys.size(); i += 2)
    {
        m.erase(keys[i]);
        ref.erase(keys[i]);
    }
    for (int k = 2000; k < 2500; ++k)
    {
        m[k] = -k;
        ref[k] = -k;
    }

    EXPECT_TRUE(std::equal(m.begin(), m.end(), ref.begin(), ref.end()));
}

TEST(BuddyAllocatorContainers, UnorderedMapMatchesReference)
{
    std::unordered_map<int, int, std::hash<int>, std::equal_to<int>, Pool<std::pair<const int, int>>> m;
    std::unordered_map<int, int> ref;

    // Enough growth to rehash several times (each rehash frees the old bucket array).
    for (int k = 0; k < 3000; ++k)
    {
        m[k] = k + 1;
        ref[k] = k + 1;
    }
    for (int k = 0; k < 3000; k += 3)
    {
        m.erase(k);
        ref.erase(k);
    }

    ASSERT_EQ(m.size(), ref.size());
    for (const auto &[k, v] : ref)
    {
        auto it = m.find(k);
        ASSERT_NE(it, m.end()) << "missing key " << k;
        EXPECT_EQ(it->second, v);
    }
    EXPECT_EQ(m.find(0), m.end());
}

TEST(BuddyAllocatorContainers, VectorGrowsAndShrinks)
{
    std::vector<int, Pool<int>> v;
    for (int i = 0; i < 10000; ++i)
    {
        v.push_back(i);
    }
    for (int i = 0; i < 10000; ++i)
    {
        ASSERT_EQ(v[i], i);
    }

    v.resize(10);
    v.shrink_to_fit();
    ASSERT_EQ(v.size(), 10u);
    for (int i = 0; i < 10; ++i)
    {
        EXPECT_EQ(v[i], i);
    }
}

TEST(BuddyAllocatorContainers, ListChurnMatchesReference)
{
    std::list<int, Pool<int>> l;
    std::list<int> ref;

    for (int i = 0; i < 3000; ++i)
    {
        l.push_back(i);
        ref.push_back(i);
    }
    for (int round = 0; round < 3; ++round)
    {
        for (auto it = l.begin(), rit = ref.begin(); it != l.end();)
        {
            it = l.erase(it);
            rit = ref.erase(rit);
            if (it != l.end())
            {
                ++it;
                ++rit;
            }
        }
        for (int i = 0; i < 500; ++i)
        {
            l.push_front(-i);
            ref.push_front(-i);
        }
    }

    EXPECT_TRUE(std::equal(l.begin(), l.end(), ref.begin(), ref.end()));
}
