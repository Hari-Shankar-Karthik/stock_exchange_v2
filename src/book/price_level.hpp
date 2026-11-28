#pragma once

#include "book/resting_order.hpp"

namespace exchange::book
{
    class PriceLevel
    {
    public:
        void insert(RestingOrder *ptr) noexcept
        {
            if (!head_)
            {
                head_ = tail_ = ptr;
                head_->prev = head_->next = nullptr;
            }
            else
            {
                tail_->next = ptr;
                ptr->prev = tail_;
                tail_ = ptr;
                tail_->next = nullptr;
            }
        }

        // Assumes that ptr points to a member of the list
        void erase(RestingOrder *ptr) noexcept
        {
            if (head_ == tail_)
            {
                head_ = tail_ = nullptr;
            }
            else if (ptr == head_)
            {
                head_ = ptr->next;
                head_->prev = nullptr;
            }
            else if (ptr == tail_)
            {
                tail_ = tail_->prev;
                tail_->next = nullptr;
            }
            else
            {
                ptr->prev->next = ptr->next;
                ptr->next->prev = ptr->prev;
            }
        }

        constexpr RestingOrder *head() const noexcept
        {
            return head_;
        }

        constexpr bool empty() const noexcept
        {
            return head_ == nullptr;
        }

    private:
        RestingOrder *head_{nullptr};
        RestingOrder *tail_{nullptr};
    };
}
