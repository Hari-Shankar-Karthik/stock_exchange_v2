include(FetchContent)
FetchContent_Declare(googlebenchmark
    URL https://github.com/google/benchmark/archive/refs/tags/v1.9.4.tar.gz)
set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googlebenchmark)

function(add_exchange_bench name)
    add_executable(${name} ${ARGN})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(${name} PRIVATE exchange_lib benchmark::benchmark_main)
endfunction()

add_exchange_bench(buddy_arena_bench utils/buddy_arena_bench.cpp)

add_exchange_bench(order_flow_bench book/order_flow_bench.cpp)
target_compile_definitions(order_flow_bench PRIVATE EXCHANGE_MAX_LEVELS=16384 EXCHANGE_MAX_RESTING_ORDERS=131072)
