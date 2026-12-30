#include "allocator.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct HeapOps {
    const char* name;
    void* ctx;
    void* (*alloc)(void*, std::size_t);
    void (*free)(void*, void*);
};

void* system_alloc(void*, std::size_t size) { return std::malloc(size == 0 ? 1 : size); }
void system_free(void*, void* ptr) { std::free(ptr); }

void* arena_alloc(void* ctx, std::size_t size) { return static_cast<mem::Allocator*>(ctx)->allocate(size); }
void arena_free(void* ctx, void* ptr) { static_cast<mem::Allocator*>(ctx)->deallocate(ptr); }

double ns_per_op(Clock::time_point start, Clock::time_point end, std::size_t ops) {
    return std::chrono::duration<double, std::nano>(end - start).count() / static_cast<double>(ops);
}

// Each iteration performs one allocate + one deallocate of a fixed size.
double benchmark_fixed(const HeapOps& heap, std::size_t iterations, std::size_t size) {
    const auto start = Clock::now();
    for (std::size_t i = 0; i < iterations; ++i) {
        void* ptr = heap.alloc(heap.ctx, size);
        if (ptr == nullptr) {
            std::fprintf(stderr, "allocation failed\n");
            std::exit(1);
        }
        *static_cast<volatile char*>(ptr) = static_cast<char>(i);
        heap.free(heap.ctx, ptr);
    }
    return ns_per_op(start, Clock::now(), iterations);
}

// Allocates a whole batch, then frees it in reverse order (LIFO).
double benchmark_batch(const HeapOps& heap, std::size_t iterations, std::size_t size, std::size_t batch) {
    std::vector<void*> blocks(batch);
    const auto start = Clock::now();
    for (std::size_t i = 0; i < iterations; ++i) {
        for (std::size_t j = 0; j < batch; ++j) {
            blocks[j] = heap.alloc(heap.ctx, size);
            if (blocks[j] == nullptr) {
                std::fprintf(stderr, "allocation failed\n");
                std::exit(1);
            }
            *static_cast<volatile char*>(blocks[j]) = static_cast<char>(j);
        }
        for (std::size_t j = batch; j-- > 0;) heap.free(heap.ctx, blocks[j]);
    }
    return ns_per_op(start, Clock::now(), iterations * batch);
}

// Keeps a pool of live blocks alive and churns one random slot per iteration
// with a random size in [8, 1024].
double benchmark_churn(const HeapOps& heap, std::size_t iterations, std::size_t pool_size) {
    std::vector<void*> pool(pool_size);
    std::mt19937_64 rng(0xC0FFEEULL);
    for (std::size_t i = 0; i < pool_size; ++i) {
        pool[i] = heap.alloc(heap.ctx, 8 + static_cast<std::size_t>(rng() % 1017));
        if (pool[i] == nullptr) {
            std::fprintf(stderr, "allocation failed\n");
            std::exit(1);
        }
        *static_cast<volatile char*>(pool[i]) = static_cast<char>(i);
    }

    const auto start = Clock::now();
    for (std::size_t i = 0; i < iterations; ++i) {
        const std::size_t slot = static_cast<std::size_t>(rng() % pool_size);
        heap.free(heap.ctx, pool[slot]);
        const std::size_t size = 8 + static_cast<std::size_t>(rng() % 1017);
        pool[slot] = heap.alloc(heap.ctx, size);
        if (pool[slot] == nullptr) {
            std::fprintf(stderr, "allocation failed\n");
            std::exit(1);
        }
        *static_cast<volatile char*>(pool[slot]) = static_cast<char>(i);
    }
    const double elapsed = ns_per_op(start, Clock::now(), iterations);

    for (void* ptr : pool) heap.free(heap.ctx, ptr);
    return elapsed;
}

struct BenchmarkResult {
    const char* label;
    double system_ns;
    double arena_ns;
};

void print_row(const BenchmarkResult& result) {
    const double ratio = result.system_ns / result.arena_ns;
    std::printf("%-34s %12.2f %18.2f %12.2fx\n",
                result.label, result.system_ns, result.arena_ns, ratio);
}

} // namespace

int main() {
    mem::Allocator allocator(1 << 20);
    const HeapOps system_heap{"system malloc/free", nullptr, system_alloc, system_free};
    const HeapOps arena_heap{"mem::Allocator", &allocator, arena_alloc, arena_free};

    const std::size_t fixed_iterations = 4'000'000;
    const std::size_t batch_iterations = 2'000;
    const std::size_t batch_size = 1000;
    const std::size_t churn_iterations = 4'000'000;
    const std::size_t churn_pool = 4096;

    std::vector<BenchmarkResult> results;
    auto run = [&](const char* label, auto&& fn) {
        const double system_ns = fn(system_heap);
        const double arena_ns = fn(arena_heap);
        results.push_back({label, system_ns, arena_ns});
    };

    run("alloc+free 64 B", [&](const HeapOps& heap) { return benchmark_fixed(heap, fixed_iterations, 64); });
    run("alloc+free 4 KiB", [&](const HeapOps& heap) { return benchmark_fixed(heap, fixed_iterations / 4, 4096); });
    run("batch 1000 x 64 B (LIFO)", [&](const HeapOps& heap) { return benchmark_batch(heap, batch_iterations, 64, batch_size); });
    run("churn pool 4096, 8..1024 B", [&](const HeapOps& heap) { return benchmark_churn(heap, churn_iterations, churn_pool); });

    std::printf("%-34s %12s %18s %12s\n", "Benchmark", "malloc ns/op", "Allocator ns/op", "speedup");
    std::printf("%s\n", std::string(82, '-').c_str());
    for (const BenchmarkResult& result : results) print_row(result);
    std::printf("\nLower is better; each op = one allocate + one deallocate. "
                "Built with -O3 (Release).\n");

    const auto stats = allocator.stats();
    std::printf("Allocator after benchmark: live_bytes=%zu mapped_bytes=%zu\n",
                stats.live_bytes, stats.mapped_bytes);
    return stats.live_bytes == 0 ? 0 : 1;
}
