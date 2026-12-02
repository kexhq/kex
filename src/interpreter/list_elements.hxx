#pragma once

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <memory>
#include <vector>

namespace kex::interpreter {

struct Value;

// The elements of a walker list: a window onto a buffer that lists share.
//
// The buffer holds a list back to front, its head last, so the two operations
// a list is built and taken apart with cost O(1) instead of a copy of the
// whole list:
//   - the tail (`[h | t]`, `rest`, `drop`) is the same buffer, one shorter;
//   - a cons (`[x | rest]`) pushes `x` onto the end of `rest`'s buffer when
//     `rest`'s window reaches that end, as it does for a list built one cons
//     at a time. When it does not, something has been consed onto `rest`
//     already, and the cons copies `rest` into a buffer of its own first.
// With a vector copied on every cons, a list built a cons at a time cost time
// quadratic in its length; `groupBy` over 100,000 items took seconds.
//
// Sharing is safe because a list only ever reads its own window: pushing past
// the end of one changes nothing another list sees. The buffer is not locked;
// the walker runs every fiber on one thread.
//
// A buffer never reallocates once made: a cons pushes in place only while the
// buffer has room, and a full one is copied into a new buffer of twice the
// capacity, which keeps a cons O(1) amortized. So a reference to an element,
// or an iterator, stays valid while the list is read — also while a block
// called from the loop conses onto the list being walked, which pushes onto
// that very buffer.
class ListElements {
public:
    // List order is the buffer's back to front.
    using Iterator = std::reverse_iterator<const std::shared_ptr<Value>*>;

    ListElements() = default;
    // The elements in list order, reversed in place to become the buffer.
    explicit ListElements(std::vector<std::shared_ptr<Value>> elements) : m_size(elements.size()) {
        std::reverse(elements.begin(), elements.end());
        m_buffer = std::make_shared<Buffer>(std::move(elements));
    }

    auto size() const -> std::size_t {
        return m_size;
    }
    auto empty() const -> bool {
        return m_size == 0;
    }
    auto operator[](std::size_t i) const -> const std::shared_ptr<Value>& {
        return (*m_buffer)[m_offset + m_size - 1 - i];
    }
    auto front() const -> const std::shared_ptr<Value>& {
        return (*this)[0];
    }
    auto back() const -> const std::shared_ptr<Value>& {
        return (*this)[m_size - 1];
    }
    auto begin() const -> Iterator {
        return Iterator(m_buffer ? m_buffer->data() + m_offset + m_size : nullptr);
    }
    auto end() const -> Iterator {
        return Iterator(m_buffer ? m_buffer->data() + m_offset : nullptr);
    }

    // The elements in list order, as a vector of their own.
    auto toVector() const -> std::vector<std::shared_ptr<Value>> {
        return {begin(), end()};
    }

    // `[head | this]`.
    auto cons(std::shared_ptr<Value> head) const -> ListElements {
        ListElements result;
        if (m_buffer && m_offset + m_size == m_buffer->size() &&
            m_buffer->size() < m_buffer->capacity()) {
            // In place: within capacity, so nothing moves under a reader.
            result.m_buffer = m_buffer;
            result.m_offset = m_offset;
        } else {
            result.m_buffer = std::make_shared<Buffer>();
            result.m_buffer->reserve(2 * m_size + 1);
            if (m_buffer) {
                const auto from = m_buffer->begin() + static_cast<std::ptrdiff_t>(m_offset);
                result.m_buffer->assign(from, from + static_cast<std::ptrdiff_t>(m_size));
            }
        }
        result.m_buffer->push_back(std::move(head));
        result.m_size = m_size + 1;
        return result;
    }

    // The list without its first `n` elements (all of them when `n` is more).
    auto drop(std::size_t n) const -> ListElements {
        return n >= m_size ? ListElements() : window(m_offset, m_size - n);
    }

    // The first `n` elements (all of them when `n` is more).
    auto take(std::size_t n) const -> ListElements {
        return n >= m_size ? *this : window(m_offset + m_size - n, n);
    }

    // `a + b`: one buffer, filled once. Back to front, so `b` comes first.
    static auto concat(const ListElements& a, const ListElements& b) -> ListElements {
        ListElements result;
        result.m_buffer = std::make_shared<Buffer>();
        result.m_buffer->reserve(a.m_size + b.m_size);
        b.appendWindowTo(*result.m_buffer);
        a.appendWindowTo(*result.m_buffer);
        result.m_size = a.m_size + b.m_size;
        return result;
    }

    // The list back to front: its list order is the new buffer's order.
    auto reversed() const -> ListElements {
        ListElements result;
        result.m_buffer = std::make_shared<Buffer>(begin(), end());
        result.m_size = m_size;
        return result;
    }

    // Whether `other` reads the same buffer: what pins, in a test, that a cons
    // or a tail copied nothing.
    auto sharesBufferWith(const ListElements& other) const -> bool {
        return m_buffer && m_buffer == other.m_buffer;
    }

    // Moves the buffer's elements into `into` when this is the last list
    // holding the buffer, so a dying list's elements are freed by the
    // caller's loop rather than beneath this destructor. Every element goes,
    // not only this window's: the rest were reachable only through the
    // buffer. A buffer another list still holds is left alone.
    auto releaseInto(std::vector<std::shared_ptr<Value>>& into) -> void {
        if (!m_buffer || m_buffer.use_count() != 1) {
            return;
        }
        for (auto& element : *m_buffer) {
            if (element) {
                into.push_back(std::move(element));
            }
        }
        m_buffer->clear();
    }

private:
    using Buffer = std::vector<std::shared_ptr<Value>>;

    // The `size` elements from `offset` on: the same buffer, unless they are
    // under half of it. Then they are copied, so a short slice or tail of a
    // long list does not keep all of it alive (`take(2)` of 100,000 elements
    // held every one). A walk with `[h | t]` copies at each halving, which
    // keeps it linear.
    auto window(std::size_t offset, std::size_t size) const -> ListElements {
        ListElements result;
        if (size == 0) {
            return result;
        }
        if (2 * size < m_buffer->size()) {
            const auto from = m_buffer->begin() + static_cast<std::ptrdiff_t>(offset);
            result.m_buffer =
                std::make_shared<Buffer>(from, from + static_cast<std::ptrdiff_t>(size));
        } else {
            result.m_buffer = m_buffer;
            result.m_offset = offset;
        }
        result.m_size = size;
        return result;
    }

    auto appendWindowTo(Buffer& into) const -> void {
        if (m_buffer) {
            const auto from = m_buffer->begin() + static_cast<std::ptrdiff_t>(m_offset);
            into.insert(into.end(), from, from + static_cast<std::ptrdiff_t>(m_size));
        }
    }
    std::shared_ptr<Buffer> m_buffer;
    std::size_t m_offset = 0;
    std::size_t m_size = 0;
};

} // namespace kex::interpreter
