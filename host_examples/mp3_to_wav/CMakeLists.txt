cmake_minimum_required(VERSION 3.16)
project(mp3_to_wav CXX)

# Set C++ standard
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Option to enable sanitizers for debugging
option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

# Treat warnings as errors (also picked up by the micro_mp3 library build below)
option(ENABLE_WERROR "Treat warnings as errors" OFF)

# Configure sanitizers if enabled
if(ENABLE_SANITIZERS)
    message(STATUS "Building with AddressSanitizer and UndefinedBehaviorSanitizer")
    # The OpenCore fixed-point DSP intentionally left-shifts negative values in
    # ~100 places (documented in src/opencore-mp3dec/CHANGES.md), so disable only
    # UBSan's shift-base check. -fno-sanitize-recover makes any other UBSan
    # report abort the process instead of printing and exiting 0.
    set(SANITIZER_FLAGS
        "-fsanitize=address,undefined -fno-sanitize=shift-base -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${SANITIZER_FLAGS}")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${SANITIZER_FLAGS}")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${SANITIZER_FLAGS}")
endif()

# Add micro-mp3 as a subdirectory
# This will build it as a standard library (not ESP-IDF component)
# Layer I and II and free-format decoding are off by default in the library;
# build them here so they are exercised (pass -DMICRO_MP3_LAYER12=OFF and
# -DMICRO_MP3_FREE_FORMAT=OFF for the default configuration)
option(MICRO_MP3_LAYER12 "Decode MPEG Layer I and II" ON)
option(MICRO_MP3_FREE_FORMAT "Decode free-format streams" ON)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../.. micro-mp3-build)

# Create mp3_to_wav executable
add_executable(mp3_to_wav
    mp3_to_wav.cpp
    wav_writer.cpp
)

# Link against micro_mp3 library
target_link_libraries(mp3_to_wav PRIVATE
    micro_mp3
)

# Warning flags for the mp3_to_wav executable itself (the library's own flags
# are set in cmake/host.cmake). ENABLE_WERROR is defined above.
target_compile_options(mp3_to_wav PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wconversion
    -Wsign-conversion
    -Wdouble-promotion
    -Wformat=2
    -Wimplicit-fallthrough
    # Any function not declared in a header must be static; keeps
    # -Wunused-function able to see dead internal functions. Clang and GCC
    # spell the C++ variant of this check differently.
    $<$<CXX_COMPILER_ID:Clang,AppleClang>:-Wmissing-prototypes>
    $<$<CXX_COMPILER_ID:GNU>:-Wmissing-declarations>
    # Require static_cast/reinterpret_cast over C-style casts
    -Wold-style-cast
    $<$<BOOL:${ENABLE_WERROR}>:-Werror>
)

# Install target
install(TARGETS mp3_to_wav
    RUNTIME DESTINATION bin
)
