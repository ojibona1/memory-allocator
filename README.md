# Memory Allocator (C++)

A general-purpose heap allocator written from scratch in C++17. It manages its
own memory obtained directly from the OS via `mmap`, maintains segregated free
lists with eager coalescing, and provides `allocate` / `deallocate` /
`reallocate` with arbitrary alignment support.

## Features

- `mmap`-backed arenas that grow on demand (configurable arena size)
- 16-byte boundary-tag block headers with in-band size/flag encoding
- 64 segregated free-list bins with an occupancy bitmask to skip empty bins
- First-fit allocation with block splitting and O(1) boundary-tag coalescing
- Over-aligned allocations (any power-of-two alignment, e.g. page-aligned buffers)
- `reallocate` with in-place shrinking and alignment preservation
- Thread-safe via a mutex; STL-compatible `mem::StlAllocator<T>` adapter
- Runtime statistics (`live_bytes`, `peak_live_bytes`, `mapped_bytes`, free/used
  block counts, allocation/free totals)
- `validate()` invariant checker used by the test suite
- CMake build defaulting to `Release` (`-O3`), self-contained tests (CTest), and
  a benchmark against system `malloc`

## Requirements

- C++17 compiler (`clang++` or `g++`)
- CMake 3.16+
- POSIX environment (macOS or Linux)

## Build, Test, Benchmark

```bash
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
./build/allocator_bench
```

The build defaults to `Release` if `CMAKE_BUILD_TYPE` is not set.

## Usage

```cpp
#include "allocator.hpp"
#include "stl_allocator.hpp"

mem::Allocator allocator;                    // 1 MiB arenas by default

void* p = allocator.allocate(1024);          // 16-byte aligned
void* q = allocator.allocate(4096, 4096);    // page aligned
p = allocator.reallocate(p, 4096);           // grows/moves, preserves bytes
allocator.deallocate(p);
allocator.deallocate(q);

auto stats = allocator.stats();              // live_bytes == 0 again

// STL containers
std::vector<int, mem::StlAllocator<int>> values((mem::StlAllocator<int>(allocator)));
values.push_back(42);
```

A failed allocation returns `nullptr` (`StlAllocator` converts that to
`std::bad_alloc`). `deallocate(nullptr)` is a no-op, `reallocate(nullptr, n)`
allocates, and `reallocate(p, 0)` frees `p` and returns `nullptr`. A zero-byte
`allocate(0)` returns a unique non-null pointer that must still be freed.

## How it works

### Arenas

Memory comes from `mmap(MAP_PRIVATE | MAP_ANONYMOUS)` in arenas (default 1 MiB,
rounded up to a page multiple). Each arena is one contiguous region:

```text
 arena base                                                    arena end
 ┌──────────────────────────────────────────────────────────┬─────────┐
 │ wild block (header + payload, starts out free)           │ sentinel│
 └──────────────────────────────────────────────────────────┴─────────┘
                                                         16-byte header,
                                                         permanently "in use"
```

The sentinel is always marked in use, so forward coalescing never walks past
an arena's end. When no free block fits a request, a new arena is mapped (sized
to fit oversized requests); when the allocator is destroyed, all arenas are
`munmap`ped.

### Blocks

Every block — allocated or free — starts with a 16-byte header:

```text
struct BlockHeader {
    size_t size_flags;  // total block size (incl. header); low bits: IN_USE, SENTINEL
    size_t prev_size;   // size of the physically previous block (0 for first)
};
```

Since every block size is a multiple of 16, the lowest four bits of `size_flags`
are free for flags. `prev_size` is kept up to date on every split and coalesce,
which lets `deallocate()` find the previous block in O(1) without a footer.

- Allocated block payload starts right after the header (16-byte aligned).
- Free blocks store `next` / `prev` free-list links in the first 16 bytes of
  their payload; the minimum block size is therefore 32 bytes.

```text
allocated:  [ size_flags | prev_size ][ user payload ... ]
free:       [ size_flags | prev_size ][ next | prev ][ ... unused ... ]
```

### Allocation

1. Round the request up to a block size: `align16(size + 16)`, minimum 32.
2. Map the size to a segregated bin (exact 16-byte steps for 32–128 bytes,
   four subdivisions per power of two above that, bin 63 for the rest).
3. Search that bin first-fit, then higher non-empty bins (skipped via a 64-bit
   occupancy mask); any block in a higher bin is guaranteed large enough.
4. If no block fits, map a new arena and retry.
5. Unlink the block; if the leftover would be at least 32 bytes, split it off
   and insert the remainder into its own bin.

### Deallocation and coalescing

1. Mark the block free.
2. If `prev_size != 0` and the previous physical block is free, unlink and
   merge it (backward coalescing).
3. If the next physical block is free (the sentinel is never free), unlink and
   merge it (forward coalescing).
4. Re-insert the merged block into its bin.

Coalescing is eager, so two adjacent free blocks never exist — `validate()`
checks this invariant along with block sizes, `prev_size` chains, free-list
links, bin placement, the occupancy mask, and stats totals.

### Alignment

Normal allocations are 16-byte aligned. For a larger power-of-two alignment,
the allocator reserves `alignment` extra bytes inside the block, returns an
aligned address within it, and records the owning block in a small side table
(only touched for over-aligned allocations, so the common path has no extra
overhead).

### Reallocation

`reallocate` returns the same pointer when the new size still fits and the
alignment requirement is met, splitting off trailing slack when possible.
Otherwise it allocates a new block, copies the bytes, and frees the old one.
If the new allocation fails, the original block is left untouched.

### Thread safety

All public operations lock an internal `std::mutex`. The test suite includes a
multithreaded stress test that runs clean under ThreadSanitizer.

## Benchmarking

Single-threaded, Apple M2 (macOS, AppleClang 21, `-O3`), each op is one
allocate + one deallocate, lower is better:

```bash
./build/allocator_bench
```

| Benchmark | system `malloc` (ns/op) | `mem::Allocator` (ns/op) | Speedup |
|---|---:|---:|---:|
| alloc+free 64 B | 17.8 | 47.9 | 0.37x |
| alloc+free 4 KiB | 17.1 | 40.2 | 0.42x |
| batch 1000 × 64 B (LIFO) | 17.9 | 48.3 | 0.37x |
| churn pool 4096, 8–1024 B | 65.0 | 55.5 | 1.17x |

The allocator is slower on trivial single-block patterns because every call
takes a global mutex and macOS `malloc` has a highly tuned per-thread fast
path. It wins on the mixed-size churn workload, where the segregated bins
avoid the system allocator's more general bookkeeping. The primary goal here
is a clear, correct, verifiable implementation — see next steps below for how
production allocators close the remaining gap.

## Project structure

```text
.
├── CMakeLists.txt
├── src/
│   ├── allocator.hpp        # Allocator class and public API
│   ├── allocator.cpp        # Arenas, free lists, splitting/coalescing, validation
│   └── stl_allocator.hpp    # std::allocator-compatible adapter (header-only)
├── tests/
│   └── test_allocator.cpp   # Unit, stress, multithreaded, and STL tests
└── bench/
    └── benchmark.cpp        # Comparison against system malloc
```

## Runtime complexity

| Operation | Cost |
|---|---|
| `allocate` (fit in request bin) | O(blocks in bin), typically O(1) |
| `allocate` (empty request bin) | O(64) mask scan + O(1) |
| `allocate` (new arena) | `mmap` syscall + O(1) |
| `deallocate` | O(1) (coalescing and bin insert are constant-time) |
| `usable_size` | O(1) |
| `stats` | O(free blocks) |
| `validate` | O(blocks + free-list lengths) |

## Limitations / possible next steps

- A single global mutex serializes all threads; per-thread caches or
  thread-local bins would remove contention
- Arenas are never returned to the OS before destruction (no `madvise`/trim)
- No shrinking of underutilized arenas and no background compaction
- Over-aligned allocations use a hash-map side table rather than an in-block
  back-pointer
- No debug canaries / poisoning / leak tracking
