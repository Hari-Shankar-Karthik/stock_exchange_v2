#pragma once

// Cycle-accurate timestamps for timing a single OrderBook::process() call.
//
// std::chrono::steady_clock costs ~15-25 ns per read via the vDSO, which is about the size of what we
// are measuring. A fenced RDTSC pair costs ~8-12 ns and has ~1 cycle resolution. The TSC ticks at a
// constant rate (independent of the current core frequency) on any x86 CPU with "invariant TSC", which
// is every Intel since Nehalem and every AMD since Zen. calibrate() measures that rate against
// steady_clock so cycles can be converted to nanoseconds.
//
// Fencing (Intel whitepaper "How to Benchmark Code Execution Times", and the SDM's RDTSC/RDTSCP notes):
//   start(): LFENCE; RDTSC; LFENCE   -> earlier instructions finish before the read, later ones don't start
//   stop():  RDTSCP; LFENCE          -> RDTSCP waits for earlier instructions, LFENCE keeps later ones out
// The "memory" clobber stops the *compiler* from moving loads/stores across the timestamps.

#include <chrono>
#include <cstdint>
#include <thread>

#if !defined(__x86_64__)
#error "tsc_clock.hpp only supports x86-64"
#endif

#include <cpuid.h>

namespace exchange::bench
{
    inline std::uint64_t tscStart() noexcept
    {
        std::uint32_t lo, hi;
        asm volatile("lfence\n\t"
                     "rdtsc\n\t"
                     "lfence"
                     : "=a"(lo), "=d"(hi)
                     :
                     : "memory");
        return (static_cast<std::uint64_t>(hi) << 32) | lo;
    }

    inline std::uint64_t tscStop() noexcept
    {
        std::uint32_t lo, hi, aux;
        asm volatile("rdtscp\n\t"
                     "lfence"
                     : "=a"(lo), "=d"(hi), "=c"(aux)
                     :
                     : "memory");
        return (static_cast<std::uint64_t>(hi) << 32) | lo;
    }

    // CPUID.80000007H:EDX[8]
    inline bool hasInvariantTsc() noexcept
    {
        unsigned eax, ebx, ecx, edx;
        if (!__get_cpuid(0x80000007U, &eax, &ebx, &ecx, &edx))
        {
            return false;
        }
        return (edx >> 8) & 1U;
    }

    // TSC ticks per nanosecond, measured against steady_clock over ~`window`.
    inline double calibrateTscPerNs(std::chrono::milliseconds window = std::chrono::milliseconds(200))
    {
        using clock = std::chrono::steady_clock;
        const auto t0 = clock::now();
        const auto c0 = tscStart();
        std::this_thread::sleep_for(window);
        const auto t1 = clock::now();
        const auto c1 = tscStop();
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
        return static_cast<double>(c1 - c0) / static_cast<double>(ns);
    }
}
