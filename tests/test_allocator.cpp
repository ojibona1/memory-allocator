#include "allocator.hpp"
#include "stl_allocator.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

void report_failure(const char* file, int line, const char* expression) {
    std::fprintf(stderr, "  FAIL %s:%d: %s\n", file, line, expression);
    ++g_failures;
}

#define CHECK(cond) \
    do { \
        if (!(cond)) report_failure(__FILE__, __LINE__, #cond); \
    } while (0)

#define CHECK_VALID(allocator) \
    do { \
        std::string error_; \
        if (!(allocator).validate(&error_)) { \
            std::fprintf(stderr, "  FAIL validate at %s:%d: %s\n", __FILE__, __LINE__, error_.c_str()); \
            ++g_failures; \
        } \
    } while (0)

void fill_pattern(void* ptr, std::size_t size, std::uint8_t seed) {
    auto* bytes = static_cast<std::uint8_t*>(ptr);
    for (std::size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<std::uint8_t>(seed + i * 31u);
    }
}

bool check_pattern(const void* ptr, std::size_t size, std::uint8_t seed) {
    const auto* bytes = static_cast<const std::uint8_t*>(ptr);
    for (std::size_t i = 0; i < size; ++i) {
        if (bytes[i] != static_cast<std::uint8_t>(seed + i * 31u)) return false;
    }
    return true;
}

bool is_aligned(const void* ptr, std::size_t alignment) {
    return (reinterpret_cast<std::uintptr_t>(ptr) % alignment) == 0;
}

struct TrackedAllocation {
    void* ptr;
    std::size_t size;
    std::uint8_t seed;
};

std::size_t random_size(std::mt19937_64& rng) {
    const std::uint64_t bucket = rng() % 100;
    if (bucket < 70) return 1 + static_cast<std::size_t>(rng() % 128);
    if (bucket < 95) return 1 + static_cast<std::size_t>(rng() % 4096);
    return 4096 + static_cast<std::size_t>(rng() % (128 * 1024));
}

void test_basic_allocate() {
    mem::Allocator allocator;
    const std::size_t sizes[] = {0, 1, 7, 8, 15, 16, 17, 31, 32, 33, 63, 64,
                                 100, 255, 256, 1000, 4096, 65536};
    std::vector<std::pair<void*, std::size_t>> live;

    std::uint8_t seed = 1;
    for (std::size_t size : sizes) {
        void* ptr = allocator.allocate(size);
        CHECK(ptr != nullptr);
        if (ptr == nullptr) continue;
        CHECK(is_aligned(ptr, mem::Allocator::kAlignment));
        fill_pattern(ptr, size, seed);
        live.emplace_back(ptr, size);
        ++seed;
        CHECK_VALID(allocator);
    }

    seed = 1;
    for (const auto& entry : live) {
        if (entry.second > 0) CHECK(check_pattern(entry.first, entry.second, seed));
        ++seed;
    }

    for (const auto& entry : live) allocator.deallocate(entry.first);

    const auto stats = allocator.stats();
    CHECK(stats.live_bytes == 0);
    CHECK(stats.allocated_blocks == 0);
    CHECK(stats.total_allocations == live.size());
    CHECK(stats.total_frees == live.size());
    CHECK_VALID(allocator);
}

void test_stats_and_arena_layout() {
    mem::Allocator allocator;
    auto initial = allocator.stats();
    CHECK(initial.live_bytes == 0);
    CHECK(initial.mapped_bytes == 0);
    CHECK(initial.free_blocks == 0);
    CHECK(initial.total_allocations == 0);

    void* first = allocator.allocate(100);   // 128-byte block -> 112 usable
    void* second = allocator.allocate(1000); // 1024-byte block -> 1008 usable
    CHECK(first != nullptr);
    CHECK(second != nullptr);

    auto live = allocator.stats();
    CHECK(live.allocated_blocks == 2);
    CHECK(live.live_bytes == 112 + 1008);
    CHECK(live.peak_live_bytes == live.live_bytes);
    CHECK(live.total_allocations == 2);
    CHECK(live.free_blocks == 1);
    CHECK(live.mapped_bytes % 4096 == 0);

    allocator.deallocate(first);
    allocator.deallocate(second);

    auto freed = allocator.stats();
    CHECK(freed.live_bytes == 0);
    CHECK(freed.allocated_blocks == 0);
    CHECK(freed.total_frees == 2);
    CHECK(freed.free_blocks == 1); // everything coalesced back into one block
    CHECK(freed.free_bytes == freed.mapped_bytes - 16); // minus the arena sentinel
    CHECK_VALID(allocator);
}

void test_reuse_and_coalescing() {
    mem::Allocator allocator(1 << 20);
    void* first = allocator.allocate(4096);
    CHECK(first != nullptr);
    const std::size_t mapped = allocator.stats().mapped_bytes;
    allocator.deallocate(first);

    for (int i = 0; i < 1000; ++i) {
        void* again = allocator.allocate(4096);
        CHECK(again == first);
        CHECK(allocator.stats().mapped_bytes == mapped);
        allocator.deallocate(again);
    }

    // Three 64 KiB blocks coalesce back into the wilderness, so a single
    // 192 KiB allocation fits without mapping another arena.
    void* blocks[3];
    for (void*& block : blocks) {
        block = allocator.allocate(64 * 1024);
        CHECK(block != nullptr);
    }
    CHECK(allocator.stats().mapped_bytes == mapped);
    for (void* block : blocks) allocator.deallocate(block);

    CHECK(allocator.stats().free_blocks == 1);
    void* big = allocator.allocate(192 * 1024);
    CHECK(big != nullptr);
    CHECK(allocator.stats().mapped_bytes == mapped);
    allocator.deallocate(big);
    CHECK_VALID(allocator);
}

void test_split_and_coalesce_edges() {
    mem::Allocator allocator(64 * 1024);
    void* blocks[8];
    for (std::size_t i = 0; i < 8; ++i) {
        blocks[i] = allocator.allocate(1000);
        CHECK(blocks[i] != nullptr);
        fill_pattern(blocks[i], 1000, static_cast<std::uint8_t>(i + 1));
    }

    for (std::size_t i = 1; i < 8; i += 2) {
        allocator.deallocate(blocks[i]);
        blocks[i] = nullptr;
        CHECK_VALID(allocator);
    }
    for (std::size_t i = 0; i < 8; i += 2) {
        CHECK(check_pattern(blocks[i], 1000, static_cast<std::uint8_t>(i + 1)));
        allocator.deallocate(blocks[i]);
        blocks[i] = nullptr;
        CHECK_VALID(allocator);
    }

    CHECK(allocator.stats().free_blocks == 1);
    CHECK(allocator.stats().live_bytes == 0);
    CHECK_VALID(allocator);
}

void test_alignment() {
    mem::Allocator allocator;
    const std::size_t alignments[] = {16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 65536};
    const std::size_t sizes[] = {1, 16, 100, 1024, 5000};

    std::vector<TrackedAllocation> live;
    std::uint8_t seed = 1;
    for (std::size_t alignment : alignments) {
        for (std::size_t size : sizes) {
            void* ptr = allocator.allocate(size, alignment);
            CHECK(ptr != nullptr);
            if (ptr == nullptr) continue;
            CHECK(is_aligned(ptr, alignment));
            fill_pattern(ptr, size, seed);
            live.push_back({ptr, size, seed});
            ++seed;
            if (seed == 0) seed = 1;
        }
    }

    for (const auto& entry : live) {
        CHECK(check_pattern(entry.ptr, entry.size, entry.seed));
        allocator.deallocate(entry.ptr);
    }

    CHECK(allocator.stats().live_bytes == 0);
    CHECK(allocator.stats().allocated_blocks == 0);
    CHECK_VALID(allocator);
}

void test_realloc() {
    mem::Allocator allocator;
    void* ptr = allocator.reallocate(nullptr, 100);
    CHECK(ptr != nullptr);
    fill_pattern(ptr, 100, 7);

    ptr = allocator.reallocate(ptr, 200); // grow
    CHECK(ptr != nullptr);
    CHECK(check_pattern(ptr, 100, 7));
    fill_pattern(ptr, 200, 7);

    const std::size_t before_shrink = allocator.stats().live_bytes;
    ptr = allocator.reallocate(ptr, 50); // shrink in place
    CHECK(ptr != nullptr);
    CHECK(check_pattern(ptr, 50, 7));
    CHECK(allocator.stats().live_bytes < before_shrink);

    ptr = allocator.reallocate(ptr, 4000); // shrink split then grow (moves)
    CHECK(ptr != nullptr);
    CHECK(check_pattern(ptr, 50, 7));
    CHECK(allocator.stats().live_bytes >= 4000);

    CHECK(allocator.reallocate(ptr, 0) == nullptr);
    CHECK(allocator.stats().live_bytes == 0);
    CHECK(allocator.stats().allocated_blocks == 0);

    // Over-aligned blocks keep their alignment and contents across reallocs.
    void* aligned = allocator.allocate(128, 256);
    CHECK(aligned != nullptr);
    CHECK(is_aligned(aligned, 256));
    fill_pattern(aligned, 128, 9);

    aligned = allocator.reallocate(aligned, 4096);
    CHECK(aligned != nullptr);
    CHECK(is_aligned(aligned, 256));
    CHECK(check_pattern(aligned, 128, 9));

    aligned = allocator.reallocate(aligned, 64);
    CHECK(aligned != nullptr);
    CHECK(is_aligned(aligned, 256));
    CHECK(check_pattern(aligned, 64, 9));
    allocator.deallocate(aligned);

    // Raising the alignment on realloc relocates the block.
    void* raised = allocator.allocate(64);
    CHECK(raised != nullptr);
    fill_pattern(raised, 64, 11);
    raised = allocator.reallocate(raised, 64, 1024);
    CHECK(raised != nullptr);
    CHECK(is_aligned(raised, 1024));
    CHECK(check_pattern(raised, 64, 11));
    allocator.deallocate(raised);

    CHECK(allocator.stats().live_bytes == 0);
    CHECK_VALID(allocator);
}

void test_growth_and_large_allocations() {
    mem::Allocator allocator(4096); // one page arenas: forces repeated growth
    const std::size_t sizes[] = {5000, 3, 9000, 64, 100000, 17};
    std::vector<TrackedAllocation> live;

    std::uint8_t seed = 1;
    for (std::size_t size : sizes) {
        void* ptr = allocator.allocate(size);
        CHECK(ptr != nullptr);
        if (ptr == nullptr) continue;
        fill_pattern(ptr, size, seed);
        live.push_back({ptr, size, seed});
        ++seed;
        CHECK_VALID(allocator);
    }

    CHECK(allocator.stats().mapped_bytes > 4096 * 3);

    for (const auto& entry : live) {
        CHECK(check_pattern(entry.ptr, entry.size, entry.seed));
        allocator.deallocate(entry.ptr);
    }
    CHECK(allocator.stats().live_bytes == 0);
    CHECK_VALID(allocator);
}

void test_random_stress() {
    mem::Allocator allocator(16 * 1024); // small arenas force many of them
    std::mt19937_64 rng(0x5EED1234);
    std::vector<TrackedAllocation> live;
    std::uint8_t seed = 1;

    for (int iteration = 0; iteration < 20000; ++iteration) {
        const int op = static_cast<int>(rng() % 100);
        if (live.empty() || op < 45) {
            const std::size_t size = random_size(rng);
            void* ptr = allocator.allocate(size);
            CHECK(ptr != nullptr);
            if (ptr == nullptr) continue;
            fill_pattern(ptr, size, seed);
            live.push_back({ptr, size, seed});
            ++seed;
            if (seed == 0) seed = 1;
        } else if (op < 80) {
            const std::size_t index = static_cast<std::size_t>(rng() % live.size());
            const TrackedAllocation entry = live[index];
            CHECK(check_pattern(entry.ptr, entry.size, entry.seed));
            allocator.deallocate(entry.ptr);
            live[index] = live.back();
            live.pop_back();
        } else {
            const std::size_t index = static_cast<std::size_t>(rng() % live.size());
            const TrackedAllocation entry = live[index];
            const std::size_t new_size = random_size(rng);
            CHECK(check_pattern(entry.ptr, entry.size, entry.seed));
            void* grown = allocator.reallocate(entry.ptr, new_size);
            CHECK(grown != nullptr);
            if (grown == nullptr) {
                allocator.deallocate(entry.ptr);
                live[index] = live.back();
                live.pop_back();
                continue;
            }
            const std::size_t keep = std::min(entry.size, new_size);
            CHECK(check_pattern(grown, keep, entry.seed));
            fill_pattern(grown, new_size, entry.seed);
            live[index] = {grown, new_size, entry.seed};
        }

        if (iteration % 5000 == 0) CHECK_VALID(allocator);
    }

    for (const auto& entry : live) {
        CHECK(check_pattern(entry.ptr, entry.size, entry.seed));
        allocator.deallocate(entry.ptr);
    }

    const auto stats = allocator.stats();
    CHECK(stats.live_bytes == 0);
    CHECK(stats.allocated_blocks == 0);
    CHECK(stats.total_allocations == stats.total_frees);
    CHECK_VALID(allocator);
}

void test_multithreaded() {
    mem::Allocator allocator(64 * 1024);
    const int thread_count = 8;
    const int ops_per_thread = 10000;
    std::atomic<bool> ok{true};
    std::vector<std::thread> threads;
    threads.reserve(thread_count);

    for (int id = 0; id < thread_count; ++id) {
        threads.emplace_back([&, id] {
            std::mt19937_64 rng(0x9E3779B97F4A7C15ULL * static_cast<std::uint64_t>(id + 1));
            std::vector<TrackedAllocation> live;
            std::uint8_t seed = static_cast<std::uint8_t>(id * 37 + 1);
            if (seed == 0) seed = 1;

            for (int i = 0; i < ops_per_thread; ++i) {
                const int op = static_cast<int>(rng() % 100);
                if (live.empty() || op < 50) {
                    std::size_t size = 1 + static_cast<std::size_t>(rng() % 512);
                    if (rng() % 20 == 0) size = 1 + static_cast<std::size_t>(rng() % 16384);
                    void* ptr = allocator.allocate(size);
                    if (ptr == nullptr) {
                        ok.store(false);
                        continue;
                    }
                    fill_pattern(ptr, size, seed);
                    live.push_back({ptr, size, seed});
                    ++seed;
                    if (seed == 0) seed = 1;
                } else if (op < 80) {
                    const std::size_t index = static_cast<std::size_t>(rng() % live.size());
                    const TrackedAllocation entry = live[index];
                    if (!check_pattern(entry.ptr, entry.size, entry.seed)) ok.store(false);
                    allocator.deallocate(entry.ptr);
                    live[index] = live.back();
                    live.pop_back();
                } else {
                    const std::size_t index = static_cast<std::size_t>(rng() % live.size());
                    auto& entry = live[index];
                    const std::size_t new_size = 1 + static_cast<std::size_t>(rng() % 1024);
                    if (!check_pattern(entry.ptr, entry.size, entry.seed)) ok.store(false);
                    void* grown = allocator.reallocate(entry.ptr, new_size);
                    if (grown == nullptr) {
                        ok.store(false);
                        allocator.deallocate(entry.ptr);
                        live[index] = live.back();
                        live.pop_back();
                        continue;
                    }
                    const std::size_t keep = std::min(entry.size, new_size);
                    if (!check_pattern(grown, keep, entry.seed)) ok.store(false);
                    fill_pattern(grown, new_size, entry.seed);
                    entry.ptr = grown;
                    entry.size = new_size;
                }
            }

            for (const auto& entry : live) {
                if (!check_pattern(entry.ptr, entry.size, entry.seed)) ok.store(false);
                allocator.deallocate(entry.ptr);
            }
        });
    }

    for (auto& thread : threads) thread.join();

    CHECK(ok.load());
    const auto stats = allocator.stats();
    CHECK(stats.live_bytes == 0);
    CHECK(stats.allocated_blocks == 0);
    CHECK(stats.total_allocations == stats.total_frees);
    CHECK_VALID(allocator);
}

void test_stl_allocator() {
    mem::Allocator allocator;
    {
        mem::StlAllocator<int> adapter(allocator);
        std::vector<int, mem::StlAllocator<int>> values(adapter);
        values.reserve(10000);
        for (int i = 0; i < 10000; ++i) values.push_back(i);
        CHECK(values.size() == 10000);
        CHECK(std::is_sorted(values.begin(), values.end()));
        std::reverse(values.begin(), values.end());
        CHECK(values.front() == 9999);
        std::sort(values.begin(), values.end());
        CHECK(values.back() == 9999);

        using Entry = std::pair<const int, std::string>;
        std::map<int, std::string, std::less<int>, mem::StlAllocator<Entry>> map(adapter);
        for (int i = 0; i < 100; ++i) map.emplace(i, "value-" + std::to_string(i));
        CHECK(map.size() == 100);
        CHECK(map.at(42) == "value-42");
    }
    CHECK(allocator.stats().live_bytes == 0);
    CHECK(allocator.stats().allocated_blocks == 0);
    CHECK_VALID(allocator);
}

void test_invalid_and_edge_cases() {
    mem::Allocator allocator;
    CHECK(allocator.allocate(16, 3) == nullptr);  // not a power of two
    CHECK(allocator.allocate(16, 0) == nullptr);  // zero alignment
    CHECK(allocator.allocate(std::numeric_limits<std::size_t>::max()) == nullptr);
    CHECK(allocator.allocate(std::numeric_limits<std::size_t>::max() - 64) == nullptr);

    allocator.deallocate(nullptr); // no-op
    CHECK(allocator.usable_size(nullptr) == 0);
    CHECK(allocator.stats().live_bytes == 0);

    void* zero = allocator.allocate(0);
    CHECK(zero != nullptr);
    CHECK(is_aligned(zero, mem::Allocator::kAlignment));
    allocator.deallocate(zero);

    void* ptr = allocator.allocate(100);
    CHECK(ptr != nullptr);
    const std::size_t usable = allocator.usable_size(ptr);
    CHECK(usable >= 100);
    std::memset(ptr, 0xAB, usable);
    allocator.deallocate(ptr);

    // A failed realloc must leave the original block untouched and alive.
    void* original = allocator.allocate(32);
    CHECK(original != nullptr);
    fill_pattern(original, 32, 7);
    CHECK(allocator.reallocate(original, std::numeric_limits<std::size_t>::max()) == nullptr);
    CHECK(check_pattern(original, 32, 7));
    allocator.deallocate(original);

    CHECK(allocator.stats().live_bytes == 0);
    CHECK(allocator.stats().allocated_blocks == 0);
    CHECK_VALID(allocator);
}

struct TestCase {
    const char* name;
    void (*fn)();
};

} // namespace

int main() {
    const TestCase tests[] = {
        {"basic allocate/deallocate", test_basic_allocate},
        {"stats and arena layout", test_stats_and_arena_layout},
        {"reuse and coalescing", test_reuse_and_coalescing},
        {"split/coalesce edges", test_split_and_coalesce_edges},
        {"alignment", test_alignment},
        {"realloc", test_realloc},
        {"growth and large allocations", test_growth_and_large_allocations},
        {"random stress", test_random_stress},
        {"multithreaded stress", test_multithreaded},
        {"STL allocator adapter", test_stl_allocator},
        {"invalid and edge cases", test_invalid_and_edge_cases},
    };

    int failed_tests = 0;
    for (const TestCase& test : tests) {
        const int before = g_failures;
        test.fn();
        const bool passed = g_failures == before;
        if (!passed) ++failed_tests;
        std::printf("[%s] %s\n", passed ? "PASS" : "FAIL", test.name);
    }

    const int test_count = static_cast<int>(sizeof(tests) / sizeof(tests[0]));
    if (failed_tests == 0) {
        std::printf("\nAll %d tests passed.\n", test_count);
        return 0;
    }
    std::printf("\n%d of %d tests failed (%d checks).\n", failed_tests, test_count, g_failures);
    return 1;
}
