# Checks the Xtensa polyphase window (src/opencore-mp3dec/pvmp3_polyphase_filter_window_xtensa.S)
# against the C version on an ESP32 or ESP32-S3, under Espressif's QEMU in CI (run_qemu.py).
# The host tests never build the assembly, so this is its only automated check.
cmake_minimum_required(VERSION 3.16)

list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../..")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(xtensa_window_test)
