# Benchmarks for the order book.
#
# From the top level (the usual way; bench/run.sh does this):
#   cmake -S . -B build/bench -G Ninja -DCMAKE_BUILD_TYPE=Release -DEXCHANGE_BUILD_BENCH=ON -DEXCHANGE_BUILD_TESTS=OFF
#   cmake --build build/bench --target order_book_bench
#   ./build/bench/bench/order_book_bench
#
# Also works standalone, without configuring the rest of the project:
#   cmake -S bench -B build/bench-standalone -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build/bench-standalone && ./build/bench-standalone/order_book_bench

cmake_minimum_required(VERSION 3.20)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(exchange_bench LANGUAGES CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
    list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/../cmake)
endif()

# Same warnings and Release flags (-O3 -march=native -fno-exceptions) as the engine itself,
# so the benchmark measures the code the way it is really built.
if(NOT TARGET exchange_options)
    include(ProjectOptions)
endif()
if(NOT CMAKE_BUILD_TYPE STREQUAL "Release")
    message(WARNING "Benchmarking a ${CMAKE_BUILD_TYPE} build: numbers will be meaningless (Debug adds sanitizers)")
endif()

include(FetchContent)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE) # don't clash with the GoogleTest under tests/
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)
FetchContent_Declare(googlebenchmark
    URL https://github.com/google/benchmark/archive/refs/tags/v1.9.4.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(googlebenchmark)

add_executable(order_book_bench order_book_bench.cpp)
target_include_directories(order_book_bench PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_link_libraries(order_book_bench PRIVATE exchange_options benchmark::benchmark)

# Multi-symbol benchmark: real engine books vs a std-library reference book (see multi_symbol_bench.cpp).
# Built with larger book capacities than the defaults so the working set can outgrow the CPU caches:
# 1 << 18 resting orders is 16 MiB per slab. Note the per-book slabs scale with the number of symbols.
add_executable(multi_symbol_bench multi_symbol_bench.cpp)
target_include_directories(multi_symbol_bench PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_compile_definitions(multi_symbol_bench PRIVATE
    EXCHANGE_MAX_RESTING_ORDERS=262144
    EXCHANGE_MAX_LEVELS=4096)
target_link_libraries(multi_symbol_bench PRIVATE exchange_options benchmark::benchmark)
