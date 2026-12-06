# Compiler configuration shared by every first-party target (tests, benchmarks).
#
# * Sanitizers are applied globally (add_compile_options/add_link_options) so that
#   third-party code such as GoogleTest is instrumented too. Mixing instrumented
#   and uninstrumented code produces false positives under ThreadSanitizer.
# * Warnings and optimisation flags live on the `flux::project_options` INTERFACE
#   target so they only apply to code we own, never to fetched dependencies.

include_guard(GLOBAL)

set(_flux_gnu_like "$<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>>")

# ---------------------------------------------------------------------------
# Sanitizers (global)
# ---------------------------------------------------------------------------
if(FLUX_ENABLE_TSAN OR FLUX_ENABLE_ASAN)
    if(MSVC)
        message(FATAL_ERROR "Sanitizer presets are only supported with GCC/Clang")
    endif()
    if(MINGW)
        message(FATAL_ERROR "MinGW toolchains do not ship sanitizer runtimes; use a Linux/macOS toolchain")
    endif()
endif()

if(FLUX_ENABLE_TSAN)
    message(STATUS "flux: ThreadSanitizer enabled")
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=thread)
    # GCC warns (-Wtsan) that TSan does not model std::atomic_thread_fence. The
    # only fences in the library are the seq_cst store-load fences in
    # detail::event_count; they order a wake-up handshake and are not relied on
    # for any happens-before edge that TSan needs to see (data is always
    # published through release/acquire operations), so the warning is noise.
    add_compile_options($<$<CXX_COMPILER_ID:GNU>:-Wno-tsan>)
endif()

if(FLUX_ENABLE_ASAN)
    message(STATUS "flux: AddressSanitizer + UndefinedBehaviorSanitizer enabled")
    add_compile_options(
        -fsanitize=address,undefined
        -fno-sanitize-recover=undefined
        -fno-omit-frame-pointer
        -g)
    add_link_options(-fsanitize=address,undefined)
endif()

# ---------------------------------------------------------------------------
# Project options (warnings + optimisation) for first-party targets only
# ---------------------------------------------------------------------------
add_library(flux_project_options INTERFACE)
add_library(flux::project_options ALIAS flux_project_options)

target_compile_features(flux_project_options INTERFACE cxx_std_20)

set(_flux_gnu_warnings
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wconversion
    -Wsign-conversion
    -Wold-style-cast
    -Wnon-virtual-dtor
    -Woverloaded-virtual
    -Wcast-align
    -Wnull-dereference
    -Wdouble-promotion
    -Wformat=2
    -Wimplicit-fallthrough
    -Wmissing-declarations)

set(_flux_msvc_warnings /W4 /permissive- /Zc:__cplusplus)

target_compile_options(flux_project_options INTERFACE
    "$<${_flux_gnu_like}:${_flux_gnu_warnings}>"
    "$<$<CXX_COMPILER_ID:MSVC>:${_flux_msvc_warnings}>"
    # The brief requires -O3 for optimised builds; CMake's GCC default for Release
    # already uses it, but state it explicitly so it can never silently regress.
    "$<$<AND:${_flux_gnu_like},$<CONFIG:Release>>:-O3>")

if(FLUX_WARNINGS_AS_ERRORS)
    target_compile_options(flux_project_options INTERFACE
        "$<${_flux_gnu_like}:-Werror>"
        "$<$<CXX_COMPILER_ID:MSVC>:/WX>")
endif()
