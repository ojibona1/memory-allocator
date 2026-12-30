cmake_minimum_required(VERSION 3.16)

project(MemoryAllocator LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_library(memory_allocator STATIC
    src/allocator.cpp
)
target_include_directories(memory_allocator PUBLIC src)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(memory_allocator PRIVATE -Wall -Wextra -Wpedantic)
endif()

find_package(Threads REQUIRED)

enable_testing()

add_executable(allocator_tests
    tests/test_allocator.cpp
)
target_link_libraries(allocator_tests PRIVATE memory_allocator Threads::Threads)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(allocator_tests PRIVATE -Wall -Wextra -Wpedantic)
endif()
add_test(NAME allocator_tests COMMAND allocator_tests)

add_executable(allocator_bench
    bench/benchmark.cpp
)
target_link_libraries(allocator_bench PRIVATE memory_allocator)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(allocator_bench PRIVATE -Wall -Wextra -Wpedantic)
endif()
