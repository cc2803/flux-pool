cmake_minimum_required(VERSION 3.25)

project(flux_pool
    VERSION 0.1.0
    DESCRIPTION "Header-only C++20 lock-free MPMC ring buffer and work-stealing thread pool"
    LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(FLUX_BUILD_TESTS "Build the GoogleTest suite" ${PROJECT_IS_TOP_LEVEL})
option(FLUX_BUILD_BENCHMARKS "Build the benchmark harness" ${PROJECT_IS_TOP_LEVEL})
option(FLUX_WARNINGS_AS_ERRORS "Treat compiler warnings as errors in project targets" ${PROJECT_IS_TOP_LEVEL})
option(FLUX_ENABLE_TSAN "Instrument every target with ThreadSanitizer (-fsanitize=thread)" OFF)
option(FLUX_ENABLE_ASAN "Instrument every target with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
set(FLUX_CACHE_LINE_SIZE 64 CACHE STRING "Cache-line size in bytes used for padding/alignment")

if(FLUX_ENABLE_TSAN AND FLUX_ENABLE_ASAN)
    message(FATAL_ERROR "FLUX_ENABLE_TSAN and FLUX_ENABLE_ASAN are mutually exclusive")
endif()

if(PROJECT_IS_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    message(STATUS "No build type selected, defaulting to Release")
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
endif()

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(FluxCompilerOptions)

# ---------------------------------------------------------------------------
# Library: header-only INTERFACE target
# ---------------------------------------------------------------------------
include(GNUInstallDirs)
find_package(Threads REQUIRED)

add_library(flux INTERFACE)
add_library(flux::flux ALIAS flux)

target_include_directories(flux INTERFACE
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_features(flux INTERFACE cxx_std_20)
target_compile_definitions(flux INTERFACE FLUX_CACHE_LINE_SIZE=${FLUX_CACHE_LINE_SIZE})
target_link_libraries(flux INTERFACE Threads::Threads)

# ---------------------------------------------------------------------------
# Tests and benchmarks
# ---------------------------------------------------------------------------
if(FLUX_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(FLUX_BUILD_BENCHMARKS)
    add_subdirectory(bench)
endif()

# ---------------------------------------------------------------------------
# Installation / package export (find_package(flux_pool) for consumers)
# ---------------------------------------------------------------------------
include(CMakePackageConfigHelpers)

install(TARGETS flux EXPORT flux_poolTargets)
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT flux_poolTargets
    NAMESPACE flux::
    DESTINATION ${CMAKE_INSTALL_DATADIR}/flux_pool)

configure_package_config_file(
    cmake/flux_poolConfig.cmake.in
    ${PROJECT_BINARY_DIR}/flux_poolConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_DATADIR}/flux_pool)
write_basic_package_version_file(
    ${PROJECT_BINARY_DIR}/flux_poolConfigVersion.cmake
    COMPATIBILITY SameMajorVersion
    ARCH_INDEPENDENT)
install(FILES
    ${PROJECT_BINARY_DIR}/flux_poolConfig.cmake
    ${PROJECT_BINARY_DIR}/flux_poolConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_DATADIR}/flux_pool)
