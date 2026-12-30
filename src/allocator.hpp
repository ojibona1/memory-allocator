#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace mem {

// A general-purpose heap allocator backed by mmap'd arenas.
//
// Every block carries a 16-byte boundary-tag header. Free blocks live on
// segregated doubly-linked free lists and are coalesced eagerly on release,
// so adjacent free space always forms a single block. Allocations are at
// least 16-byte aligned; larger alignments are supported via allocate().
class Allocator {
public:
    static constexpr std::size_t kAlignment = 16;

    struct Stats {
        std::size_t live_bytes = 0;       // usable payload bytes of live blocks
        std::size_t peak_live_bytes = 0;  // high-water mark of live_bytes
        std::size_t mapped_bytes = 0;     // bytes currently mapped from the OS
        std::size_t free_bytes = 0;       // total size of free blocks, headers included
        std::size_t allocated_blocks = 0; // live allocations
        std::size_t free_blocks = 0;      // blocks currently on the free lists
        std::size_t total_allocations = 0;
        std::size_t total_frees = 0;
    };

    // arena_size is the minimum granularity of memory requested from the OS.
    explicit Allocator(std::size_t arena_size = std::size_t{1} << 20);
    ~Allocator();

    Allocator(const Allocator&) = delete;
    Allocator& operator=(const Allocator&) = delete;

    // Returns nullptr on failure (out of memory, size overflow, invalid
    // alignment). alignment must be a power of two; values below kAlignment
    // are rounded up. A zero-size request yields a unique non-null pointer
    // that must still be released with deallocate().
    void* allocate(std::size_t size, std::size_t alignment = kAlignment) noexcept;
    void deallocate(void* ptr) noexcept;
    void* reallocate(void* ptr, std::size_t new_size, std::size_t alignment = kAlignment) noexcept;

    // Number of bytes writable starting at ptr (at least the requested size).
    std::size_t usable_size(const void* ptr) const noexcept;

    Stats stats() const noexcept;

    // Walks every arena and free list checking structural invariants.
    bool validate(std::string* error = nullptr) const;

private:
    struct BlockHeader {
        std::size_t size_flags; // total block size in bytes; low bits hold flags
        std::size_t prev_size;  // size of the physically previous block (0 if first)
    };
    struct FreeLinks {
        BlockHeader* next;
        BlockHeader* prev;
    };
    struct AlignedInfo {
        BlockHeader* header;
        std::size_t alignment;
    };
    struct Arena {
        void* base;
        std::size_t size;
    };

    static constexpr std::size_t kHeaderSize = sizeof(BlockHeader);
    static constexpr std::size_t kMinBlockSize = kHeaderSize + sizeof(FreeLinks); // 32
    static constexpr std::size_t kFlagInUse = 1;
    static constexpr std::size_t kFlagSentinel = 2;
    static constexpr std::size_t kSizeMask = ~(kAlignment - 1);
    static constexpr std::size_t kNumBins = 64;

    static_assert(sizeof(BlockHeader) == 16, "unexpected block header layout");
    static_assert(sizeof(FreeLinks) == 16, "unexpected free links layout");
    static_assert(kMinBlockSize == 32, "unexpected minimum block size");
    static_assert(kNumBins <= 64, "occupancy mask must hold one bit per bin");

    static std::size_t block_size_of(const BlockHeader* block) noexcept {
        return block->size_flags & kSizeMask;
    }
    static bool is_in_use(const BlockHeader* block) noexcept {
        return (block->size_flags & kFlagInUse) != 0;
    }
    static bool is_sentinel(const BlockHeader* block) noexcept {
        return (block->size_flags & kFlagSentinel) != 0;
    }
    static FreeLinks* links_of(BlockHeader* block) noexcept {
        return reinterpret_cast<FreeLinks*>(reinterpret_cast<char*>(block) + kHeaderSize);
    }
    static BlockHeader* block_at(char* address) noexcept {
        return reinterpret_cast<BlockHeader*>(address);
    }

    static std::size_t round_up(std::size_t value, std::size_t alignment) noexcept;
    static std::size_t bin_index(std::size_t size) noexcept;
    static bool block_size_for(std::size_t size, std::size_t extra, std::size_t& out) noexcept;

    BlockHeader* find_fit_locked(std::size_t need) noexcept;
    bool create_arena_locked(std::size_t need) noexcept;
    BlockHeader* allocate_block_locked(std::size_t need) noexcept;
    void free_block_locked(BlockHeader* block) noexcept;
    void insert_free_locked(BlockHeader* block) noexcept;
    void unlink_free_locked(BlockHeader* block) noexcept;

    void* allocate_locked(std::size_t size, std::size_t alignment) noexcept;
    void deallocate_locked(void* ptr) noexcept;
    void record_allocation_locked(BlockHeader* block) noexcept;

    bool validate_locked(std::string* error) const;

    mutable std::mutex mutex_;
    std::vector<Arena> arenas_;
    BlockHeader* bins_[kNumBins] = {};
    std::uint64_t bin_mask_ = 0; // bit i set iff bins_[i] is non-empty
    std::unordered_map<void*, AlignedInfo> aligned_;
    std::size_t arena_size_;
    std::size_t mapped_bytes_ = 0;
    std::size_t live_bytes_ = 0;
    std::size_t peak_live_bytes_ = 0;
    std::size_t live_blocks_ = 0;
    std::size_t total_allocations_ = 0;
    std::size_t total_frees_ = 0;
};

} // namespace mem
