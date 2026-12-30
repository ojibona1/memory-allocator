#include "allocator.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>

#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#ifdef MAP_ANON
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif

namespace {

std::size_t page_size() noexcept {
    static const std::size_t cached = [] {
        long value = ::sysconf(_SC_PAGESIZE);
        return value > 0 ? static_cast<std::size_t>(value) : std::size_t{4096};
    }();
    return cached;
}

void* os_map(std::size_t bytes) noexcept {
    void* ptr = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return ptr == MAP_FAILED ? nullptr : ptr;
}

void os_unmap(void* ptr, std::size_t bytes) noexcept {
    ::munmap(ptr, bytes);
}

std::size_t round_up_page(std::size_t bytes) noexcept {
    const std::size_t page = page_size();
    return (bytes + page - 1) / page * page;
}

} // namespace

namespace mem {

Allocator::Allocator(std::size_t arena_size) : arena_size_(arena_size) {
    const std::size_t page = page_size();
    if (arena_size_ < page) arena_size_ = page;
    arena_size_ = round_up_page(arena_size_);
}

Allocator::~Allocator() {
    for (const Arena& arena : arenas_) {
        os_unmap(arena.base, arena.size);
    }
}

std::size_t Allocator::round_up(std::size_t value, std::size_t alignment) noexcept {
    return (value + alignment - 1) & ~(alignment - 1);
}

// Segregated bins: 0..6 hold exact sizes 32..128 in 16-byte steps; larger
// blocks use four subdivisions per power of two; bin 63 collects the rest.
std::size_t Allocator::bin_index(std::size_t size) noexcept {
    if (size <= 128) {
        return (size - kMinBlockSize) / kAlignment;
    }
    int lg = 0;
    std::size_t value = size;
#if defined(__GNUC__) || defined(__clang__)
    lg = 63 - __builtin_clzll(static_cast<unsigned long long>(value));
#else
    while (value >>= 1) ++lg;
#endif
    if (lg < 7) return 6;
    const std::size_t index =
        7 + static_cast<std::size_t>(lg - 7) * 4 + ((size >> (lg - 2)) & 3u);
    return index < kNumBins ? index : kNumBins - 1;
}

// Computes the total block size (header included) needed for `size` payload
// bytes plus `extra` alignment slack. Returns false on overflow.
bool Allocator::block_size_for(std::size_t size, std::size_t extra, std::size_t& out) noexcept {
    const std::size_t max = std::numeric_limits<std::size_t>::max();
    const std::size_t overhead = kHeaderSize + extra;
    if (size > max - overhead) return false;
    const std::size_t total = size + overhead;
    if (total > max - (kAlignment - 1)) return false;
    out = round_up(total, kAlignment);
    if (out < kMinBlockSize) out = kMinBlockSize;
    return true;
}

Allocator::BlockHeader* Allocator::find_fit_locked(std::size_t need) noexcept {
    const std::size_t start = bin_index(need);
    for (BlockHeader* block = bins_[start]; block != nullptr; block = links_of(block)->next) {
        if (block_size_of(block) >= need) return block;
    }
    // Any block in a higher bin is large enough; use the occupancy mask to
    // skip empty bins.
    for (std::size_t i = start + 1; i < kNumBins; ++i) {
        if ((bin_mask_ & (std::uint64_t{1} << i)) == 0) continue;
        for (BlockHeader* block = bins_[i]; block != nullptr; block = links_of(block)->next) {
            if (block_size_of(block) >= need) return block;
        }
    }
    return nullptr;
}

void Allocator::insert_free_locked(BlockHeader* block) noexcept {
    const std::size_t index = bin_index(block_size_of(block));
    FreeLinks* node = links_of(block);
    node->prev = nullptr;
    node->next = bins_[index];
    if (bins_[index] != nullptr) {
        links_of(bins_[index])->prev = block;
    }
    bins_[index] = block;
    bin_mask_ |= std::uint64_t{1} << index;
}

void Allocator::unlink_free_locked(BlockHeader* block) noexcept {
    FreeLinks* node = links_of(block);
    if (node->prev != nullptr) {
        links_of(node->prev)->next = node->next;
    } else {
        const std::size_t index = bin_index(block_size_of(block));
        bins_[index] = node->next;
        if (node->next == nullptr) {
            bin_mask_ &= ~(std::uint64_t{1} << index);
        }
    }
    if (node->next != nullptr) {
        links_of(node->next)->prev = node->prev;
    }
}

// Maps a new arena laid out as:
//   [wild free block][...usable...][sentinel header]
// The sentinel is permanently marked in-use so forward coalescing never walks
// past the end of an arena.
bool Allocator::create_arena_locked(std::size_t need) noexcept {
    const std::size_t max = std::numeric_limits<std::size_t>::max();
    if (need > max - kHeaderSize) return false;

    // The wild block's size includes its own header; only the trailing
    // sentinel header is additional.
    const std::size_t required = need + kHeaderSize;
    const std::size_t bytes = std::max(arena_size_, round_up_page(required));

    void* base = os_map(bytes);
    if (base == nullptr) return false;
    try {
        arenas_.push_back(Arena{base, bytes});
    } catch (...) {
        os_unmap(base, bytes);
        return false;
    }
    mapped_bytes_ += bytes;

    const std::size_t wild_size = bytes - kHeaderSize;
    BlockHeader* wild = static_cast<BlockHeader*>(base);
    wild->size_flags = wild_size; // free
    wild->prev_size = 0;

    BlockHeader* sentinel = block_at(static_cast<char*>(base) + wild_size);
    sentinel->size_flags = kHeaderSize | kFlagInUse | kFlagSentinel;
    sentinel->prev_size = wild_size;

    insert_free_locked(wild);
    return true;
}

Allocator::BlockHeader* Allocator::allocate_block_locked(std::size_t need) noexcept {
    BlockHeader* block = find_fit_locked(need);
    if (block == nullptr) {
        if (!create_arena_locked(need)) return nullptr;
        block = find_fit_locked(need);
        if (block == nullptr) return nullptr;
    }
    unlink_free_locked(block);

    const std::size_t total = block_size_of(block);
    if (total - need >= kMinBlockSize) {
        const std::size_t rest_size = total - need;
        BlockHeader* rest = block_at(reinterpret_cast<char*>(block) + need);
        rest->size_flags = rest_size; // free
        rest->prev_size = need;
        BlockHeader* after = block_at(reinterpret_cast<char*>(rest) + rest_size);
        after->prev_size = rest_size;
        insert_free_locked(rest);
        block->size_flags = need | kFlagInUse;
    } else {
        block->size_flags = total | kFlagInUse;
    }
    return block;
}

void Allocator::free_block_locked(BlockHeader* block) noexcept {
    std::size_t size = block_size_of(block);

    const std::size_t prev_size = block->prev_size;
    if (prev_size != 0) {
        BlockHeader* prev = block_at(reinterpret_cast<char*>(block) - prev_size);
        if (!is_in_use(prev)) {
            unlink_free_locked(prev);
            size += prev_size;
            block = prev;
        }
    }

    BlockHeader* next = block_at(reinterpret_cast<char*>(block) + size);
    if (!is_in_use(next)) { // the sentinel is always in use
        unlink_free_locked(next);
        size += block_size_of(next);
    }

    block->size_flags = size; // free
    next = block_at(reinterpret_cast<char*>(block) + size);
    next->prev_size = size;
    insert_free_locked(block);
}

void Allocator::record_allocation_locked(BlockHeader* block) noexcept {
    live_bytes_ += block_size_of(block) - kHeaderSize;
    if (live_bytes_ > peak_live_bytes_) peak_live_bytes_ = live_bytes_;
    ++live_blocks_;
    ++total_allocations_;
}

void* Allocator::allocate_locked(std::size_t size, std::size_t alignment) noexcept {
    std::size_t need = 0;
    if (alignment <= kAlignment) {
        if (!block_size_for(size, 0, need)) return nullptr;
        BlockHeader* block = allocate_block_locked(need);
        if (block == nullptr) return nullptr;
        record_allocation_locked(block);
        return reinterpret_cast<char*>(block) + kHeaderSize;
    }

    // Over-aligned: reserve `alignment` extra bytes so an aligned address is
    // guaranteed to exist inside the payload, and remember the owning block.
    if (!block_size_for(size, alignment, need)) return nullptr;
    BlockHeader* block = allocate_block_locked(need);
    if (block == nullptr) return nullptr;

    const std::uintptr_t payload = reinterpret_cast<std::uintptr_t>(block) + kHeaderSize;
    const std::uintptr_t aligned =
        (payload + alignment - 1) & ~(static_cast<std::uintptr_t>(alignment) - 1);
    void* result = reinterpret_cast<void*>(aligned);
    try {
        aligned_.emplace(result, AlignedInfo{block, alignment});
    } catch (...) {
        free_block_locked(block);
        return nullptr;
    }
    record_allocation_locked(block);
    return result;
}

void Allocator::deallocate_locked(void* ptr) noexcept {
    BlockHeader* block = nullptr;
    auto it = aligned_.find(ptr);
    if (it != aligned_.end()) {
        block = it->second.header;
        aligned_.erase(it);
    } else {
        block = block_at(static_cast<char*>(ptr) - kHeaderSize);
    }
    live_bytes_ -= block_size_of(block) - kHeaderSize;
    --live_blocks_;
    ++total_frees_;
    free_block_locked(block);
}

void* Allocator::allocate(std::size_t size, std::size_t alignment) noexcept {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) return nullptr;
    if (alignment < kAlignment) alignment = kAlignment;
    std::lock_guard<std::mutex> lock(mutex_);
    return allocate_locked(size, alignment);
}

void Allocator::deallocate(void* ptr) noexcept {
    if (ptr == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex_);
    deallocate_locked(ptr);
}

void* Allocator::reallocate(void* ptr, std::size_t new_size, std::size_t alignment) noexcept {
    if (ptr == nullptr) return allocate(new_size, alignment);
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) return nullptr;
    if (alignment < kAlignment) alignment = kAlignment;
    if (new_size == 0) {
        deallocate(ptr);
        return nullptr;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    BlockHeader* block = nullptr;
    std::size_t effective_alignment = alignment;
    bool over_aligned = false;
    auto it = aligned_.find(ptr);
    if (it != aligned_.end()) {
        block = it->second.header;
        effective_alignment = std::max(effective_alignment, it->second.alignment);
        over_aligned = true;
    } else {
        block = block_at(static_cast<char*>(ptr) - kHeaderSize);
    }

    const std::size_t old_capacity = block_size_of(block) - kHeaderSize;
    char* block_end = reinterpret_cast<char*>(block) + block_size_of(block);
    const std::size_t usable = static_cast<std::size_t>(block_end - static_cast<char*>(ptr));

    const bool aligned_ok =
        (reinterpret_cast<std::uintptr_t>(ptr) & (effective_alignment - 1)) == 0;
    if (new_size <= usable && aligned_ok) {
        // In-place shrink: split off the slack when it is a full block.
        if (!over_aligned) {
            std::size_t need = 0;
            const std::size_t total = block_size_of(block);
            if (block_size_for(new_size, 0, need) && need < total && total - need >= kMinBlockSize) {
                block->size_flags = need | kFlagInUse;
                BlockHeader* rest = block_at(reinterpret_cast<char*>(block) + need);
                rest->size_flags = total - need; // free
                rest->prev_size = need;
                free_block_locked(rest);
                live_bytes_ = live_bytes_ - old_capacity + (need - kHeaderSize);
            }
        }
        return ptr;
    }

    void* new_ptr = allocate_locked(new_size, effective_alignment);
    if (new_ptr == nullptr) return nullptr;
    std::memcpy(new_ptr, ptr, std::min(usable, new_size));
    deallocate_locked(ptr);
    return new_ptr;
}

std::size_t Allocator::usable_size(const void* ptr) const noexcept {
    if (ptr == nullptr) return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    void* mutable_ptr = const_cast<void*>(ptr);
    BlockHeader* block = nullptr;
    auto it = aligned_.find(mutable_ptr);
    if (it != aligned_.end()) {
        block = it->second.header;
    } else {
        block = block_at(static_cast<char*>(mutable_ptr) - kHeaderSize);
    }
    const char* end = reinterpret_cast<const char*>(block) + block_size_of(block);
    return static_cast<std::size_t>(end - static_cast<const char*>(ptr));
}

Allocator::Stats Allocator::stats() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    Stats result;
    result.live_bytes = live_bytes_;
    result.peak_live_bytes = peak_live_bytes_;
    result.mapped_bytes = mapped_bytes_;
    result.allocated_blocks = live_blocks_;
    result.total_allocations = total_allocations_;
    result.total_frees = total_frees_;
    for (std::size_t i = 0; i < kNumBins; ++i) {
        for (BlockHeader* block = bins_[i]; block != nullptr; block = links_of(block)->next) {
            ++result.free_blocks;
            result.free_bytes += block_size_of(block);
        }
    }
    return result;
}

bool Allocator::validate(std::string* error) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return validate_locked(error);
}

bool Allocator::validate_locked(std::string* error) const {
    auto fail = [&](const char* message) {
        if (error != nullptr) *error = message;
        return false;
    };

    // Free-list sanity: links, bin placement, no cycles.
    std::size_t list_count = 0;
    for (std::size_t i = 0; i < kNumBins; ++i) {
        const bool non_empty = bins_[i] != nullptr;
        if (((bin_mask_ >> i) & 1u) != (non_empty ? 1u : 0u)) {
            return fail("bin occupancy mask mismatch");
        }
        BlockHeader* prev = nullptr;
        for (BlockHeader* block = bins_[i]; block != nullptr; block = links_of(block)->next) {
            if (is_in_use(block) || is_sentinel(block)) return fail("free list holds a non-free block");
            if (bin_index(block_size_of(block)) != i) return fail("free block in the wrong bin");
            if (links_of(block)->prev != prev) return fail("free list prev link mismatch");
            if (++list_count > 1'000'000) return fail("free list cycle detected");
            prev = block;
        }
    }

    // Physical layout sanity: walk every arena block by block.
    std::size_t free_blocks = 0;
    std::size_t used_blocks = 0;
    std::size_t used_bytes = 0;
    std::size_t mapped = 0;
    for (const Arena& arena : arenas_) {
        mapped += arena.size;
        char* base = static_cast<char*>(arena.base);
        char* end = base + arena.size;
        char* cursor = base;
        std::size_t prev_size = 0;
        bool prev_free = false;
        for (;;) {
            if (end - cursor < static_cast<std::ptrdiff_t>(kHeaderSize)) {
                return fail("block header runs past end of arena");
            }
            BlockHeader* block = block_at(cursor);
            if (is_sentinel(block)) {
                if (cursor + block_size_of(block) != end) return fail("sentinel is not at arena end");
                if (!is_in_use(block)) return fail("sentinel marked free");
                if (block->prev_size != prev_size) return fail("sentinel prev_size mismatch");
                break;
            }
            const std::size_t size = block_size_of(block);
            if (size < kMinBlockSize || (size % kAlignment) != 0) return fail("invalid block size");
            const std::size_t remaining = static_cast<std::size_t>(end - cursor);
            if (size > remaining - kHeaderSize) return fail("block overruns arena sentinel");
            if (block->prev_size != prev_size) return fail("prev_size mismatch");
            if (is_in_use(block)) {
                ++used_blocks;
                used_bytes += size - kHeaderSize;
                prev_free = false;
            } else {
                if (prev_free) return fail("adjacent free blocks were not coalesced");
                bool found = false;
                for (BlockHeader* f = bins_[bin_index(size)]; f != nullptr; f = links_of(f)->next) {
                    if (f == block) {
                        found = true;
                        break;
                    }
                }
                if (!found) return fail("free block missing from free list");
                ++free_blocks;
                prev_free = true;
            }
            prev_size = size;
            cursor += size;
        }
    }

    if (mapped != mapped_bytes_) return fail("mapped_bytes mismatch");
    if (used_blocks != live_blocks_) return fail("live block count mismatch");
    if (used_bytes != live_bytes_) return fail("live bytes mismatch");
    if (free_blocks != list_count) return fail("free block count does not match free lists");
    return true;
}

} // namespace mem
