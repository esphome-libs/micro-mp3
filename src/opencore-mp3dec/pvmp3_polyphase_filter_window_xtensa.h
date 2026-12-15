/*
 * microMP3 addition (not upstream OpenCore). Decides whether the Xtensa
 * assembly polyphase window (pvmp3_polyphase_filter_window_xtensa.S) replaces
 * the C one in pvmp3_polyphase_filter_window.cpp. Both files include this
 * header, so exactly one of them defines pvmp3_polyphase_filter_window().
 *
 * The kernel needs the windowed ABI, MULSH, CLAMPS and zero-overhead loops:
 * the ESP32 and ESP32-S3 have all four. The ESP32-S2 has no LOOPS option and
 * keeps the C version. Define MICRO_MP3_NO_ASM to force the C version.
 */
#ifndef PVMP3_POLYPHASE_FILTER_WINDOW_XTENSA_H
#define PVMP3_POLYPHASE_FILTER_WINDOW_XTENSA_H

#if defined(__XTENSA__) && defined(__XTENSA_WINDOWED_ABI__) && !defined(MICRO_MP3_NO_ASM)
#include <xtensa/config/core-isa.h>
#if XCHAL_HAVE_MUL32_HIGH && XCHAL_HAVE_CLAMPS && XCHAL_HAVE_LOOPS && XCHAL_HAVE_DENSITY
#define PVMP3_POLYPHASE_WINDOW_XTENSA 1
#endif
#endif

#endif
