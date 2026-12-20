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

/* MP3 partial-output check
 *
 * Decodes a .bit bitstream with output buffers smaller than an MP3 frame and
 * requires the PCM to be byte-identical to the decode with the recommended
 * whole-frame buffer (MP3_MIN_OUTPUT_BUFFER_BYTES). The buffers are 1 frame
 * (the minimum), 7, 32 (one polyphase synthesis time step), 33, 100, 441
 * (10 ms at 44.1 kHz) and 1 and 32 frames short of an MP3 frame, each fed the
 * whole bitstream, plus a 33-frame buffer fed 37 bytes at a time, which is
 * compared with a whole-frame decode fed the same chunks. Polled decodes, with
 * a call with no input after every chunk (as a caller that polls for output
 * while its input arrives), must match the unpolled decodes fed the same
 * chunks: whole-frame and 33-frame buffers fed 37 bytes at a time, and a
 * whole-frame buffer fed 5 bytes at a time. Every decode drains its pending
 * output with a null input after the last chunk.
 *
 * Prints one line ending in a status:
 *   PASS      every small-buffer decode matched its reference
 *   EMPTY     the reference decoded no samples (nothing to compare)
 *   REJECTED  the reference decode returned a fatal decoder error
 *   FAIL      a small-buffer decode errored or differed (exit status 1)
 * PASS, EMPTY and REJECTED exit 0. A crash or a sanitizer report exits nonzero
 * before the line is printed; run_conformance.sh --partial fails on any
 * nonzero exit.
 *
 * Usage: partial <file.bit>
 */

#include "conformance_common.h"
#include "micro_mp3/mp3_decoder.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr size_t SMALL_CHUNK = 37;  // input bytes per call for the chunked runs
constexpr size_t TINY_CHUNK = 5;    // input bytes per call for the tiny polled run

// Index of the first differing sample, or the shorter length if one is a prefix
size_t first_difference(const std::vector<int16_t>& a, const std::vector<int16_t>& b) {
    size_t i = 0;
    while (i < a.size() && i < b.size() && a[i] == b[i]) {
        i++;
    }
    return i;
}

}  // namespace

// cppcheck-suppress constParameter  // keep main's standard signature
int main(int argc, char* argv[]) {
    if (argc != 2) {
        std::fprintf(stderr, "Usage: %s <file.bit>\n", argv[0]);
        return 2;
    }
    const char* bit_path = argv[1];
    const char* base = std::strrchr(bit_path, '/');
    base = base ? base + 1 : bit_path;

    std::vector<uint8_t> bitstream;
    if (!conformance::read_file(bit_path, bitstream)) {
        std::fprintf(stderr, "error: cannot read %s\n", bit_path);
        return 2;
    }

    std::vector<int16_t> ref;
    conformance::DecodeInfo ref_info;
    if (!conformance::decode_all(bitstream, ref, ref_info)) {
        std::printf("%-44s | REJECTED\n", base);
        return 0;
    }
    if (ref.empty()) {
        std::printf("%-44s | EMPTY\n", base);
        return 0;
    }

    std::vector<int16_t> chunked_ref;
    conformance::DecodeInfo chunked_ref_info;
    if (!conformance::decode_all(bitstream, chunked_ref, chunked_ref_info, 0, SMALL_CHUNK)) {
        std::printf("%-44s chunked whole-frame reference errored | FAIL\n", base);
        return 1;
    }

    std::vector<int16_t> tiny_ref;
    conformance::DecodeInfo tiny_ref_info;
    if (!conformance::decode_all(bitstream, tiny_ref, tiny_ref_info, 0, TINY_CHUNK)) {
        std::printf("%-44s tiny-chunk whole-frame reference errored | FAIL\n", base);
        return 1;
    }

    struct Run {
        size_t frames;
        size_t chunk;
        const std::vector<int16_t>* expected;
        bool polls;
    };
    const size_t spf = ref_info.samples_per_frame;
    const Run runs[] = {
        {1, SIZE_MAX, &ref, false},
        {7, SIZE_MAX, &ref, false},
        {32, SIZE_MAX, &ref, false},
        {33, SIZE_MAX, &ref, false},
        {100, SIZE_MAX, &ref, false},
        {441, SIZE_MAX, &ref, false},
        {spf - 1, SIZE_MAX, &ref, false},
        {spf - 32, SIZE_MAX, &ref, false},
        {33, SMALL_CHUNK, &chunked_ref, false},
        {0, SMALL_CHUNK, &chunked_ref, true},
        {33, SMALL_CHUNK, &chunked_ref, true},
        {0, TINY_CHUNK, &tiny_ref, true},
    };

    for (const Run& run : runs) {
        std::vector<int16_t> pcm;
        conformance::DecodeInfo info;
        const bool ok =
            conformance::decode_all(bitstream, pcm, info, run.frames, run.chunk, run.polls);
        if (!ok || pcm != *run.expected) {
            std::printf("%-44s frames=%zu chunk=%zu polls=%d: %s, %zu samples vs %zu, first "
                        "difference at %zu | FAIL\n",
                        base, run.frames, run.chunk, run.polls ? 1 : 0, ok ? "differs" : "errored",
                        pcm.size(), run.expected->size(), first_difference(pcm, *run.expected));
            return 1;
        }
    }

    std::printf("%-44s samples=%zu spf=%zu | PASS\n", base, ref.size(), spf);
    return 0;
}
