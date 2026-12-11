#pragma once

#include <bit>
#include <cstddef>

namespace exchange::utils
{
    // Thread safety is NOT guaranteed by the arena
    template <std::size_t N>
    class BuddyArena
    {
        struct alignas(32) Slot
        {
            std::size_t size;
            Slot *prev;
            Slot *next;
        };

        static constexpr std::size_t SLOT_SIZE = sizeof(Slot);
        static constexpr std::size_t NUM_SLOTS = N / SLOT_SIZE;
        static constexpr std::size_t MAX_ALLOC = std::countr_zero(N);

        static_assert((N & (N - 1)) == 0, "Require N to be a power of 2");
        static_assert((SLOT_SIZE & (SLOT_SIZE - 1)) == 0, "Require SLOT_SIZE to be a power of 2");
        static_assert((N & (SLOT_SIZE - 1)) == 0, "Require N to be a multiple of SLOT_SIZE");

        // Allocation must be a power of 2 and atleast one slot
        static std::size_t size_up(const std::size_t n)
        {
            return std::max(std::bit_ceil(n), SLOT_SIZE);
        }

        void insert_node_(const std::size_t i, Slot *node)
        {
            node->prev = nullptr;
            node->next = free_lists_[i];
            if (free_lists_[i])
            {
                free_lists_[i]->prev = node;
            }
            free_lists_[i] = node;
        }

        void erase_node_(const std::size_t i, Slot *node)
        {
            if (node->prev)
            {
                node->prev->next = node->next;
            }
            if (node->next)
            {
                node->next->prev = node->prev;
            }
            if (free_lists_[i] == node)
            {
                free_lists_[i] = node->next;
            }
        }

    public:
        static constexpr std::size_t MIN_BLOCK = SLOT_SIZE;

        BuddyArena()
        {
            buffer_->size = N;
            insert_node_(MAX_ALLOC, buffer_);
        }

        ~BuddyArena() = default;

        // The arena is not meant to be copied/moved
        BuddyArena(const BuddyArena &) = delete;
        BuddyArena(BuddyArena &&) = delete;

        BuddyArena &operator=(const BuddyArena &) = delete;
        BuddyArena &operator=(BuddyArena &&) = delete;

        [[nodiscard]] std::byte *allocate(std::size_t n) noexcept
        {
            n = size_up(n);
            const std::size_t i = std::countr_zero(n);

            std::size_t j = i;
            while (j <= MAX_ALLOC && !free_lists_[j])
            {
                ++j;
            }

            if (j > MAX_ALLOC) [[unlikely]]
            {
                return nullptr;
            }

            auto ptr = free_lists_[j];
            erase_node_(j, ptr);

            if (j > i)
            {
                --j;
                while (j >= i)
                {
                    const std::size_t size = 1 << j;
                    auto curr = reinterpret_cast<Slot *>(reinterpret_cast<std::byte *>(ptr) + size);
                    curr->size = size;
                    insert_node_(j, curr);
                    --j;
                }
            }

            allocated_[ptr - buffer_] = true;
            return reinterpret_cast<std::byte *>(ptr);
        }

        // The memory should have been received from this arena
        void deallocate(std::byte *ptr, std::size_t n) noexcept
        {
            n = size_up(n);
            std::size_t num_slots = n / SLOT_SIZE;
            std::size_t idx = reinterpret_cast<Slot *>(ptr) - buffer_;

            while (n < N)
            {
                if (idx & ((num_slots << 1) - 1))
                {
                    if (!allocated_[idx - num_slots] && buffer_[idx - num_slots].size == n)
                    {
                        allocated_[idx] = false;
                        idx -= num_slots;
                        erase_node_(std::countr_zero(n), buffer_ + idx);
                        num_slots <<= 1;
                        n <<= 1;
                    }
                    else
                    {
                        break;
                    }
                }
                else
                {
                    if (idx + num_slots < NUM_SLOTS && !allocated_[idx + num_slots] && buffer_[idx + num_slots].size == n)
                    {
                        erase_node_(std::countr_zero(n), buffer_ + idx + num_slots);
                        num_slots <<= 1;
                        n <<= 1;
                    }
                    else
                    {
                        break;
                    }
                }
            }

            allocated_[idx] = false;
            buffer_[idx].size = n;
            insert_node_(std::countr_zero(n), buffer_ + idx);
        }

    private:
        Slot buffer_[NUM_SLOTS]{};
        bool allocated_[NUM_SLOTS]{}; // Non-intrusive since it needs to be readable for allocated slots

        Slot *free_lists_[MAX_ALLOC + 1]{};
    };

    // N is the size of the allocation pool in bytes
    template <typename T, std::size_t N>
    class BuddyAllocator
    {
        template <typename U, std::size_t M>
        friend class BuddyAllocator;

        constexpr static std::size_t ARENA_SIZE = std::bit_ceil(N);

    public:
        using value_type = T;

        template <typename U>
        struct rebind
        {
            using other = BuddyAllocator<U, N>;
        };

        BuddyAllocator() : arena_{std::make_shared<BuddyArena<ARENA_SIZE>>()} {}
        ~BuddyAllocator() = default;

        BuddyAllocator(const BuddyAllocator &other) : arena_{other.arena_} {}

        template <typename U>
        BuddyAllocator(const BuddyAllocator<U, N> &other) : arena_{other.arena_} {}

        BuddyAllocator(BuddyAllocator &&other) : arena_(std::move(other.arena_)) {}

        BuddyAllocator &operator=(const BuddyAllocator &other) = delete;
        BuddyAllocator &operator=(BuddyAllocator &&other) = delete;

        // Returns enough raw memory for n objects
        [[nodiscard]] T *allocate(const std::size_t n) noexcept
        {
            return reinterpret_cast<T *>(arena_->allocate(sizeof(T) * n));
        }

        // The memory should be raw and from the same arena
        void deallocate(T *ptr, const std::size_t n) noexcept
        {
            arena_->deallocate(reinterpret_cast<std::byte *>(ptr), sizeof(T) * n);
        }

        template <typename U>
        bool operator==(const BuddyAllocator<U, N> &other) const noexcept
        {
            return arena_ == other.arena_;
        }

    private:
        std::shared_ptr<BuddyArena<ARENA_SIZE>> arena_;
    };
}