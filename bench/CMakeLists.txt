# Benchmark harness. Built in every configuration so it stays compiling, but
# only Release (-O3) numbers are meaningful; the harness prints the build type.

add_library(flux_bench_common STATIC bench_common.cpp)
target_include_directories(flux_bench_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(flux_bench_common
    PUBLIC flux::flux
    PRIVATE flux::project_options)

add_executable(flux_bench_queue bench_queue.cpp)
target_link_libraries(flux_bench_queue PRIVATE flux_bench_common flux::project_options)

add_executable(flux_bench_thread_pool bench_thread_pool.cpp)
target_link_libraries(flux_bench_thread_pool PRIVATE flux_bench_common flux::project_options)

# Smoke-run both harnesses as tests so CI (including the sanitizer jobs)
# exercises the benchmark code paths, not just the library.
if(FLUX_BUILD_TESTS)
    add_test(NAME bench.queue.smoke COMMAND flux_bench_queue --quick)
    add_test(NAME bench.thread_pool.smoke COMMAND flux_bench_thread_pool --quick)
    set_tests_properties(bench.queue.smoke bench.thread_pool.smoke PROPERTIES TIMEOUT 600)
endif()
