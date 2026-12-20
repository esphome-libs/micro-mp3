set(opencore "${CMAKE_CURRENT_LIST_DIR}/../../../src/opencore-mp3dec")

# The C window a second time, as the reference: assembly off, renamed so it
# links beside the decoder's own pvmp3_polyphase_filter_window()
idf_component_register(
    SRCS "xtensa_window_test.cpp" "${opencore}/pvmp3_polyphase_filter_window.cpp"
    PRIV_INCLUDE_DIRS "${opencore}"
    PRIV_REQUIRES micro-mp3 esp_hw_support heap
    EMBED_FILES "../../data/sine_stereo_44100.mp3" "../../data/sine_mono_44100.mp3")

# Under the PSRAM cache workaround, count the decoder's calls into the assembly
# window to check which path its PSRAM guard takes (xtensa_window_test.cpp)
if(CONFIG_SPIRAM_CACHE_WORKAROUND)
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=mmp3_pvmp3_polyphase_filter_window_xtensa")
endif()

# -fwrapv: random full-range input overflows the int32 sums, which the
# assembly wraps; define that for the reference too
set_source_files_properties("${opencore}/pvmp3_polyphase_filter_window.cpp" PROPERTIES
    COMPILE_OPTIONS "-O2;-fwrapv;-DMICRO_MP3_NO_ASM;-Dmmp3_pvmp3_polyphase_filter_window=ref_polyphase_filter_window")
