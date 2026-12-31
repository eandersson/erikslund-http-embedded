# Fuzz targets: the library as GCC builds it, plus sanitizers, driven by LLVM's libFuzzer runtime.
cmake_minimum_required(VERSION 3.31...4.3)
project(erikslund_http_fuzz LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(LIBFUZZER_RUNTIME "" CACHE FILEPATH "LLVM's libclang_rt.fuzzer archive")
if(NOT EXISTS "${LIBFUZZER_RUNTIME}")
    message(FATAL_ERROR "LIBFUZZER_RUNTIME does not name a libFuzzer archive: ${LIBFUZZER_RUNTIME}")
endif()

# Keep fortify OFF: its checked libc calls bypass ASan's interceptors and hide bad copies.
add_compile_options(
    -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all
    -fsanitize-coverage=trace-pc,trace-cmp -D_FORTIFY_SOURCE=0 -Wno-hardened)
add_link_options(-fsanitize=address,undefined)

# A broken contract must stop the target, or libFuzzer never sees it.
set(ERIKSLUND_HTTP_CONTRACT_SEMANTIC enforce CACHE STRING "" FORCE)
set(ERIKSLUND_HTTP_ZLIB ON CACHE STRING "" FORCE)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/.. ${CMAKE_CURRENT_BINARY_DIR}/library)

find_package(ZLIB REQUIRED)

add_library(fuzz_runtime OBJECT coverage_bridge.cpp)

foreach(target IN ITEMS request connection json text config)
    add_executable(fuzz_${target} fuzz_${target}.cpp $<TARGET_OBJECTS:fuzz_runtime>)
    target_include_directories(
        fuzz_${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        # Targets intentionally drive private components, as the tests do.
        ${CMAKE_CURRENT_SOURCE_DIR}/../src)
    target_compile_options(fuzz_${target} PRIVATE -Wall -Wextra -Wshadow -Wno-maybe-uninitialized
                                                  -fcontract-evaluation-semantic=enforce)
    target_link_libraries(fuzz_${target} PRIVATE erikslund_http ZLIB::ZLIB ${LIBFUZZER_RUNTIME})
    # -rdynamic lets ASan's interceptors reach libFuzzer's comparison hooks.
    target_link_options(fuzz_${target} PRIVATE -rdynamic -Wl,--wrap=__sanitizer_cov_trace_pc)
endforeach()
