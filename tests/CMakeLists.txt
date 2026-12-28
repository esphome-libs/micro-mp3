cmake_minimum_required(VERSION 3.16)
project(micro_mp3_tests CXX)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# script/clang-tidy.sh can lint the tests against this build's compile DB
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Option to enable sanitizers for debugging
option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

# Treat warnings as errors (also picked up by the micro_mp3 library build below)
option(ENABLE_WERROR "Treat warnings as errors" OFF)

if(ENABLE_SANITIZERS)
    message(STATUS "Building with AddressSanitizer and UndefinedBehaviorSanitizer")
    # The OpenCore fixed-point DSP intentionally left-shifts negative values in
    # ~100 places (documented in src/opencore-mp3dec/CHANGES.md); this is benign
    # on every target we support but is technically UB. Disable only the
    # shift-base check so UBSan still catches the bugs that matter (OOB indexing,
    # shift-by-width, etc.) without drowning in known, intentional noise.
    # -fno-sanitize-recover makes any other UBSan report abort the process
    # instead of printing and exiting 0, so a test cannot pass over UB.
    set(SANITIZER_FLAGS
        "-fsanitize=address,undefined -fno-sanitize=shift-base -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${SANITIZER_FLAGS}")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${SANITIZER_FLAGS}")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${SANITIZER_FLAGS}")
endif()

# Build micro-mp3 as a standard host library
# Layer I and II and free-format decoding are off by default in the library;
# build them here so they are exercised (pass -DMICRO_MP3_LAYER12=OFF and
# -DMICRO_MP3_FREE_FORMAT=OFF for the default configuration)
option(MICRO_MP3_LAYER12 "Decode MPEG Layer I and II" ON)
option(MICRO_MP3_FREE_FORMAT "Decode free-format streams" ON)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/.. micro-mp3-build)

add_executable(test_mp3_decoder test_mp3_decoder.cpp)
target_link_libraries(test_mp3_decoder PRIVATE micro_mp3)
# The library's project() version, which version.h must match (version test)
get_directory_property(MICRO_MP3_PROJECT_VERSION
    DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/.. DEFINITION micro_mp3_VERSION)
target_compile_definitions(test_mp3_decoder PRIVATE
    MICRO_MP3_PROJECT_VERSION="${MICRO_MP3_PROJECT_VERSION}")
set(TEST_WARNINGS
    -Wall
    -Wextra
    -Wshadow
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
target_compile_options(test_mp3_decoder PRIVATE ${TEST_WARNINGS})

# Calls the OpenCore fork directly, for a case no fixture has
add_executable(test_intensity_stereo test_intensity_stereo.cpp)
target_link_libraries(test_intensity_stereo PRIVATE micro_mp3)
target_include_directories(test_intensity_stereo SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_compile_options(test_intensity_stereo PRIVATE ${TEST_WARNINGS})

# Test fixtures are checked in; regenerate with generate_test_data.sh if the
# fixture set needs to change (requires ffmpeg with libmp3lame).
set(TEST_DATA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/data)
foreach(fixture
    sine_stereo_44100.mp3
    sine_mono_44100.mp3
    sine_stereo_22050.mp3
    sine_mono_8000.mp3
    sine_stereo_44100_vbr.mp3
    sine_stereo_44100_noxing.mp3
    sine_stereo_44100_free.mp3
    sine_mono_22050_free.mp3
    sine_mono_44100_free16.mp3
    sine_stereo_32000_free640.mp3
    sine_mono_44100_crc.mp3
    noise_stereo_24000_crc.mp3
    clicks_dual_44100.mp3
    clicks_midside_44100.mp3
    sine_stereo_44100_l2.mp2
    sine_mono_24000_l2.mp2
    sine_stereo_44100_l2_64k.mp2)
    if(NOT EXISTS ${TEST_DATA_DIR}/${fixture})
        message(FATAL_ERROR "Test fixture missing: ${fixture}; run generate_test_data.sh first")
    endif()
endforeach()

enable_testing()

# Every external symbol of the OpenCore fork must carry the prefix from
# src/opencore-mp3dec/symbol_prefix.h
add_test(NAME symbol_prefix
         COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DLIBRARY=$<TARGET_FILE:micro_mp3>
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/check_symbol_prefix.cmake)

add_test(NAME intensity_stereo COMMAND test_intensity_stereo)

set(DECODER_TESTS
    version
    free_format_patterns
    stream_info_contract
    chunked_invariance
    decode_accuracy
    reset_reuse
    error_contract
    per_stream_output_buffer
    stream_info_change
    corrupt_frame_recovery
    sideinfo_overread_guard
    leading_garbage_resync
    format_confirmation
    random_cut_points
    id3v2_skip
    trailing_tags
    tag_lookalikes
    gapless_trim
    joined_tracks
    wrong_frame_count
    track_length
    vbri_header
    output_channels
    mono_damaged_frames
    hidden_channel_change
    crc_validation
    equalizer_presets
    partial_output
    progress_contract
)
if(MICRO_MP3_LAYER12)
    list(APPEND DECODER_TESTS
        layer1_synthetic
        layer_change
        layer3_resumes
        layer2_synthetic
        layer2_extreme_codes
        layer12_confirmation
        layer12_input_edges
    )
else()
    list(APPEND DECODER_TESTS layer12_disabled)
endif()
if(MICRO_MP3_FREE_FORMAT)
    list(APPEND DECODER_TESTS free_format)
    if(MICRO_MP3_LAYER12)
        list(APPEND DECODER_TESTS layer12_free_format)
    endif()
else()
    list(APPEND DECODER_TESTS free_format_disabled)
endif()

foreach(test_name IN LISTS DECODER_TESTS)
    add_test(NAME ${test_name}
             COMMAND test_mp3_decoder ${TEST_DATA_DIR} ${test_name})
endforeach()
