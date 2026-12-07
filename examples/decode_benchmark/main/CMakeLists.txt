# EMBED_FILES links each clip into flash as _binary_clip_<bitrate>_mp3_start/_end
idf_component_register(
    SRCS "decode_benchmark.cpp"
    REQUIRES esp_timer micro-mp3
    EMBED_FILES "clip_64k.mp3" "clip_128k.mp3" "clip_320k.mp3")

# Optional task cap (idf.py -DDECODE_BENCH_MAX_CONCURRENT_TASKS=N); otherwise 4
if(DECODE_BENCH_MAX_CONCURRENT_TASKS)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        DECODE_BENCH_MAX_CONCURRENT_TASKS=${DECODE_BENCH_MAX_CONCURRENT_TASKS})
endif()
