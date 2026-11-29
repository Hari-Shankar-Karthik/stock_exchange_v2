#pragma once

// Fixed-memory latency histogram (HdrHistogram-style log-linear buckets), in TSC cycles.
//
// Why not store every sample and sort? A benchmark can run millions of process() calls; 8 bytes each
// adds up and the stores themselves pollute the cache we are trying to measure. Recording here is one
// increment into a ~220 KB table.
//
// Layout:
//   values [0, 1024)               -> one bucket per cycle (exact)
//   values [2^k, 2^(k+1)), k >= 10 -> 512 equal sub-buckets, i.e. relative error < 0.2%

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace exchange::bench
{
    class LatencyHistogram
    {
    public:
        void record(std::uint64_t cycles) noexcept
        {
            ++counts[indexOf(cycles)];
            ++total;
            if (cycles > maxValue)
            {
                maxValue = cycles;
            }
        }

        std::uint64_t count() const noexcept { return total; }
        std::uint64_t max() const noexcept { return maxValue; }

        // Smallest bucket upper bound such that at least q of the samples are <= it (q in [0, 1]).
        std::uint64_t quantile(double q) const noexcept
        {
            if (total == 0)
            {
                return 0;
            }
            auto rank = static_cast<std::uint64_t>(q * static_cast<double>(total));
            if (rank >= total)
            {
                rank = total - 1;
            }
            std::uint64_t seen = 0;
            for (std::size_t i = 0; i < BUCKETS; ++i)
            {
                seen += counts[i];
                if (seen > rank)
                {
                    const auto hi = upperBoundOf(i);
                    return hi < maxValue ? hi : maxValue;
                }
            }
            return maxValue;
        }

    private:
        static constexpr unsigned LINEAR_BITS = 10; // exact below 1024 cycles
        static constexpr unsigned SUB_BITS = 9;     // 512 sub-buckets per power of two above that
        static constexpr std::size_t LINEAR = std::size_t{1} << LINEAR_BITS;
        static constexpr std::size_t SUB = std::size_t{1} << SUB_BITS;
        static constexpr std::size_t BUCKETS = LINEAR + (64 - LINEAR_BITS) * SUB;

        static constexpr std::size_t indexOf(std::uint64_t v) noexcept
        {
            if (v < LINEAR)
            {
                return static_cast<std::size_t>(v);
            }
            const unsigned msb = 63U - static_cast<unsigned>(std::countl_zero(v)); // >= LINEAR_BITS
            const unsigned shift = msb - SUB_BITS;
            const auto sub = static_cast<std::size_t>(v >> shift) - SUB; // in [0, SUB)
            return LINEAR + (msb - LINEAR_BITS) * SUB + sub;
        }

        // Largest value that maps to bucket i.
        static constexpr std::uint64_t upperBoundOf(std::size_t i) noexcept
        {
            if (i < LINEAR)
            {
                return i;
            }
            const auto k = (i - LINEAR) / SUB;
            const auto sub = (i - LINEAR) % SUB;
            const auto shift = static_cast<unsigned>(k + LINEAR_BITS - SUB_BITS);
            return ((static_cast<std::uint64_t>(SUB + sub) + 1) << shift) - 1;
        }

        // Member function bodies see the complete class, so the compile-time checks live here.
        static void selfCheck() noexcept
        {
            static_assert(indexOf(1023) == 1023);
            static_assert(indexOf(1024) == 1024);
            static_assert(upperBoundOf(indexOf(1024)) == 1025);
            static_assert(indexOf(upperBoundOf(2000)) == 2000);
            static_assert(indexOf(~std::uint64_t{0}) == BUCKETS - 1);
        }

        std::array<std::uint64_t, BUCKETS> counts{};
        std::uint64_t total = 0;
        std::uint64_t maxValue = 0;
    };
}
