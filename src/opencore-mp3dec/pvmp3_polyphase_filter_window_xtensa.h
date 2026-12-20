/*
 * microMP3 addition (not upstream OpenCore). Decides whether the Xtensa
 * assembly polyphase window (pvmp3_polyphase_filter_window_xtensa.S) replaces
 * the C one in pvmp3_polyphase_filter_window.cpp. Both files include this
 * header, so exactly one of them defines pvmp3_polyphase_filter_window().
 *
 * The kernel needs the windowed ABI, MULSH, CLAMPS, zero-overhead loops and
 * the 16-bit density instructions: the ESP32 and ESP32-S3 have all of them.
 * The ESP32-S2 has no LOOPS option and keeps the C version.
 *
 * ESP32s before revision 3 can lose a store to PSRAM when an interrupt lands
 * during the cache line fill. With CONFIG_SPIRAM_CACHE_WORKAROUND, ESP-IDF
 * compiles everything with -mfix-esp32-psram-cache-issue so GCC fences such
 * stores; hand-written assembly gets no fence. The kernel stores to outPcm and
 * to its stack frame, so in that configuration (PVMP3_POLYPHASE_WINDOW_PSRAM_GUARD)
 * the assembly is named pvmp3_polyphase_filter_window_xtensa and
 * pvmp3_polyphase_filter_window.cpp defines pvmp3_polyphase_filter_window()
 * as a check that runs it only when outPcm and the stack are both in internal
 * RAM, and the C version otherwise.
 *
 * Define MICRO_MP3_NO_ASM (for C, C++ and assembly alike) to force the C
 * version.
 */
#ifndef PVMP3_POLYPHASE_FILTER_WINDOW_XTENSA_H
#define PVMP3_POLYPHASE_FILTER_WINDOW_XTENSA_H

#include "symbol_prefix.h"

#if defined(__XTENSA__) && defined(__XTENSA_WINDOWED_ABI__) && !defined(MICRO_MP3_NO_ASM)
#if defined(__has_include)
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"
#endif
#endif
#include <xtensa/config/core-isa.h>
#if XCHAL_HAVE_MUL32_HIGH && XCHAL_HAVE_CLAMPS && XCHAL_HAVE_LOOPS && XCHAL_HAVE_DENSITY
#define PVMP3_POLYPHASE_WINDOW_XTENSA 1
#if defined(CONFIG_SPIRAM_CACHE_WORKAROUND)
#define PVMP3_POLYPHASE_WINDOW_PSRAM_GUARD 1
#endif
#endif
#endif

#endif
