// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include "util/GradualRelease.hpp"
#include "util/ThreadGuard.hpp"

#include <boost/circular_buffer.hpp>

#include <algorithm>
#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <vector>

namespace chatterino {

/// GUI-owned message history.
///
/// Reads borrow the ring. A paused view can be frozen: #visible() then keeps
/// its items while new ones are added. This doesn't copy the history. Instead,
/// items that are evicted from the ring while it's frozen are kept until the
/// view is thawed. Only changes other than appending items make a copy.
///
/// Callers must not retain iterators across event-loop turns or mutations.
///
/// Each item has a sequence number that stays the same when items are added or
/// evicted: the one of the first item plus the index of the item.
template <typename T>
class MessageViewQueue
{
public:
    using Ring = boost::circular_buffer<T>;

    /// The items a view shows: either all items in the ring, or the frozen ones
    class Snapshot
    {
    public:
        class Iterator
        {
        public:
            using iterator_category = std::random_access_iterator_tag;
            using value_type = T;
            using difference_type = std::ptrdiff_t;
            using pointer = const T *;
            using reference = const T &;

            Iterator() = default;
            Iterator(const Snapshot *snapshot, difference_type index)
                : snapshot_(snapshot)
                , index_(index)
            {
            }

            reference operator*() const
            {
                return (*this->snapshot_)[static_cast<size_t>(this->index_)];
            }
            pointer operator->() const
            {
                return &**this;
            }
            reference operator[](difference_type offset) const
            {
                return *(*this + offset);
            }

            Iterator &operator+=(difference_type offset)
            {
                this->index_ += offset;
                return *this;
            }
            Iterator &operator-=(difference_type offset)
            {
                return *this += -offset;
            }
            Iterator &operator++()
            {
                return *this += 1;
            }
            Iterator &operator--()
            {
                return *this -= 1;
            }
            Iterator operator++(int)
            {
                auto copy = *this;
                ++*this;
                return copy;
            }
            Iterator operator--(int)
            {
                auto copy = *this;
                --*this;
                return copy;
            }
            friend Iterator operator+(Iterator it, difference_type offset)
            {
                return it += offset;
            }
            friend Iterator operator+(difference_type offset, Iterator it)
            {
                return it += offset;
            }
            friend Iterator operator-(Iterator it, difference_type offset)
            {
                return it -= offset;
            }
            friend difference_type operator-(const Iterator &a,
                                             const Iterator &b)
            {
                return a.index_ - b.index_;
            }
            friend bool operator==(const Iterator &a, const Iterator &b)
            {
                return a.index_ == b.index_;
            }
            friend auto operator<=>(const Iterator &a, const Iterator &b)
            {
                return a.index_ <=> b.index_;
            }

        private:
            const Snapshot *snapshot_ = nullptr;
            difference_type index_ = 0;
        };

        explicit Snapshot(const MessageViewQueue &queue)
            : queue_(queue)
        {
        }
        ~Snapshot() = default;
        Snapshot(const Snapshot &) = delete;
        Snapshot(Snapshot &&) = delete;
        Snapshot &operator=(const Snapshot &) = delete;
        Snapshot &operator=(Snapshot &&) = delete;

        size_t size() const
        {
            return this->queue_.frozen_ ? this->queue_.frozen_->size
                                        : this->queue_.items_.size();
        }
        bool empty() const
        {
            return this->size() == 0;
        }
        const T &operator[](size_t index) const
        {
            assert(index < this->size());
            if (!this->queue_.frozen_)
            {
                return this->queue_.items_[index];
            }
            const auto &kept = this->queue_.frozen_->kept;
            return index < kept.size() ? kept[index]
                                       : this->queue_.items_[index -
                                                             kept.size()];
        }
        const T &front() const
        {
            return (*this)[0];
        }
        const T &back() const
        {
            return (*this)[this->size() - 1];
        }
        Iterator begin() const
        {
            return {this, 0};
        }
        Iterator end() const
        {
            return {this, static_cast<std::ptrdiff_t>(this->size())};
        }
        std::reverse_iterator<Iterator> rbegin() const
        {
            return std::reverse_iterator{this->end()};
        }
        std::reverse_iterator<Iterator> rend() const
        {
            return std::reverse_iterator{this->begin()};
        }

    private:
        const MessageViewQueue &queue_;
    };

    explicit MessageViewQueue(size_t limit)
        : items_(std::max<size_t>(1, limit))
        , visible_(*this)
    {
    }

    /// All items, even while frozen
    const Ring &live() const
    {
        this->guard_.guard();
        return this->items_;
    }

    /// The frozen items if there are any, otherwise all items
    const Snapshot &visible() const
    {
        this->guard_.guard();
        return this->visible_;
    }

    /// Makes #visible() keep the current items
    void freeze()
    {
        this->guard_.guard();
        this->thaw();
        this->frozen_ = Frozen{
            .kept = {},
            .size = this->items_.size(),
            .firstSequence = this->firstSequence_,
        };
    }

    /// Makes #visible() show all items again
    void thaw()
    {
        this->guard_.guard();
        if (this->frozen_)
        {
            auto kept = std::move(this->frozen_->kept);
            this->frozen_.reset();
            releaseGradually(std::move(kept));
        }
    }

    /// The sequence number of the first item in #live()
    int64_t firstSequence() const
    {
        return this->firstSequence_;
    }

    /// The sequence number of the first item in #visible()
    int64_t firstVisibleSequence() const
    {
        return this->frozen_ ? this->frozen_->firstSequence
                             : this->firstSequence_;
    }

    size_t size() const
    {
        return this->live().size();
    }
    size_t limit() const
    {
        return this->live().capacity();
    }

    /// Removes all items and returns them, oldest first.
    std::vector<T> takeAll()
    {
        this->guard_.guard();
        this->copyFrozen();
        this->firstSequence_ += static_cast<int64_t>(this->items_.size());
        std::vector<T> items(std::make_move_iterator(this->items_.begin()),
                             std::make_move_iterator(this->items_.end()));
        this->items_.clear();
        return items;
    }

    /// Replaces all items with the newest ones of @a items that fit.
    void assign(std::vector<T> &&items)
    {
        this->guard_.guard();
        this->copyFrozen();
        this->firstSequence_ += static_cast<int64_t>(this->items_.size());
        const auto count = std::min(items.size(), this->items_.capacity());
        this->items_.assign(this->items_.capacity(),
                            std::make_move_iterator(items.end() - count),
                            std::make_move_iterator(items.end()));
    }

    bool pushBack(const T &item)
    {
        this->guard_.guard();
        const bool full = this->items_.full();
        if (full)
        {
            this->keepFrozen(1);
            ++this->firstSequence_;
        }
        this->items_.push_back(item);
        return full;
    }

    std::vector<T> pushFront(const std::vector<T> &items)
    {
        this->guard_.guard();
        this->copyFrozen();
        const auto count = std::min(items.size(), this->limit() - this->size());
        this->firstSequence_ -= static_cast<int64_t>(count);
        const auto first = items.size() - count;
        for (size_t i = items.size(); i > first;)
        {
            this->items_.push_front(items[--i]);
        }
        return {items.begin() + first, items.end()};
    }

    /// Removes @a removedFromStart items from the start, and replaces all but
    /// the first @a keep of the remaining ones with @a tail, which must fit.
    void replaceTail(size_t removedFromStart, size_t keep,
                     const std::vector<T> &tail)
    {
        this->guard_.guard();
        assert(removedFromStart + keep <= this->items_.size());
        assert(keep + tail.size() <= this->items_.capacity());
        this->copyFrozen();
        this->items_.erase_begin(removedFromStart);
        this->firstSequence_ += static_cast<int64_t>(removedFromStart);
        this->items_.erase_end(this->items_.size() - keep);
        for (const auto &item : tail)
        {
            this->items_.push_back(item);
        }
    }

    std::optional<T> last() const
    {
        return this->live().empty() ? std::nullopt
                                    : std::optional<T>{this->items_.back()};
    }

    std::optional<std::pair<size_t, T>> find(size_t hint,
                                             auto &&predicate) const
    {
        const auto &items = this->live();
        if (hint < items.size() && predicate(items[hint]))
        {
            return std::pair{hint, items[hint]};
        }
        // Recent items are looked up much more often than old ones
        for (size_t i = items.size(); i-- > 0;)
        {
            if (predicate(items[i]))
            {
                return std::pair{i, items[i]};
            }
        }
        return std::nullopt;
    }

    void replaceItem(size_t index, const T &item)
    {
        this->guard_.guard();
        if (index < this->items_.size())
        {
            this->copyFrozen();
            this->items_[index] = item;
        }
    }

    std::vector<T> setLimit(size_t limit)
    {
        this->guard_.guard();
        limit = std::max<size_t>(1, limit);
        std::vector<T> removed;
        if (this->items_.size() > limit)
        {
            const auto count = this->items_.size() - limit;
            this->keepFrozen(count);
            this->firstSequence_ += static_cast<int64_t>(count);
        }
        while (this->items_.size() > limit)
        {
            removed.push_back(std::move(this->items_.front()));
            this->items_.pop_front();
        }
        this->items_.set_capacity(limit);
        return removed;
    }

private:
    struct Frozen {
        /// The first items. The rest is still at the start of the ring.
        std::vector<T> kept;
        size_t size = 0;
        int64_t firstSequence = 0;
    };

    /// Keeps the first @a count items of the ring if they're frozen. Must be
    /// called before they're evicted.
    void keepFrozen(size_t count)
    {
        if (!this->frozen_)
        {
            return;
        }
        auto &kept = this->frozen_->kept;
        count = std::min(count, this->frozen_->size - kept.size());
        for (size_t i = 0; i < count; ++i)
        {
            kept.push_back(this->items_[i]);
        }
    }

    /// Copies all frozen items, so that the ring can be changed in any way
    void copyFrozen()
    {
        this->keepFrozen(this->items_.size());
    }

    mutable ThreadGuard guard_;
    Ring items_;
    int64_t firstSequence_ = 0;
    std::optional<Frozen> frozen_;
    Snapshot visible_;
};

}  // namespace chatterino
