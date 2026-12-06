idf_component_register(
    SRCS "decode_benchmark.cpp"
    REQUIRES esp_timer micro-mp3)

# Optional task cap (idf.py -DDECODE_BENCH_MAX_CONCURRENT_TASKS=N); otherwise 2 on the ESP32, 4 elsewhere
if(DECODE_BENCH_MAX_CONCURRENT_TASKS)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        DECODE_BENCH_MAX_CONCURRENT_TASKS=${DECODE_BENCH_MAX_CONCURRENT_TASKS})
endif()
