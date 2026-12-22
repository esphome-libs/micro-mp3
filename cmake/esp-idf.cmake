# cmake/esp-idf.cmake
# ESP-IDF specific build configuration for microMP3

# Guard against multiple inclusion
if(__mp3_esp_idf_defined)
    return()
endif()
set(__mp3_esp_idf_defined TRUE)

# Capture path at include-time (CMAKE_CURRENT_LIST_DIR in functions resolves to caller)
get_filename_component(_MP3_OPENCORE_DIR "${CMAKE_CURRENT_LIST_DIR}/../src/opencore-mp3dec" ABSOLUTE)

# ==============================================================================
# mp3_set_optimization_flags
# ==============================================================================
# Sets common optimization compiler flags.
#
# Arguments:
#   TARGET - The target to apply flags to
# ==============================================================================
function(mp3_set_optimization_flags TARGET)
    target_compile_options(${TARGET} PRIVATE
        -O2
        -ffunction-sections
        -fdata-sections
    )
endfunction()

# ==============================================================================
# mp3_set_per_file_optimization
# ==============================================================================
# Tunes the compiler flags of single sources on top of the target-wide -O2.
#
# The transforms, the dequantizer and the stereo code are long runs of
# straight-line arithmetic that need more registers than Xtensa has. GCC's
# scheduling pass before register allocation lengthens the values' lifetimes
# there and causes spills, so these files are built without it; the pass after
# allocation still schedules them. pvmp3_mdct_18.cpp is left out on purpose: it
# spills less without that pass, but runs slower. The MPEG-2 stereo code is large
# and seldom hot, and the wrapper (mp3_decoder.cpp) is control code that runs a
# few times per frame, so both are built for size.
#
# set_source_files_properties needs TARGET_DIRECTORY so the property lands in the
# scope where TARGET was defined: under ESP-IDF the component library is created
# in a different scope than this helper, and a plain call there is silently
# ignored (the files would stay at plain -O2). TARGET_DIRECTORY requires CMake
# 3.18, which is why the top-level cmake_minimum_required is 3.18.
#
# Arguments:
#   TARGET       - the library target the sources are compiled into
#   OPENCORE_DIR - absolute path to src/opencore-mp3dec
# ==============================================================================
function(mp3_set_per_file_optimization TARGET OPENCORE_DIR)
    set(_mp3_unscheduled_sources
        pvmp3_alias_reduction.cpp
        pvmp3_dct_16.cpp
        pvmp3_dct_6.cpp
        pvmp3_dct_9.cpp
        pvmp3_dequantize_sample.cpp
        pvmp3_equalizer.cpp
        pvmp3_imdct_synth.cpp
        pvmp3_poly_phase_synthesis.cpp
        pvmp3_reorder.cpp
        pvmp3_stereo_proc.cpp
    )
    set(_mp3_size_tuned_sources
        pvmp3_mpeg2_stereo_proc.cpp
    )
    foreach(_src IN LISTS _mp3_unscheduled_sources)
        set_source_files_properties(
            "${OPENCORE_DIR}/${_src}"
            TARGET_DIRECTORY ${TARGET}
            PROPERTIES COMPILE_OPTIONS "-fno-schedule-insns"
        )
    endforeach()
    foreach(_src IN LISTS _mp3_size_tuned_sources)
        set_source_files_properties(
            "${OPENCORE_DIR}/${_src}"
            TARGET_DIRECTORY ${TARGET}
            PROPERTIES COMPILE_OPTIONS "-Os"
        )
    endforeach()
    get_filename_component(_mp3_src_dir "${OPENCORE_DIR}" DIRECTORY)
    set_source_files_properties(
        "${_mp3_src_dir}/mp3_decoder.cpp"
        TARGET_DIRECTORY ${TARGET}
        PROPERTIES COMPILE_OPTIONS "-Os"
    )
endfunction()

# ==============================================================================
# mp3_configure_esp_idf
# ==============================================================================
# Main configuration function for ESP-IDF builds. Call this after
# idf_component_register() to set up all ESP-IDF specific configuration.
#
# Arguments:
#   COMPONENT_LIB   - The component library target name
#   COMPONENT_DIR   - The component directory path
# ==============================================================================
function(mp3_configure_esp_idf COMPONENT_LIB COMPONENT_DIR)
    set(MP3_SOURCE_DIR "${_MP3_OPENCORE_DIR}")

    # No private include directory: the wrapper includes the OpenCore headers
    # by path relative to itself, and the OpenCore sources include only
    # headers from their own directory.

    # Memory placement via Kconfig
    if(CONFIG_MICRO_MP3_PREFER_PSRAM)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE MICRO_MP3_PREFER_PSRAM)
        message(STATUS "micro-mp3: Decoder memory preference: PSRAM (fall back to internal)")
    elseif(CONFIG_MICRO_MP3_PREFER_INTERNAL)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE MICRO_MP3_PREFER_INTERNAL)
        message(STATUS "micro-mp3: Decoder memory preference: internal (fall back to PSRAM)")
    elseif(CONFIG_MICRO_MP3_PSRAM_ONLY)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE MICRO_MP3_PSRAM_ONLY)
        message(STATUS "micro-mp3: Decoder memory preference: PSRAM only")
    elseif(CONFIG_MICRO_MP3_INTERNAL_ONLY)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE MICRO_MP3_INTERNAL_ONLY)
        message(STATUS "micro-mp3: Decoder memory preference: internal only")
    endif()

    # Optional Layer I and II decoding via Kconfig. PUBLIC: the API header
    # sizes MP3_INPUT_BUFFER_SIZE by it, so consumers must see it too.
    if(CONFIG_MICRO_MP3_LAYER12)
        target_compile_definitions(${COMPONENT_LIB} PUBLIC MICRO_MP3_LAYER12)
        message(STATUS "micro-mp3: Layer I and II decoding enabled")
    endif()

    # Optional free-format decoding via Kconfig. PUBLIC so that consumers can
    # tell.
    if(CONFIG_MICRO_MP3_FREE_FORMAT)
        target_compile_definitions(${COMPONENT_LIB} PUBLIC MICRO_MP3_FREE_FORMAT)
        message(STATUS "micro-mp3: Free-format decoding enabled")
    endif()

    # Suppress warnings for old OpenCore C++ code
    target_compile_options(${COMPONENT_LIB} PRIVATE
        -Wno-unused-variable
        -Wno-unused-but-set-variable
        -Wno-sign-compare
    )

    # Set optimization flags (-O2 baseline, then the per-file ones)
    mp3_set_optimization_flags(${COMPONENT_LIB})
    mp3_set_per_file_optimization(${COMPONENT_LIB} "${MP3_SOURCE_DIR}")
endfunction()
