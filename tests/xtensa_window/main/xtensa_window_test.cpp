// Copyright 2026 Kevin Ahrendt
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/* Checks the decoder's pvmp3_polyphase_filter_window(), the Xtensa assembly on
 * the ESP32 and ESP32-S3, against the C version compiled from the same source
 * file with the assembly turned off (see CMakeLists.txt).
 *
 * 1. Random synthesis buffers, mono and stereo, at four input levels: full
 *    range (the sums wrap), large (outputs saturate), music level, and all
 *    INT32_MIN/INT32_MAX. Every output sample and the untouched samples
 *    around them must match.
 * 2. With PSRAM, the same with the output buffer in PSRAM, which under the
 *    ESP32 PSRAM cache workaround takes the C fallback.
 * 3. Under the PSRAM cache workaround, which window each call took: both give
 *    the same samples, so step 1 and 2 cannot tell. The link wraps
 *    pvmp3_polyphase_filter_window_xtensa() (see CMakeLists.txt) to count its
 *    calls: every call with the output and stack in internal RAM must take the
 *    assembly, and none with the output in PSRAM or, from a task whose stack is
 *    in PSRAM, the stack in PSRAM.
 * 4. Whole decodes through Mp3Decoder: a 4608-byte output buffer and a
 *    one-sample buffer (output staged through pvmp3_stepBuffer()) must give
 *    byte-identical PCM.
 *
 * Prints XTENSA_WINDOW_PASS or XTENSA_WINDOW_FAIL as its last line.
 */

#include "micro_mp3/mp3_decoder.h"
#include "pvmp3_polyphase_filter_window_xtensa.h"

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>

extern "C" void pvmp3_polyphase_filter_window(int32_t* synth_buffer, int16_t* outPcm,
                                              int32_t numChannels);
extern "C" void ref_polyphase_filter_window(int32_t* synth_buffer, int16_t* outPcm,
                                            int32_t numChannels);

extern const uint8_t stereo_start[] asm("_binary_sine_stereo_44100_mp3_start");
extern const uint8_t stereo_end[] asm("_binary_sine_stereo_44100_mp3_end");
extern const uint8_t mono_start[] asm("_binary_sine_mono_44100_mp3_start");
extern const uint8_t mono_end[] asm("_binary_sine_mono_44100_mp3_end");

namespace {

constexpr int ITERATIONS = 20000;
// The window reads synth_buffer[0..511] and writes outPcm[0..32 * nch]
constexpr int SYNTH_WORDS = 512;
constexpr int OUT_SAMPLES = 72;

uint32_t rng_state = 0x12345678;

uint32_t rng() {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

void fill(int32_t* synth, int mode) {
    for (int i = 0; i < SYNTH_WORDS; i++) {
        const auto v = static_cast<int32_t>(rng());
        switch (mode) {
            case 0:
                synth[i] = v;
                break;
            case 1:
                synth[i] = v >> 4;
                break;
            case 2:
                synth[i] = v >> 9;
                break;
            default:
                synth[i] = (rng() & 1) ? INT32_MAX : INT32_MIN;
                break;
        }
    }
}

#if defined(PVMP3_POLYPHASE_WINDOW_PSRAM_GUARD)
// Calls into the assembly, counted by the link wrap below
volatile int asm_calls = 0;
#endif

}  // namespace

#if defined(PVMP3_POLYPHASE_WINDOW_PSRAM_GUARD)
// -Wl,--wrap=pvmp3_polyphase_filter_window_xtensa routes the decoder's calls to
// the assembly here; __real_ is the assembly itself
extern "C" void __real_pvmp3_polyphase_filter_window_xtensa(int32_t* synth_buffer,
                                                            int16_t* outPcm,
                                                            int32_t numChannels);
extern "C" void __wrap_pvmp3_polyphase_filter_window_xtensa(int32_t* synth_buffer,
                                                            int16_t* outPcm,
                                                            int32_t numChannels) {
    asm_calls = asm_calls + 1;
    __real_pvmp3_polyphase_filter_window_xtensa(synth_buffer, outPcm, numChannels);
}
#endif

namespace {

// Runs both windows on random buffers; out is where the kernel writes. Under
// the PSRAM cache workaround, also checks that expected_asm of the calls took
// the assembly.
int check_kernel(int32_t* synth, int16_t* out, const char* where, int expected_asm) {
    int16_t ref[OUT_SAMPLES];
    int mismatches = 0;
#if defined(PVMP3_POLYPHASE_WINDOW_PSRAM_GUARD)
    asm_calls = 0;
#else
    (void) expected_asm;
#endif
    for (int iter = 0; iter < ITERATIONS; iter++) {
        const int mode = iter & 3;
        const int32_t nch = 1 + ((iter >> 2) & 1);
        fill(synth, mode);
        memset(ref, 0x5a, sizeof(ref));
        memset(out, 0x5a, sizeof(ref));
        ref_polyphase_filter_window(synth, ref, nch);
        pvmp3_polyphase_filter_window(synth, out, nch);
        if (memcmp(ref, out, sizeof(ref)) != 0) {
            if (mismatches < 3) {
                for (int k = 0; k < OUT_SAMPLES; k++) {
                    if (ref[k] != out[k]) {
                        printf("  mismatch (%s) iteration %d, mode %d, %d ch, sample %d: C %d, "
                               "kernel %d\n",
                               where, iter, mode, static_cast<int>(nch), k, ref[k], out[k]);
                        break;
                    }
                }
            }
            mismatches++;
        }
    }
    printf("kernel vs C, output in %s: %d of %d buffers differ\n", where, mismatches, ITERATIONS);
#if defined(PVMP3_POLYPHASE_WINDOW_PSRAM_GUARD)
    const int calls = asm_calls;
    const bool path_ok = calls == expected_asm;
    printf("guard, output in %s: %d of %d calls took the assembly (expected %d): %s\n", where,
           calls, ITERATIONS, expected_asm, path_ok ? "ok" : "WRONG PATH");
    if (!path_ok) {
        mismatches++;
    }
#endif
    return mismatches;
}

#if defined(PVMP3_POLYPHASE_WINDOW_PSRAM_GUARD)
struct StackCheck {
    int32_t* synth = nullptr;
    int16_t* out = nullptr;
    int failures = 1;  // until the task reports
    TaskHandle_t parent = nullptr;
};

// Runs with its stack in PSRAM: the window must fall back to C even though
// the output is in internal RAM
void psram_stack_task(void* arg) {
    auto* check = static_cast<StackCheck*>(arg);
    check->failures = check_kernel(check->synth, check->out, "internal RAM, stack in PSRAM", 0);
    xTaskNotifyGive(check->parent);
    vTaskSuspend(nullptr);  // the parent deletes it with vTaskDeleteWithCaps()
}
#endif

uint32_t fnv(uint32_t h, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

// Decodes a whole file with the given output buffer size; returns the PCM hash.
// drained is true only if the decode ran to its end with no error: the
// fixtures are clean, so any error, or running out of calls, means the hash
// covers only part of the file and must not count as a match.
uint32_t decode_hash(const uint8_t* data, size_t len, uint8_t* out, size_t out_bytes,
                     uint64_t& samples, bool& drained) {
    micro_mp3::Mp3Decoder dec;
    uint32_t h = 2166136261u;
    samples = 0;
    drained = false;
    for (int guard = 0; guard < 1000000; guard++) {
        size_t used = 0;
        size_t n = 0;
        const auto res = dec.decode(len ? data : nullptr, len, out, out_bytes, used, n);
        if (n) {
            h = fnv(h, out, n * dec.get_channels() * sizeof(int16_t));
            samples += n;
        }
        if (res < 0) {
            printf("  decode error %d after %" PRIu64 " samples\n", static_cast<int>(res),
                   samples);
            break;
        }
        data += used;
        len -= used;
        if (len == 0 && used == 0 && n == 0 && res != micro_mp3::MP3_STREAM_INFO_READY) {
            // MP3_OK: nothing left buffered. MP3_NEED_MORE_DATA here means a
            // partial frame is still buffered, so the decode did not finish.
            drained = res == micro_mp3::MP3_OK;
            if (!drained) {
                printf("  decode ended with %d and a partial frame buffered\n",
                       static_cast<int>(res));
            }
            break;
        }
    }
    return h;
}

int check_decode(const char* name, const uint8_t* start, const uint8_t* end, uint8_t* out) {
    const size_t len = static_cast<size_t>(end - start);
    uint64_t full_samples = 0;
    uint64_t small_samples = 0;
    bool full_drained = false;
    bool small_drained = false;
    const uint32_t full = decode_hash(start, len, out, micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES,
                                      full_samples, full_drained);
    // One stereo sample: every synthesis step is staged and copied out piecewise
    const uint32_t small = decode_hash(start, len, out, 4, small_samples, small_drained);
    const bool ok = full_drained && small_drained && full == small &&
                    full_samples == small_samples && full_samples > 0;
    printf("decode %s: %" PRIu64 " samples, hash %08" PRIx32 " (4608-byte buffer), %08" PRIx32
           " (4-byte buffer): %s\n",
           name, full_samples, full, small,
           !(full_drained && small_drained) ? "INCOMPLETE" : (ok ? "match" : "MISMATCH"));
    return ok ? 0 : 1;
}

void test_task(void*) {
#if defined(PVMP3_POLYPHASE_WINDOW_PSRAM_GUARD)
    printf("window: Xtensa assembly behind the PSRAM cache workaround check\n");
#elif defined(PVMP3_POLYPHASE_WINDOW_XTENSA)
    printf("window: Xtensa assembly\n");
#else
    printf("window: C (the assembly does not build for this configuration)\n");
#endif
    int failures = 0;

    auto* synth = static_cast<int32_t*>(
        heap_caps_malloc(SYNTH_WORDS * sizeof(int32_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    auto* out = static_cast<int16_t*>(
        heap_caps_malloc(OUT_SAMPLES * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    failures += check_kernel(synth, out, "internal RAM", ITERATIONS);

#if defined(PVMP3_POLYPHASE_WINDOW_PSRAM_GUARD)
    // Same buffers, from a task whose stack is in PSRAM
    StackCheck stack_check{synth, out, 1, xTaskGetCurrentTaskHandle()};
    TaskHandle_t stack_task = nullptr;
    if (xTaskCreatePinnedToCoreWithCaps(psram_stack_task, "psram_stack", 16384, &stack_check, 5,
                                        &stack_task, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        printf("no task with its stack in PSRAM\n");
    } else {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        vTaskDeleteWithCaps(stack_task);
    }
    failures += stack_check.failures;
#endif
    heap_caps_free(out);

#if CONFIG_SPIRAM
    out = static_cast<int16_t*>(heap_caps_malloc(OUT_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM));
    if (out == nullptr) {
        printf("no PSRAM\n");
        failures++;
    } else {
        failures += check_kernel(synth, out, "PSRAM", 0);
        heap_caps_free(out);
    }
#endif
    heap_caps_free(synth);

    auto* pcm = static_cast<uint8_t*>(
        heap_caps_malloc(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES, MALLOC_CAP_INTERNAL));
    failures += check_decode("sine_stereo_44100", stereo_start, stereo_end, pcm);
    failures += check_decode("sine_mono_44100", mono_start, mono_end, pcm);
    heap_caps_free(pcm);

    printf("%s\n", failures == 0 ? "XTENSA_WINDOW_PASS" : "XTENSA_WINDOW_FAIL");
    vTaskDelete(nullptr);
}

}  // namespace

extern "C" void app_main() {
    xTaskCreatePinnedToCore(test_task, "window_test", 16384, nullptr, 5, nullptr, 0);
}
