cmake_minimum_required(VERSION 3.16)
project(mp3_conformance CXX)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(ENABLE_WERROR "Treat warnings as errors" OFF)

if(ENABLE_SANITIZERS)
    message(STATUS "Building with AddressSanitizer and UndefinedBehaviorSanitizer")
    # The OpenCore fixed-point DSP intentionally left-shifts negative values in
    # ~100 places (documented in src/opencore-mp3dec/CHANGES.md). This harness
    # runs the DSP, so disable only the shift-base check; UBSan still catches
    # the bugs that matter (OOB indexing, shift-by-width, etc.).
    # -fno-sanitize-recover makes any other UBSan report abort the process
    # instead of printing and exiting 0, so a test cannot pass over UB.
    set(SANITIZER_FLAGS
        "-fsanitize=address,undefined -fno-sanitize=shift-base -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${SANITIZER_FLAGS}")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${SANITIZER_FLAGS}")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${SANITIZER_FLAGS}")
endif()

# Build micro_mp3 as a host library.
# Layer I and II and free-format decoding are off by default in the library;
# build them here so they are exercised (pass -DMICRO_MP3_LAYER12=OFF and
# -DMICRO_MP3_FREE_FORMAT=OFF for the default configuration)
option(MICRO_MP3_LAYER12 "Decode MPEG Layer I and II" ON)
option(MICRO_MP3_FREE_FORMAT "Decode free-format streams" ON)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../.. micro-mp3-build)

add_executable(conformance conformance.cpp)
target_link_libraries(conformance PRIVATE micro_mp3)

add_executable(analyze analyze.cpp)
target_link_libraries(analyze PRIVATE micro_mp3)

# Small-output-buffer check (run_conformance.sh --partial)
add_executable(partial partial.cpp)
target_link_libraries(partial PRIVATE micro_mp3)

foreach(tool conformance partial)
    target_compile_options(${tool} PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wshadow
        -Wconversion
        -Wsign-conversion
        $<$<BOOL:${ENABLE_WERROR}>:-Werror>
    )
endforeach()
