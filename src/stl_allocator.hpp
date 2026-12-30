#pragma once

#include "allocator.hpp"

#include <cstddef>
#include <limits>
#include <new>
#include <type_traits>

namespace mem {

// Minimal C++ Allocator adapter so STL containers can allocate from an
// Allocator instance: std::vector<int, mem::StlAllocator<int>> v(alloc);
template <typename T>
class StlAllocator {
public:
    using value_type = T;
    using propagate_on_container_copy_assignment = std::false_type;
    using propagate_on_container_move_assignment = std::false_type;
    using propagate_on_container_swap = std::false_type;
    using is_always_equal = std::false_type;

    template <typename U>
    struct rebind {
        using other = StlAllocator<U>;
    };

    StlAllocator() noexcept : allocator_(nullptr) {}
    explicit StlAllocator(Allocator& allocator) noexcept : allocator_(&allocator) {}

    template <typename U>
    StlAllocator(const StlAllocator<U>& other) noexcept : allocator_(other.allocator_) {}

    T* allocate(std::size_t count) {
        if (allocator_ == nullptr) throw std::bad_alloc();
        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) throw std::bad_alloc();
        void* ptr = allocator_->allocate(count * sizeof(T), alignof(T));
        if (ptr == nullptr) throw std::bad_alloc();
        return static_cast<T*>(ptr);
    }

    void deallocate(T* ptr, std::size_t) noexcept {
        if (allocator_ != nullptr) allocator_->deallocate(ptr);
    }

    template <typename U>
    bool operator==(const StlAllocator<U>& other) const noexcept {
        return allocator_ == other.allocator_;
    }

    template <typename U>
    bool operator!=(const StlAllocator<U>& other) const noexcept {
        return !(*this == other);
    }

private:
    template <typename U>
    friend class StlAllocator;

    Allocator* allocator_;
};

} // namespace mem
