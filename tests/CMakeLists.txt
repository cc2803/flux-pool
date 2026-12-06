include(FetchContent)
include(GoogleTest)

# GoogleTest is always built from source so that it is compiled with exactly the
# same sanitizer flags as the code under test (see cmake/FluxCompilerOptions.cmake).
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)

FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
    URL_HASH SHA256=65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c)
FetchContent_MakeAvailable(googletest)

# flux_add_test(<name> SOURCES <files...>)
#
# Builds one GoogleTest executable per component and registers each TEST()
# with CTest individually. PRE_TEST discovery defers enumerating the tests to
# `ctest` time, which keeps cross-compiles and sanitizer builds working.
function(flux_add_test name)
    cmake_parse_arguments(PARSE_ARGV 1 ARG "" "TIMEOUT" "SOURCES")
    if(NOT ARG_TIMEOUT)
        set(ARG_TIMEOUT 300)
    endif()

    add_executable(${name} ${ARG_SOURCES})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(${name} PRIVATE flux::flux flux::project_options GTest::gtest_main)

    gtest_discover_tests(${name}
        DISCOVERY_MODE PRE_TEST
        PROPERTIES TIMEOUT ${ARG_TIMEOUT})
endfunction()

flux_add_test(flux_core_tests SOURCES test_backoff.cpp)
flux_add_test(flux_mpmc_queue_tests SOURCES test_mpmc_queue.cpp)
flux_add_test(flux_mpmc_stress_tests SOURCES test_mpmc_stress.cpp TIMEOUT 600)
flux_add_test(flux_deque_tests SOURCES test_work_stealing_deque.cpp TIMEOUT 600)
flux_add_test(flux_thread_pool_tests SOURCES test_thread_pool.cpp TIMEOUT 600)
