#pragma once

#include <cstddef>
#include <memory>
#include <string.h>
#include <string_view>
#include <vector>

// Typed passwords. Every copy is wiped when its memory is given back, also when it grows. That is also why this isn't
// a std::string with such an allocator: short strings are kept in the object itself and never reach the allocator.
class CSecret {
  public:
    CSecret() = default;
    explicit CSecret(std::string_view in) {
        append(in);
    }

    void append(std::string_view in) {
        m_data.insert(m_data.end(), in.begin(), in.end());
    }

    void append(char c) {
        m_data.push_back(c);
    }

    // Removes the last UTF-8 codepoint
    void popCodepoint() {
        while (!m_data.empty()) {
            const bool CONTINUATION = (m_data.back() & 0xc0) == 0x80;
            m_data.back()           = 0;
            m_data.pop_back();
            if (!CONTINUATION)
                break;
        }
    }

    void clear() {
        decltype(m_data){}.swap(m_data);
    }

    bool empty() const {
        return m_data.empty();
    }

    size_t size() const {
        return m_data.size();
    }

    std::string_view view() const {
        return {m_data.data(), m_data.size()};
    }

  private:
    template <typename T>
    struct SWipingAllocator {
        using value_type = T;

        SWipingAllocator() = default;
        template <typename U>
        SWipingAllocator(const SWipingAllocator<U>&) {}

        T* allocate(size_t n) {
            return std::allocator<T>{}.allocate(n);
        }

        void deallocate(T* p, size_t n) {
            explicit_bzero(p, n * sizeof(T));
            std::allocator<T>{}.deallocate(p, n);
        }

        bool operator==(const SWipingAllocator&) const = default;
    };

    std::vector<char, SWipingAllocator<char>> m_data;
};
