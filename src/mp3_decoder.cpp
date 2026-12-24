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

/* MP3 Streaming Decoder Wrapper
 * Implementation of Mp3Decoder class
 */

// Paths are relative to this file so it compiles with no include directories
// configured, e.g. under build systems that only add src/ to the search path.
#include "../include/micro_mp3/mp3_decoder.h"

#include "opencore-mp3dec/pvmp3_audio_type_defs.h"
#include "opencore-mp3dec/pvmp3_crc.h"  // IWYU pragma: keep (calls are renamed by symbol_prefix.h)
#include "opencore-mp3dec/pvmp3_dec_defs.h"
#include "opencore-mp3dec/pvmp3_framedecoder.h"  // IWYU pragma: keep (calls are renamed by symbol_prefix.h)
#include "opencore-mp3dec/pvmp3decoder_api.h"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_idf_version.h"

// idf_component.yml requires ESP-IDF 5.0 for the Component Manager, but
// PlatformIO's Arduino framework never reads it, and Arduino-ESP32 2.x is built
// on ESP-IDF 4.4. Fail here with a clear message.
// esp_idf_version.h always defines ESP_IDF_VERSION_MAJOR; the defined() check
// keeps static analysis that cannot see the header from taking the #error.
#if defined(ESP_IDF_VERSION_MAJOR) && ESP_IDF_VERSION_MAJOR < 5
#error "microMP3 requires ESP-IDF 5.0 or later (on Arduino, Arduino-ESP32 3.x)"
#endif
#else
#include <cstdlib>
#endif

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace micro_mp3 {

// pvmp3 masks input-buffer offsets with BUFSIZE - 1 (see pvmp3_dec_defs.h),
// which is a no-op only while every offset, plus the bit reader's 3-byte
// prefetch, stays below BUFSIZE.
static_assert(MP3_INPUT_BUFFER_SIZE + 4 <= BUFSIZE,
              "the input buffer must stay below pvmp3's BUFSIZE wrap modulus");

// ============================================================================
// Internal helpers (memory allocation, sync-word and tag detection)
// ============================================================================

namespace {

void* mp3_malloc(size_t size) {
#ifdef ESP_PLATFORM
#if defined(MICRO_MP3_PREFER_PSRAM)
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#elif defined(MICRO_MP3_PREFER_INTERNAL)
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#elif defined(MICRO_MP3_PSRAM_ONLY)
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#elif defined(MICRO_MP3_INTERNAL_ONLY)
    return heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    // Default: prefer PSRAM with fallback to internal RAM
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#endif
#else
    return malloc(size);
#endif
}

void mp3_free(void* ptr) {
#ifdef ESP_PLATFORM
    heap_caps_free(ptr);
#else
    free(ptr);
#endif
}

// One polyphase synthesis time step, in frames (one int16 sample per channel
// each): the unit OpenCore synthesizes PCM in. A Layer III granule, and half a
// Layer II frame, holds 18 steps; a Layer I frame holds 12. An output buffer
// with room for less than a step gets the step through OpenCore's step buffer
// in pieces.
constexpr size_t SYNTHESIS_STEP_FRAMES = 32;

// PCM samples per channel in one frame: Layer I, MPEG2/2.5 Layer III, and
// Layer II or MPEG1 Layer III
constexpr size_t SAMPLES_PER_FRAME_LAYER1 = 384;
constexpr size_t SAMPLES_PER_FRAME_HALF = 576;
constexpr size_t SAMPLES_PER_FRAME_FULL = 1152;

// Frame length is samples_per_frame / 8 bytes per (bits per second / Hz). A
// Layer I frame counts in 4-byte slots: 384 / 8 / 4 = 12 slots per (bps / Hz).
constexpr uint32_t LAYER1_SLOTS_PER_BPS_HZ = 12;
constexpr uint32_t LAYER1_SLOT_BYTES = 4;
constexpr uint32_t BYTES_PER_BPS_HZ_FULL = 144;  // 1152 samples
constexpr uint32_t BYTES_PER_BPS_HZ_HALF = 72;   // 576 samples
constexpr uint32_t BPS_PER_KBPS = 1000;

// Layer I and II decoding, built in only with MICRO_MP3_LAYER12. Without it,
// Layer I and II headers are rejected like any invalid header, and the code
// that handles them folds away.
#ifdef MICRO_MP3_LAYER12
constexpr bool LAYER12_ENABLED = true;
#else
constexpr bool LAYER12_ENABLED = false;
#endif

// Free-format decoding (MICRO_MP3_FREE_FORMAT). Off, a header with bitrate
// index 0 is invalid, so no Mp3FrameInfo ever has free_format set, and the code
// for it folds away: the decoder behaves exactly as if it did not exist.
#ifdef MICRO_MP3_FREE_FORMAT
constexpr bool FREE_FORMAT_ENABLED = true;
#else
constexpr bool FREE_FORMAT_ENABLED = false;
#endif

// Bytes after a frame that confirm its header (see needs_confirmation())
constexpr size_t FRAME_CONFIRM_BYTES = 4;

// Stands in for a null input with input_len 0 ("no new bytes"), so the paths
// that copy zero input bytes never pass a null pointer to memcpy.
constexpr uint8_t NO_INPUT = 0;

// MP3 frame sync word: 11 bits set. The first byte is all ones and the top
// three bits of the second byte are ones.
constexpr uint8_t MP3_SYNC_BYTE0 = 0xFF;
constexpr uint8_t MP3_SYNC_BYTE1_MASK = 0xE0;

// True when two consecutive bytes form a candidate MP3 frame sync pair.
constexpr bool is_sync_pair(uint8_t byte0, uint8_t byte1) {
    return byte0 == MP3_SYNC_BYTE0 && (byte1 & MP3_SYNC_BYTE1_MASK) == MP3_SYNC_BYTE1_MASK;
}

// True when two headers describe the same stream format: layer, MPEG version,
// sample rate and channel count. Bitrate and frame length may differ.
constexpr bool same_format(const Mp3FrameInfo& a, const Mp3FrameInfo& b) {
    return a.layer == b.layer && a.version == b.version && a.sample_rate == b.sample_rate &&
           a.channels == b.channels;
}

// Bitrate tables (kbps) by bitrate index, 1-14 (0 is free format, 15 invalid)
// NOLINTBEGIN(readability-magic-numbers)
constexpr uint16_t K_BITRATES_MPEG1_L1[15] = {0,   32,  64,  96,  128, 160, 192, 224,
                                              256, 288, 320, 352, 384, 416, 448};
constexpr uint16_t K_BITRATES_MPEG1_L2[15] = {0,   32,  48,  56,  64,  80,  96, 112,
                                              128, 160, 192, 224, 256, 320, 384};
constexpr uint16_t K_BITRATES_MPEG1_L3[15] = {0,   32,  40,  48,  56,  64,  80, 96,
                                              112, 128, 160, 192, 224, 256, 320};
constexpr uint16_t K_BITRATES_MPEG2_L1[15] = {0,   32,  48,  56,  64,  80,  96, 112,
                                              128, 144, 160, 176, 192, 224, 256};
// MPEG2 and MPEG2.5 Layers II and III
constexpr uint16_t K_BITRATES_MPEG2[15] = {0,  8,  16, 24,  32,  40,  48, 56,
                                           64, 80, 96, 112, 128, 144, 160};
// NOLINTEND(readability-magic-numbers)

// Highest standard bitrate index
constexpr uint8_t BITRATE_INDEX_MAX = 14;

// The bitrate table for a header's layer and MPEG version
const uint16_t* bitrate_table(uint8_t layer, Mp3Version version) {
    if (version == MP3_MPEG1) {
        return (layer == 1) ? K_BITRATES_MPEG1_L1
                            : ((layer == 2) ? K_BITRATES_MPEG1_L2 : K_BITRATES_MPEG1_L3);
    }
    return (layer == 1) ? K_BITRATES_MPEG2_L1 : K_BITRATES_MPEG2;
}

// Bytes per (bit/s per Hz) of bitrate in a frame of this layer and MPEG
// version: samples_per_frame / 8 (a Layer I frame counts 4-byte slots, so 12
// slots of 4 bytes)
uint32_t frame_bytes_per_bps_hz(const Mp3FrameInfo& info) {
    if (info.layer == 1) {
        return LAYER1_SLOTS_PER_BPS_HZ * LAYER1_SLOT_BYTES;
    }
    return (info.version == MP3_MPEG1 || info.layer == 2) ? BYTES_PER_BPS_HZ_FULL
                                                          : BYTES_PER_BPS_HZ_HALF;
}

// Length in bytes, without padding, of a frame of this layer, MPEG version and
// sample rate at a bitrate in kbps. A Layer I frame is a whole number of 4-byte
// slots.
size_t frame_bytes_unpadded(const Mp3FrameInfo& info, uint32_t bitrate_kbps) {
    const uint32_t bps = bitrate_kbps * BPS_PER_KBPS;
    if (info.layer == 1) {
        return static_cast<size_t>((LAYER1_SLOTS_PER_BPS_HZ * bps) / info.sample_rate) *
               LAYER1_SLOT_BYTES;
    }
    return static_cast<size_t>((frame_bytes_per_bps_hz(info) * bps) / info.sample_rate);
}

// Bitrate in kbps, rounded to the nearest, of a free-format frame whose length
// without padding is `bytes`. pvmp3_free_format_bitrate() reports the same.
uint32_t free_format_bitrate(const Mp3FrameInfo& info, size_t bytes) {
    const uint32_t den = frame_bytes_per_bps_hz(info) * BPS_PER_KBPS;
    return static_cast<uint32_t>((bytes * info.sample_rate + (den / 2)) / den);
}

// True when the 4 bytes at `next` are a free-format header that continues the
// free-format stream whose header is at `header`: the same MPEG version, layer
// and protection bit (byte 1), bitrate index 0 and sample rate (the top 6 bits
// of byte 2), and channel count (mono or not). Padding, the private bit, the
// stereo mode and the rest may change from frame to frame.
bool continues_free_format(const uint8_t* header, const uint8_t* next) {
    // NOLINTBEGIN(readability-magic-numbers)
    constexpr uint8_t RATE_MASK = 0xFC;  // bitrate index and sample rate index
    const bool mono = (header[3] >> 6) == 0x03;
    const bool next_mono = (next[3] >> 6) == 0x03;
    return next[0] == MP3_SYNC_BYTE0 && next[1] == header[1] &&
           (next[2] & RATE_MASK) == (header[2] & RATE_MASK) && mono == next_mono;
    // NOLINTEND(readability-magic-numbers)
}

// Bytes measure_free_frame() looks through for the end of a free-format frame:
// the whole input buffer
constexpr size_t FREE_SEARCH_BYTES = MP3_INPUT_BUFFER_SIZE;

// Highest free-format Layer III bitrate looked for, in kbps: the highest that
// lame writes. (Layers I and II end at their highest standard bitrate.)
constexpr uint32_t FREE_BITRATE_MAX = 640;

// Gaps (frame ends on a header) that measure_free_frame() asks for
constexpr size_t FREE_GAPS = 4;

// Layer III side information bytes, by MPEG1 or not and mono or not
// NOLINTBEGIN(readability-magic-numbers)
constexpr size_t SIDE_INFO_MPEG1_MONO = 17;
constexpr size_t SIDE_INFO_MPEG1_STEREO = 32;
constexpr size_t SIDE_INFO_LSF_MONO = 9;
constexpr size_t SIDE_INFO_LSF_STEREO = 17;
// NOLINTEND(readability-magic-numbers)

constexpr size_t FRAME_CRC_BYTES = 2;

// Bytes of a Layer III frame up to the end of its side information
size_t layer3_header_bytes(const Mp3FrameInfo& info, const uint8_t* header) {
    const size_t bytes = 4 + (((header[1] & 0x01) == 0) ? FRAME_CRC_BYTES : 0);
    if (info.version == MP3_MPEG1) {
        return bytes + ((info.channels == 1) ? SIDE_INFO_MPEG1_MONO : SIDE_INFO_MPEG1_STEREO);
    }
    return bytes + ((info.channels == 1) ? SIDE_INFO_LSF_MONO : SIDE_INFO_LSF_STEREO);
}

// The most layer3_header_bytes() returns
constexpr size_t LAYER3_HEADER_BYTES_MAX = 4 + FRAME_CRC_BYTES + SIDE_INFO_MPEG1_STEREO;

// What a Layer III frame's side information says about its main data
struct SideInfoSummary {
    bool valid;           // False for values no encoder writes
    uint32_t main_begin;  // Bytes its main data starts before the frame (main_data_begin)
    uint32_t main_bits;   // Length of its main data in bits
};

// Read the side information of a Layer III frame of which at least
// layer3_header_bytes() are there. Junk that looks like a header seldom has
// valid side information: big_values above 288, a switched window with the
// normal block type, the reserved emphasis or a wrong CRC give it away.
SideInfoSummary read_side_info(const uint8_t* frame, const Mp3FrameInfo& info) {
    // NOLINTBEGIN(readability-magic-numbers)
    SideInfoSummary out = {false, 0, 0};
    const size_t end = layer3_header_bytes(info, frame);
    if ((frame[3] & 0x03) == 0x02) {
        return out;
    }
    size_t pos = 4;  // Next byte
    if ((frame[1] & 0x01) == 0) {
        // The CRC covers the last two header bytes and the side information
        const uint32_t sent = (static_cast<uint32_t>(frame[4]) << 8) | frame[5];
        uint32 crc = 0xFFFF;
        calculate_crc((static_cast<uint32_t>(frame[2]) << 8) | frame[3], 16, &crc);
        pos += FRAME_CRC_BYTES;
        for (size_t i = pos; i < end; i++) {
            calculate_crc(frame[i], 8, &crc);
        }
        if (crc != sent) {
            return out;
        }
    }

    size_t bit = pos * 8;
    // Up to 12 bits, which lie in at most 3 bytes, all before `end` + 1: the
    // last field read ends well before the side information does
    const auto get = [&](size_t n) {
        const uint8_t* p = frame + (bit >> 3);
        const uint32_t word = (static_cast<uint32_t>(p[0]) << 16) |
                              (static_cast<uint32_t>(p[1]) << 8) | static_cast<uint32_t>(p[2]);
        const uint32_t value = (word >> (24 - (bit & 7) - n)) & ((1U << n) - 1);
        bit += n;
        return value;
    };
    const bool mpeg1 = info.version == MP3_MPEG1;
    const bool mono = info.channels == 1;
    out.main_begin = get(mpeg1 ? 9 : 8);
    // Private bits, and MPEG1's scalefactor selection (4 bits per channel)
    bit += mpeg1 ? (mono ? 5 + 4 : 3 + 8) : (mono ? 1 : 2);
    const size_t parts = static_cast<size_t>(mpeg1 ? 2 : 1) * info.channels;
    for (size_t i = 0; i < parts; i++) {
        out.main_bits += get(12);  // part2_3_length
        if (get(9) > 288) {        // big_values
            return out;
        }
        bit += 8 + (mpeg1 ? 4 : 9);  // global_gain, scalefac_compress
        const bool window_switching = get(1) != 0;
        if (window_switching && get(2) == 0) {  // block_type
            return out;
        }
        // The rest of the 22 bits of block or table selection, and the last
        // flags: MPEG1 has preflag as well
        bit += static_cast<size_t>(window_switching ? 20 : 22) + (mpeg1 ? 3 : 2);
    }
    out.valid = true;
    return out;
    // NOLINTEND(readability-magic-numbers)
}

// Whether a Layer III frame of this length and the one after it, at `next`
// with at least LAYER3_HEADER_BYTES_MAX bytes, are plainly of one free-format
// stream, for a frame too long for the search to hold a third header: the
// header fields an encoder keeps (stereo mode, copyright, original, emphasis)
// agree, the second frame's side information is valid too, and the first's
// main data ends before the second's starts. Without `silence_counts`, two
// frames with no main data (digital silence, or zeros after a header-like
// pattern) prove nothing.
bool same_free_stream(const uint8_t* frame, const uint8_t* next, size_t length,
                      const Mp3FrameInfo& info, bool silence_counts) {
    constexpr uint8_t KEPT_FIELDS = 0xCF;  // All of byte 3 but the mode extension
    if (((frame[3] ^ next[3]) & KEPT_FIELDS) != 0) {
        return false;
    }
    const SideInfoSummary a = read_side_info(frame, info);
    const SideInfoSummary b = read_side_info(next, info);
    const size_t main_bytes = length - layer3_header_bytes(info, frame);
    return a.valid && b.valid && (silence_counts || a.main_bits + b.main_bits > 0) &&
           a.main_bits + (b.main_begin * 8) <= (a.main_begin + main_bytes) * 8;
}

// The shortest free-format frame measure_free_frame() considers, padding
// included: one that holds its header, CRC word and (Layer III) side
// information, and for Layers I and II a byte of bit allocation. Free format
// has no lowest bitrate (lame writes down to 8 kbps), so the floor is
// structural.
size_t free_frame_floor(const Mp3FrameInfo& info, const uint8_t* header) {
    if (info.layer == 3) {
        return layer3_header_bytes(info, header) + info.padding;
    }
    size_t bytes = 4 + (((header[1] & 0x01) == 0) ? FRAME_CRC_BYTES : 0) + 1;
    if (info.layer == 1) {
        bytes = ((bytes + LAYER1_SLOT_BYTES - 1) / LAYER1_SLOT_BYTES) * LAYER1_SLOT_BYTES;
    }
    return bytes + info.padding;
}

// The longest one, padding included. A Layer III frame leaves room in the
// search for the next frame's side information (same_free_stream()).
size_t free_frame_ceiling(const Mp3FrameInfo& info) {
    if (info.layer == 3) {
        return std::min(frame_bytes_unpadded(info, FREE_BITRATE_MAX) + info.padding,
                        FREE_SEARCH_BYTES - LAYER3_HEADER_BYTES_MAX);
    }
    return frame_bytes_unpadded(info, bitrate_table(info.layer, info.version)[BITRATE_INDEX_MAX]) +
           info.padding;
}

// True when the 4 bytes at `next` start an ID3v1, ID3v2 or APE tag, which may
// follow a stream's last frame
bool starts_tag(const uint8_t* next) {
    return (next[0] == 'T' && next[1] == 'A' && next[2] == 'G') ||
           (next[0] == 'I' && next[1] == 'D' && next[2] == '3') ||
           (next[0] == 'A' && next[1] == 'P' && next[2] == 'E' && next[3] == 'T');
}

// Whether the first n (0 to 3) bytes of a frame header or tag can be these
bool could_start_frame_or_tag(const uint8_t* next, size_t n) {
    if (n == 0) {
        return true;
    }
    if (next[0] == 0xFF) {
        return n < 2 || is_sync_pair(next[0], next[1]);
    }
    return std::memcmp(next, "TAG", n) == 0 || std::memcmp(next, "ID3", n) == 0 ||
           std::memcmp(next, "APE", n) == 0;
}

// Whether a free-format frame of this length holds a header continuing its
// stream (continues_free_format()): the stream's frames are shorter than that
bool holds_continuing_header(const uint8_t* frame, size_t length) {
    for (size_t off = 1; off + FRAME_CONFIRM_BYTES <= length; off++) {
        if (continues_free_format(frame, frame + off)) {
            return true;
        }
    }
    return false;
}

// Whether a free-format frame of this length is two or more frames of its stream:
// a header continuing it divides it evenly, give or take padding slots. (One
// anywhere else inside is chance: a few hours of audio hold some.)
bool holds_several_frames(const uint8_t* frame, size_t length, size_t slot) {
    for (size_t off = FRAME_CONFIRM_BYTES; off <= (length / 2) + slot; off++) {
        if (off + FRAME_CONFIRM_BYTES <= length && continues_free_format(frame, frame + off)) {
            const size_t count = (length + (off / 2)) / off;
            const size_t whole = count * off;
            if (std::max(whole, length) - std::min(whole, length) <= count * slot) {
                return true;
            }
        }
    }
    return false;
}

// Whether the free-format stream whose header is at `data` goes on further along
// with frames of `base` bytes (without padding): two headers continuing it are
// that far apart. Then a frame that ends on no header was only damaged. With
// `at_end`, a frame that ends exactly with the bytes counts too.
bool resumes_with_length(const uint8_t* data, size_t len, size_t base, size_t slot, bool at_end) {
    for (size_t off = FRAME_CONFIRM_BYTES; off + base <= len; off++) {
        if (!continues_free_format(data, data + off)) {
            continue;
        }
        // NOLINTNEXTLINE(readability-magic-numbers)
        const size_t next = off + base + (((data[off + 2] & 0x02) != 0) ? slot : 0);
        if ((at_end && next == len) ||
            (next + FRAME_CONFIRM_BYTES <= len && continues_free_format(data, data + next))) {
            return true;
        }
    }
    return false;
}

// Largest tag accepted mid-stream (after the first frame was probed).
// Leading ID3v2 tags keep the full 256 MB the syncsafe size field can
// express, but a mid-stream magic match can also be desynced garbage whose
// fabricated size would silently swallow real audio, so bound the damage.
// Genuine mid-stream tags come from stream stitching and are small; even
// album art fits easily.
constexpr size_t MP3_MAX_MIDSTREAM_TAG_SIZE = static_cast<size_t>(16) * 1024 * 1024;

// ID3v2: 10-byte header starting with "ID3".
constexpr size_t MP3_ID3V2_HEADER_SIZE = 10;

// ID3v1: fixed 128-byte trailer starting with "TAG".
constexpr size_t MP3_ID3V1_TAG_SIZE = 128;
constexpr size_t MP3_ID3V1_MAGIC_SIZE = 3;

// APEv1/v2: 32-byte header/footer starting with "APETAGEX".
constexpr size_t MP3_APE_BLOCK_SIZE = 32;
constexpr size_t MP3_APE_MAGIC_SIZE = 8;
constexpr uint8_t MP3_APE_MAGIC[MP3_APE_MAGIC_SIZE] = {'A', 'P', 'E', 'T', 'A', 'G', 'E', 'X'};

// True if the first len bytes could begin an ID3v2 tag ("ID3" prefix).
constexpr bool is_id3v2_prefix(const uint8_t* data, size_t len) {
    // NOLINTNEXTLINE(readability-magic-numbers)
    return len >= 1 && data[0] == 0x49 && (len < 2 || data[1] == 0x44) &&
           (len < 3 || data[2] == 0x33);  // NOLINT(readability-magic-numbers)
}

// True if the first len bytes could begin an ID3v1 trailer ("TAG" prefix).
constexpr bool is_id3v1_prefix(const uint8_t* data, size_t len) {
    return len >= 1 && data[0] == 'T' && (len < 2 || data[1] == 'A') && (len < 3 || data[2] == 'G');
}

// True if the first len bytes could begin an APE tag ("APETAGEX" prefix).
constexpr bool is_ape_prefix(const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len && i < MP3_APE_MAGIC_SIZE; i++) {
        if (data[i] != MP3_APE_MAGIC[i]) {
            return false;
        }
    }
    return len >= 1;
}

// Parse a 32-byte APE header/footer block and return the total bytes to skip
// starting at the magic, or 0 if the block is not a plausible APE tag. The
// declared tag size covers the items and footer but not the header, so a
// header block (flags bit 29) skips 32 + size; a footer block encountered
// while reading forward means the items already went by (headerless APEv1),
// so only the 32 footer bytes remain to skip.
size_t parse_ape_tag_size(const uint8_t* data, size_t len) {
    if (len < MP3_APE_BLOCK_SIZE || !is_ape_prefix(data, MP3_APE_MAGIC_SIZE)) {
        return 0;
    }
    // All multi-byte fields are little-endian.
    // NOLINTBEGIN(readability-magic-numbers)
    uint32_t version = static_cast<uint32_t>(data[8]) | (static_cast<uint32_t>(data[9]) << 8) |
                       (static_cast<uint32_t>(data[10]) << 16) |
                       (static_cast<uint32_t>(data[11]) << 24);
    uint32_t size = static_cast<uint32_t>(data[12]) | (static_cast<uint32_t>(data[13]) << 8) |
                    (static_cast<uint32_t>(data[14]) << 16) |
                    (static_cast<uint32_t>(data[15]) << 24);
    uint32_t flags = static_cast<uint32_t>(data[20]) | (static_cast<uint32_t>(data[21]) << 8) |
                     (static_cast<uint32_t>(data[22]) << 16) |
                     (static_cast<uint32_t>(data[23]) << 24);
    if (version != 1000 && version != 2000) {
        return 0;
    }
    if (size < MP3_APE_BLOCK_SIZE || size > MP3_MAX_MIDSTREAM_TAG_SIZE) {
        return 0;
    }
    const bool is_header = (flags & 0x20000000U) != 0;
    // NOLINTEND(readability-magic-numbers)
    return is_header ? MP3_APE_BLOCK_SIZE + size : MP3_APE_BLOCK_SIZE;
}

}  // namespace

// ============================================================================
// Lifecycle
// ============================================================================

Mp3Decoder::Mp3Decoder() {
    // Lazy allocation: all resources allocated on first decode() call
}

Mp3Decoder::~Mp3Decoder() {
    mp3_free(this->decoder_memory_);
    mp3_free(this->input_buffer_);
}

// ============================================================================
// Core API
// ============================================================================

Mp3Result Mp3Decoder::decode(const uint8_t* input, size_t input_len, uint8_t* output,
                             size_t output_size, size_t& bytes_consumed, size_t& samples_decoded) {
    bytes_consumed = 0;
    samples_decoded = 0;

    // A null input with no bytes is valid: it supplies no new input, which is
    // how a caller drains pending output after its last chunk.
    if (!output || (!input && input_len > 0)) {
        return MP3_INPUT_INVALID;
    }
    if (!input) {
        input = &NO_INPUT;
    }

    // Lazy init on first decode call
    if (!this->initialized_) {
        Mp3Result init_result = this->initialize();
        if (init_result != MP3_OK) {
            return init_result;
        }
    }

    // A step can make progress the caller cannot see: consume no input and
    // output nothing, yet drop or compact bytes in the internal buffer (a
    // resync shift past an invalid header, an Info frame skipped after a format
    // change, a held frame that falls entirely inside the gapless start trim).
    // Run another step then, so a call that consumes and outputs nothing always
    // means the decoder can go no further without more input. Every extra step
    // shrinks the internal buffer, so this ends.
    while (true) {
        const size_t fill_before = this->input_buffer_fill_;
        const Mp3Result result = this->decode_step(input, input_len, output, output_size,
                                                   bytes_consumed, samples_decoded);
        if (bytes_consumed > 0 || samples_decoded > 0 || this->input_buffer_fill_ >= fill_before ||
            (result != MP3_OK && result != MP3_NEED_MORE_DATA)) {
            return result;
        }
    }
}

Mp3Result Mp3Decoder::decode_step(const uint8_t* input, size_t input_len, uint8_t* output,
                                  size_t output_size, size_t& bytes_consumed,
                                  size_t& samples_decoded) {
    bytes_consumed = 0;
    samples_decoded = 0;

    // Pending output from the last decoded frame goes out first, before any
    // input is read (and so before the tag, end-of-stream and format-change
    // checks below): NEED_MORE_DATA and end of stream are reported only once
    // nothing is pending.
    if (this->pending_steps_ > 0 || this->staged_frames() > 0) {
        const size_t capacity = output_size / (this->output_channels_ * sizeof(int16_t));
        if (capacity == 0) {
            return MP3_OUTPUT_BUFFER_TOO_SMALL;
        }
        samples_decoded = this->emit_pending(reinterpret_cast<int16_t*>(output), capacity);
        if (samples_decoded > 0 || this->pending_steps_ > 0 || this->staged_frames() > 0) {
            return MP3_OK;
        }
        // Everything that was pending fell in a gapless trim; go on to the input
    }

    // Metadata tag skipping: skip non-audio bytes before they reach the
    // decoder. Handles ID3v2 tags (leading, or mid-stream for chained files)
    // plus, once the stream format is probed, trailing ID3v1 "TAG" and APE
    // "APETAGEX" tags, which sit at the end of a file or between chained
    // tracks.

    // Continue an in-progress tag skip
    if (this->tag_skip_remaining_ > 0) {
        size_t skip = std::min(input_len, this->tag_skip_remaining_);
        bytes_consumed = skip;
        this->tag_skip_remaining_ -= skip;
        return MP3_NEED_MORE_DATA;
    }

    // Detect a new tag at the current input position (direct path only).
    // When partial data is already buffered, only a fragment that was
    // classified as a possible tag when it was buffered (pending_tag_) may
    // enter a continuation path; buffer content alone is not trusted, since
    // desynced garbage can spell a tag magic by coincidence.
    if (this->input_buffer_fill_ == 0 && input_len > 0) {
        // Quick check for "ID3" signature before committing to full parse
        // NOLINTNEXTLINE(readability-magic-numbers)
        if (input_len >= 3 && input[0] == 0x49 && input[1] == 0x44 && input[2] == 0x33) {
            // NOLINTNEXTLINE(readability-magic-numbers)
            if (input_len < 10) {
                // Not enough bytes to parse the full ID3v2 header -- buffer and wait
                std::memcpy(this->input_buffer_, input, input_len);
                this->input_buffer_fill_ = input_len;
                this->pending_tag_ = PendingTag::ID3V2;
                bytes_consumed = input_len;
                return MP3_NEED_MORE_DATA;
            }
            size_t tag_size = Mp3Decoder::parse_id3v2_tag_size(input, input_len);
            if (tag_size > 0 && (!this->probe_done_ || tag_size <= MP3_MAX_MIDSTREAM_TAG_SIZE)) {
                size_t skip = std::min(input_len, tag_size);
                bytes_consumed = skip;
                this->tag_skip_remaining_ = tag_size - skip;
                return MP3_NEED_MORE_DATA;
            }
        } else if (this->probe_done_ && is_id3v1_prefix(input, input_len)) {
            if (input_len < MP3_ID3V1_MAGIC_SIZE) {
                // Fragment of a possible "TAG" trailer -- buffer and wait
                std::memcpy(this->input_buffer_, input, input_len);
                this->input_buffer_fill_ = input_len;
                this->pending_tag_ = PendingTag::ID3V1;
                bytes_consumed = input_len;
                return MP3_NEED_MORE_DATA;
            }
            // Full "TAG" magic at a frame boundary: fixed 128-byte trailer.
            // A frame can never start with 'T', so at worst a desynced
            // stream loses 128 garbage bytes here before resyncing.
            size_t skip = std::min(input_len, MP3_ID3V1_TAG_SIZE);
            bytes_consumed = skip;
            this->tag_skip_remaining_ = MP3_ID3V1_TAG_SIZE - skip;
            return MP3_NEED_MORE_DATA;
        } else if (this->probe_done_ && is_ape_prefix(input, input_len)) {
            if (input_len < MP3_APE_BLOCK_SIZE) {
                // Fragment of a possible APE header/footer -- buffer until
                // the full 32-byte block is available to validate.
                std::memcpy(this->input_buffer_, input, input_len);
                this->input_buffer_fill_ = input_len;
                this->pending_tag_ = PendingTag::APE;
                bytes_consumed = input_len;
                return MP3_NEED_MORE_DATA;
            }
            size_t tag_total = parse_ape_tag_size(input, input_len);
            if (tag_total > 0) {
                size_t skip = std::min(input_len, tag_total);
                bytes_consumed = skip;
                this->tag_skip_remaining_ = tag_total - skip;
                return MP3_NEED_MORE_DATA;
            }
            // Full magic but implausible fields: fall through to resync
        }
    } else if (this->pending_tag_ == PendingTag::ID3V2) {
        // Partial ID3v2 header was buffered from a previous call -- accumulate
        // enough bytes to parse the 10-byte header. Buffering sites cap the
        // fragment below 10 bytes, so `need` is always positive.
        // NOLINTNEXTLINE(readability-magic-numbers)
        size_t need = 10 - this->input_buffer_fill_;
        size_t to_copy = std::min(need, input_len);
        std::memcpy(this->input_buffer_ + this->input_buffer_fill_, input, to_copy);
        this->input_buffer_fill_ += to_copy;

        // NOLINTNEXTLINE(readability-magic-numbers)
        if (this->input_buffer_fill_ < 10) {
            // Still not enough -- keep waiting
            bytes_consumed = to_copy;
            return MP3_NEED_MORE_DATA;
        }

        this->pending_tag_ = PendingTag::NONE;
        size_t tag_size =
            Mp3Decoder::parse_id3v2_tag_size(this->input_buffer_, this->input_buffer_fill_);
        if (tag_size > 0 && (!this->probe_done_ || tag_size <= MP3_MAX_MIDSTREAM_TAG_SIZE)) {
            // The 10-byte header spans previous + current input.
            // Remaining tag bytes = total - header bytes already consumed.
            // NOLINTNEXTLINE(readability-magic-numbers)
            size_t remaining_tag = tag_size - 10;
            this->input_buffer_fill_ = 0;

            // Skip as much of the remaining tag body from current input as possible
            size_t remaining_input = input_len - to_copy;
            size_t extra_skip = std::min(remaining_input, remaining_tag);
            bytes_consumed = to_copy + extra_skip;
            this->tag_skip_remaining_ = remaining_tag - extra_skip;
            return MP3_NEED_MORE_DATA;
        }
        // Not a valid (or not an acceptable) ID3v2 tag -- the to_copy bytes
        // are already in the internal buffer; consume them and let the next
        // call resync via decode_buffered()
        bytes_consumed = to_copy;
        return MP3_NEED_MORE_DATA;
    } else if (this->pending_tag_ == PendingTag::ID3V1) {
        // Partial "TAG" magic was buffered -- accumulate the 3 magic bytes.
        size_t need = MP3_ID3V1_MAGIC_SIZE - this->input_buffer_fill_;
        size_t to_copy = std::min(need, input_len);
        std::memcpy(this->input_buffer_ + this->input_buffer_fill_, input, to_copy);
        this->input_buffer_fill_ += to_copy;

        if (this->input_buffer_fill_ < MP3_ID3V1_MAGIC_SIZE) {
            bytes_consumed = to_copy;
            return MP3_NEED_MORE_DATA;
        }

        this->pending_tag_ = PendingTag::NONE;
        if (this->input_buffer_[0] == 'T' && this->input_buffer_[1] == 'A' &&
            this->input_buffer_[2] == 'G') {
            size_t remaining_tag = MP3_ID3V1_TAG_SIZE - MP3_ID3V1_MAGIC_SIZE;
            this->input_buffer_fill_ = 0;

            size_t remaining_input = input_len - to_copy;
            size_t extra_skip = std::min(remaining_input, remaining_tag);
            bytes_consumed = to_copy + extra_skip;
            this->tag_skip_remaining_ = remaining_tag - extra_skip;
            return MP3_NEED_MORE_DATA;
        }
        // Not a "TAG" trailer -- leave the bytes for the resync path
        bytes_consumed = to_copy;
        return MP3_NEED_MORE_DATA;
    } else if (this->pending_tag_ == PendingTag::APE) {
        // Partial APE magic was buffered -- accumulate the full 32-byte block.
        size_t need = MP3_APE_BLOCK_SIZE - this->input_buffer_fill_;
        size_t to_copy = std::min(need, input_len);
        std::memcpy(this->input_buffer_ + this->input_buffer_fill_, input, to_copy);
        this->input_buffer_fill_ += to_copy;

        if (this->input_buffer_fill_ < MP3_APE_BLOCK_SIZE) {
            bytes_consumed = to_copy;
            return MP3_NEED_MORE_DATA;
        }

        this->pending_tag_ = PendingTag::NONE;
        size_t tag_total = parse_ape_tag_size(this->input_buffer_, this->input_buffer_fill_);
        if (tag_total > 0) {
            size_t remaining_tag = tag_total - MP3_APE_BLOCK_SIZE;
            this->input_buffer_fill_ = 0;

            size_t remaining_input = input_len - to_copy;
            size_t extra_skip = std::min(remaining_input, remaining_tag);
            bytes_consumed = to_copy + extra_skip;
            this->tag_skip_remaining_ = remaining_tag - extra_skip;
            return MP3_NEED_MORE_DATA;
        }
        // Not a plausible APE block -- leave the bytes for the resync path
        bytes_consumed = to_copy;
        return MP3_NEED_MORE_DATA;
    }

    // Probe: parse the first MP3 frame header to determine stream properties
    // (sample rate, channel count, bitrate) without decoding audio.
    if (!this->probe_done_) {
        return this->run_probe(input, input_len, bytes_consumed);
    }

    if (input_len == 0 && this->input_buffer_fill_ == 0) {
        return MP3_OK;
    }

    // The output must hold one frame (one sample per channel); whatever part
    // of the MP3 frame does not fit stays pending for the next calls. Reject a
    // too-small buffer before setting up the decode. output_channels_ holds the
    // established stream format. A mid-stream change is not visible yet here;
    // detect_format_change catches it during the decode and returns
    // MP3_STREAM_INFO_CHANGED without decoding the frame, so the caller
    // reconfigures and retries. This check then re-runs against the new format
    // before that frame is decoded. OpenCore re-checks the bound as a backstop
    // (see setup_decode_ext).
    const size_t capacity = output_size / (this->output_channels_ * sizeof(int16_t));
    if (capacity == 0) {
        return MP3_OUTPUT_BUFFER_TOO_SMALL;
    }

    // Set up the decoder external struct for this frame
    tPVMP3DecoderExternal ext;
    this->setup_decode_ext(ext, output_size);

    bool frame_decoded = false;
    Mp3Result result = MP3_OK;

    if (this->input_buffer_fill_ == 0) {
        result = this->decode_direct(ext, input, input_len, bytes_consumed, frame_decoded);
    } else {
        result = this->decode_buffered(ext, input, input_len, bytes_consumed, frame_decoded);
    }

    if (result != MP3_OK || !frame_decoded) {
        return result;
    }

    this->finalize_decode(ext);
    samples_decoded = this->emit_pending(reinterpret_cast<int16_t*>(output), capacity);
    return MP3_OK;
}

// ============================================================================
// Accessors
// ============================================================================

size_t Mp3Decoder::get_pending_samples() const {
    size_t frames = this->pending_steps_ * SYNTHESIS_STEP_FRAMES;
    // Frames still inside the gapless start or end trim are never output
    frames -= std::min(frames, this->start_skip_remaining_);
    if (this->end_trim_active_) {
        frames = std::min(frames, this->output_samples_remaining_);
    }
    // Plus the rest of a split step, already past both trims
    return frames + this->staged_frames();
}

size_t Mp3Decoder::get_samples_per_frame() const {
    if (!this->probe_done_) {
        return 0;
    }
    if (this->layer_ == 1) {
        return SAMPLES_PER_FRAME_LAYER1;
    }
    return (this->version_ == MP3_MPEG1 || this->layer_ == 2) ? SAMPLES_PER_FRAME_FULL
                                                              : SAMPLES_PER_FRAME_HALF;
}

// ============================================================================
// Mutators
// ============================================================================

void Mp3Decoder::reset() {
    // Keep the decoder state and input buffer (both fixed size) for the next
    // stream; only the destructor frees them. pvmp3_InitDecoder() clears every
    // piece of codec state that carries from one frame to the next, so the
    // reused memory decodes exactly as a fresh allocation would.
    if (this->initialized_) {
        this->init_codec();
    }

    this->input_buffer_fill_ = 0;
    this->expected_frame_length_ = 0;
    this->expected_frame_info_ = Mp3FrameInfo{};
    this->free_format_ = Mp3FrameInfo{};
    this->free_trust_ = FreeTrust::CONFIRMED;
    this->free_stream_ = false;
    this->pending_steps_ = 0;
    this->staged_begin_ = 0;
    this->staged_end_ = 0;
    this->pending_tag_ = PendingTag::NONE;
    this->tag_skip_remaining_ = 0;
    this->start_skip_remaining_ = 0;
    this->output_samples_remaining_ = 0;
    this->sample_rate_ = 0;
    this->bitrate_ = 0;
    this->output_channels_ = 0;
    this->version_ = MP3_MPEG1;
    this->layer_ = 0;
    this->end_trim_active_ = false;
    this->probe_done_ = false;
    this->vbr_header_checked_ = false;
    // equalizer_ is user configuration and is intentionally kept
}

// ============================================================================
// Internal Helpers
// ============================================================================

Mp3Result Mp3Decoder::initialize() {
    // A buffer allocated by an earlier call that failed on the other is kept,
    // so a retry allocates only what is missing
    if (!this->decoder_memory_) {
        this->decoder_memory_ = mp3_malloc(pvmp3_decoderMemRequirements());
        if (!this->decoder_memory_) {
            return MP3_ALLOCATION_FAILED;
        }
    }
    if (!this->input_buffer_) {
        this->input_buffer_ = static_cast<uint8_t*>(mp3_malloc(MP3_INPUT_BUFFER_SIZE));
        if (!this->input_buffer_) {
            return MP3_ALLOCATION_FAILED;
        }
    }

    // The wrapper's stream state is already clean: nothing changes it before the
    // decoder is initialized, and reset() clears it
    this->init_codec();
    this->initialized_ = true;
    return MP3_OK;
}

void Mp3Decoder::init_codec() {
    tPVMP3DecoderExternal ext;
    std::memset(&ext, 0, sizeof(ext));

    ext.pInputBuffer = this->input_buffer_;
    ext.inputBufferMaxLength = static_cast<int32>(MP3_INPUT_BUFFER_SIZE);
    ext.inputBufferCurrentLength = 0;
    ext.inputBufferUsedLength = 0;
    ext.equalizerType = flat;
    ext.crcEnabled = 0;
    ext.outputFrameSize = 0;

    pvmp3_InitDecoder(&ext, this->decoder_memory_);
}

Mp3Result Mp3Decoder::run_probe(const uint8_t* input, size_t input_len, size_t& bytes_consumed) {
    // Parse the first MP3 frame header to determine stream properties.
    // No decoding needed -- all info is in the 4-byte header.
    //
    // The header must first be confirmed by the header after its frame (see
    // needs_confirmation()). Two outcomes on success:
    //   Fast path  (input_buffer_fill_ == 0 here): the caller's input holds
    //     the frame and the 4 bytes after it. Parse and confirm in place,
    //     leave the internal buffer empty, and report bytes_consumed = 0, so
    //     the next decode() call enters decode_direct() and zero-copies into
    //     pvmp3.
    //   Slow path  (the input does not reach the next header): buffer the
    //     frame and the 4 bytes after it, reporting the bytes taken through
    //     MP3_NEED_MORE_DATA, then confirm on a call that takes nothing. The
    //     next decode() call enters decode_buffered() with the frame held.
    // A call with no input accepts the header unconfirmed, as the end of the
    // input, once its whole frame is present (so a one-frame file decodes).
    bytes_consumed = 0;
    const uint8_t* header_data = nullptr;
    size_t header_data_len = 0;

    if (this->input_buffer_fill_ > 0) {
        // Slow path: top up the internal buffer to 4 header bytes
        if (this->input_buffer_fill_ < 4) {
            size_t need = 4 - this->input_buffer_fill_;
            size_t to_copy = std::min(need, input_len);
            std::memcpy(this->input_buffer_ + this->input_buffer_fill_, input, to_copy);
            this->input_buffer_fill_ += to_copy;
            bytes_consumed = to_copy;

            if (this->input_buffer_fill_ < 4) {
                return MP3_NEED_MORE_DATA;
            }
        }
        header_data = this->input_buffer_;
        header_data_len = this->input_buffer_fill_;
    } else {
        // Fast path: parse directly from caller's input if we have 4 bytes;
        // otherwise stash what we got and fall into the slow path next call.
        // Classify the fragment (see decode_direct) so a leading tag arriving
        // in 1-2 byte pieces still reaches the tag-continuation path.
        if (input_len < 4) {
            std::memcpy(this->input_buffer_, input, input_len);
            this->input_buffer_fill_ = input_len;
            this->pending_tag_ = this->classify_fragment(input, input_len);
            bytes_consumed = input_len;
            return MP3_NEED_MORE_DATA;
        }
        header_data = input;
        header_data_len = input_len;
    }

    Mp3FrameInfo info = this->parse_header(header_data, header_data_len);

    // A free-format header gives no length: find the header after its frame,
    // which confirms it too. Until the bytes decide it, buffer them as the
    // confirmation below does, and look among them for the standard frame the
    // probe would find if this header were junk. Not found within the longest
    // frame, it is junk (frame_length stays -1) and resynced below.
    if (FREE_FORMAT_ENABLED && info.free_format && info.frame_length < 0) {
        if (this->input_buffer_fill_ == 0) {
            // Fast path
            if (Mp3Decoder::measure_free_frame(input, input_len, input_len == 0, info) ==
                FreeLength::NEED_MORE) {
                this->hold_free_candidate(input, input_len, bytes_consumed);
                return MP3_NEED_MORE_DATA;
            }
        } else {
            const FreeLength found =
                this->measure_buffered_free_frame(input, input_len, bytes_consumed, info);
            if (found == FreeLength::NEED_MORE) {
                return MP3_NEED_MORE_DATA;
            }
            if (found == FreeLength::FOUND && bytes_consumed > 0) {
                return MP3_NEED_MORE_DATA;  // Report the bytes first, as below
            }
        }
    }

    if (info.frame_length > 0 && this->needs_confirmation(info)) {
        const size_t need = static_cast<size_t>(info.frame_length) + FRAME_CONFIRM_BYTES;
        if (this->input_buffer_fill_ == 0) {
            if (input_len < need) {
                // Fast path, next header not in the input yet: buffer it all
                // (need <= MP3_INPUT_BUFFER_SIZE) and continue on the slow path
                std::memcpy(this->input_buffer_, input, input_len);
                this->input_buffer_fill_ = input_len;
                bytes_consumed = input_len;
                return MP3_NEED_MORE_DATA;
            }
            if (!Mp3Decoder::confirms_frame(input + info.frame_length, info)) {
                info.frame_length = -1;  // not confirmed: resync below
            }
        } else if (this->input_buffer_fill_ < need) {
            // The header top-up above may already have taken some input
            const size_t left = input_len - bytes_consumed;
            const size_t to_copy = std::min(need - this->input_buffer_fill_, left);
            std::memcpy(this->input_buffer_ + this->input_buffer_fill_, input + bytes_consumed,
                        to_copy);
            this->input_buffer_fill_ += to_copy;
            bytes_consumed += to_copy;
            if (this->input_buffer_fill_ < need && input_len > 0) {
                return MP3_NEED_MORE_DATA;
            }
            // Bytes were taken this call: report them first, and the probe
            // result on the next call, so STREAM_INFO_READY never consumes the
            // frame body. A call with no input accepts the header unconfirmed,
            // as the end of the input, but only once its whole frame is here
            // (a one-frame file). Until then nothing is discarded: an empty
            // call may just be a caller with no new bytes yet, and the frame
            // is still being received.
            if (bytes_consumed > 0) {
                return MP3_NEED_MORE_DATA;
            }
            if (this->input_buffer_fill_ < static_cast<size_t>(info.frame_length)) {
                return MP3_NEED_MORE_DATA;
            }
        } else if (!Mp3Decoder::confirms_frame(this->input_buffer_ + info.frame_length, info)) {
            info.frame_length = -1;  // not confirmed: resync below
        }
    }

    if (info.frame_length < 0) {
        // Invalid header at current position -- resync. Buffered bytes jump to
        // the next candidate or tag in one shift (resync_buffer()): a rejected
        // candidate can leave a whole frame buffered, and shifting it one byte
        // per step would copy about a megabyte.
        if (this->input_buffer_fill_ > 0) {
            this->resync_buffer();
        } else {
            bytes_consumed = 1;
        }
        return MP3_NEED_MORE_DATA;
    }

    // Valid header -- extract stream properties. Do NOT pull frame body
    // bytes; the caller keeps the frame (fast path) or the internal buffer
    // already holds it (slow path).
    //
    // Deliberately do NOT set expected_frame_length_ here. On the fast path
    // the probe consumes no frame bytes, so the value would outlive its
    // frame: decode_direct() re-parses the caller's input anyway, and on the
    // slow path decode_buffered() re-derives it from the buffered header
    // bytes. A leftover value is actively dangerous: decode_direct() never
    // clears it while zero-copy decoding, so a later sub-4-byte garbage
    // fragment would pair with this frame's stale length and format in
    // decode_buffered(), pulling the wrong byte count and missing a format
    // change.
    this->sample_rate_ = info.sample_rate;
    this->output_channels_ = info.channels;
    this->bitrate_ = info.bitrate_kbps;
    this->version_ = info.version;
    this->layer_ = info.layer;
    if (FREE_FORMAT_ENABLED && info.free_format) {
        this->accept_free_frame(info);
        this->free_stream_ = true;
    }

    this->probe_done_ = true;
    return MP3_STREAM_INFO_READY;
}

Mp3FrameInfo Mp3Decoder::parse_mp3_frame_header(const uint8_t* data, size_t len) {
    Mp3FrameInfo info = {0, 0, 0, 0, MP3_MPEG1, 3, 0, false};

    // Need at least 4 bytes to extract the frame header
    if (len < 4) {
        return info;  // frame_length == 0 means need more data
    }

    // MP3 frame header bit layout:
    //   AAAAAAAA AAABBCCD EEEEFFGH IIJJKLMM
    //   A = 11-bit sync (all 1s)
    //   B = version (00=MPEG2.5, 01=reserved, 10=MPEG2, 11=MPEG1)
    //   C = layer (01=III, 10=II, 11=I)
    //   D = protection (0=CRC, 1=no CRC)
    //   E = bitrate index (4 bits)
    //   F = sample rate index (2 bits)
    //   G = padding (1 bit)
    //   H = private (1 bit)
    //   I = channel mode (00=stereo, 01=joint stereo, 10=dual channel, 11=mono)

    // Check 11-bit sync word: first 8 bits must be 0xFF, next 3 bits must be 0b111
    if (!is_sync_pair(data[0], data[1])) {
        info.frame_length = -1;
        return info;
    }

    // Extract version (bits 4-3 of byte 1)
    // NOLINTNEXTLINE(readability-magic-numbers)
    uint8_t version_bits = (data[1] >> 3) & 0x03;

    // 01 is reserved
    if (version_bits == 0x01) {
        info.frame_length = -1;
        return info;
    }

    // Extract layer (bits 2-1 of byte 1): 01 = III, 10 = II, 11 = I, 00 reserved.
    // MPEG2.5 defines Layer III only.
    // NOLINTNEXTLINE(readability-magic-numbers)
    uint8_t layer_bits = (data[1] >> 1) & 0x03;
    if (layer_bits == 0x00 || (layer_bits != 0x01 && (version_bits == 0x00 || !LAYER12_ENABLED))) {
        info.frame_length = -1;
        return info;  // Reserved layer, MPEG2.5 Layer I/II, or Layer I/II not built in
    }
    info.layer = static_cast<uint8_t>(4 - layer_bits);

    // Extract bitrate index (bits 7-4 of byte 2). Index 0 is free format,
    // handled below once the rest of the header is known.
    // NOLINTNEXTLINE(readability-magic-numbers)
    uint8_t bitrate_index = (data[2] >> 4) & 0x0F;
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (bitrate_index == 0x0F || (!FREE_FORMAT_ENABLED && bitrate_index == 0)) {
        info.frame_length = -1;
        return info;  // Bad index
    }

    // Extract sample rate index (bits 3-2 of byte 2)
    // NOLINTNEXTLINE(readability-magic-numbers)
    uint8_t samplerate_index = (data[2] >> 2) & 0x03;
    if (samplerate_index == 0x03) {
        info.frame_length = -1;
        return info;  // Reserved
    }

    // Extract padding (bit 1 of byte 2). A Layer I padding slot is 4 bytes.
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (((data[2] >> 1) & 0x01) != 0) {
        info.padding = (info.layer == 1) ? LAYER1_SLOT_BYTES : 1;
    }

    // Extract channel mode (bits 7-6 of byte 3): 11 = mono, everything else = 2 channels
    // NOLINTNEXTLINE(readability-magic-numbers)
    uint8_t channel_mode = (data[3] >> 6) & 0x03;
    info.channels = (channel_mode == 0x03) ? 1 : 2;

    // Sample rate lookup tables (Hz)
    // NOLINTNEXTLINE(readability-magic-numbers)
    static const uint16_t K_SAMPLE_RATES_MPEG1[3] = {44100, 48000, 32000};
    // NOLINTNEXTLINE(readability-magic-numbers)
    static const uint16_t K_SAMPLE_RATES_MPEG2[3] = {22050, 24000, 16000};
    // NOLINTNEXTLINE(readability-magic-numbers)
    static const uint16_t K_SAMPLE_RATES_MPEG25[3] = {11025, 12000, 8000};

    // NOLINTNEXTLINE(readability-magic-numbers)
    if (version_bits == 0x03) {
        info.sample_rate = K_SAMPLE_RATES_MPEG1[samplerate_index];
        info.version = MP3_MPEG1;
    } else if (version_bits == 0x02) {
        info.sample_rate = K_SAMPLE_RATES_MPEG2[samplerate_index];
        info.version = MP3_MPEG2;
    } else {
        // MPEG2.5 (version_bits == 0x00)
        info.sample_rate = K_SAMPLE_RATES_MPEG25[samplerate_index];
        info.version = MP3_MPEG2_5;
    }

    // Free format: a valid header, but its frame length is not in it. It is
    // measured from the next header (measure_free_frame()), or known from
    // earlier frames of the stream (parse_header()).
    if (FREE_FORMAT_ENABLED && bitrate_index == 0) {
        info.free_format = true;
        info.frame_length = -1;
        return info;
    }

    // Frame size (1152 samples per frame -> 144, 576 -> 72, Layer I in slots):
    //   Layer I:                    (12 * bitrate / sample_rate + padding) * 4
    //   Layer II, MPEG1 Layer III:  144 * bitrate / sample_rate + padding
    //   MPEG2/2.5 Layer III:         72 * bitrate / sample_rate + padding
    info.bitrate_kbps = bitrate_table(info.layer, info.version)[bitrate_index];
    const size_t frame_length = frame_bytes_unpadded(info, info.bitrate_kbps) + info.padding;

    // Sanity: minimum frame is 4 bytes (header). The buffer must hold the
    // largest frame plus the bytes that confirm it (see needs_confirmation()).
    if (frame_length < 4 || frame_length + FRAME_CONFIRM_BYTES > MP3_INPUT_BUFFER_SIZE) {
        info.frame_length = -1;
        return info;
    }

    info.frame_length = static_cast<int32_t>(frame_length);
    return info;
}

bool Mp3Decoder::free_length_stale(size_t length, bool input_ended) const {
    const uint8_t* frame = this->input_buffer_;
    const size_t fill = this->input_buffer_fill_;
    if (fill >= length + FRAME_CONFIRM_BYTES) {
        return !Mp3Decoder::starts_frame_or_tag(frame + length) ||
               holds_several_frames(frame, length,
                                    (this->free_format_.layer == 1) ? LAYER1_SLOT_BYTES : 1);
    }
    // A call with no input, the whole frame buffered but not all 4 bytes
    // after it (callers asked for more until then). The caller may be polling
    // between the pieces of its input, so the frame is not decoded if what is
    // here shows the length stale: bytes after it that start no header or
    // tag, or a header continuing the stream inside it (shorter frames). A
    // stream whose frames got longer cannot be told from one that ends here.
    if (!input_ended || fill < length) {
        return false;
    }
    return !could_start_frame_or_tag(frame + length, fill - length) ||
           holds_continuing_header(frame, length);
}

bool Mp3Decoder::starts_frame_or_tag(const uint8_t* next) {
    if (starts_tag(next)) {
        return true;
    }
    const Mp3FrameInfo n = Mp3Decoder::parse_mp3_frame_header(next, FRAME_CONFIRM_BYTES);
    return n.frame_length > 0 || n.free_format;
}

Mp3FrameInfo Mp3Decoder::parse_header(const uint8_t* data, size_t len) const {
    Mp3FrameInfo info = Mp3Decoder::parse_mp3_frame_header(data, len);
    if (!FREE_FORMAT_ENABLED || !info.free_format) {
        return info;
    }
    if (this->free_format_.frame_length > 0 && this->probe_done_ &&
        same_format(info, this->free_format_) && same_format(info, this->current_format())) {
        info.frame_length = this->free_format_.frame_length + info.padding;
        info.bitrate_kbps = this->free_format_.bitrate_kbps;
    }
    return info;
}

Mp3Decoder::FreeLength Mp3Decoder::measure_free_frame(const uint8_t* data, size_t len,
                                                      bool input_ended, Mp3FrameInfo& info) {
    // What the internal buffer holds, also for a caller's larger input: the
    // result must not depend on how the input is cut into pieces
    len = std::min(len, FREE_SEARCH_BYTES);

    // Padding slot bytes, and the unit a frame's length comes in
    const size_t slot = (info.layer == 1) ? LAYER1_SLOT_BYTES : 1;
    const size_t shortest = free_frame_floor(info, data);
    const size_t longest = free_frame_ceiling(info);

    // Most junk shows in its first bytes
    if (info.layer == 3) {
        if (len < layer3_header_bytes(info, data)) {
            return FreeLength::NEED_MORE;
        }
        const SideInfoSummary side = read_side_info(data, info);
        if (!side.valid || side.main_bits > (side.main_begin + longest) * 8) {
            return FreeLength::NONE;
        }
    }

    // The shortest frame first: a header further on may be a later frame's
    bool passed_over = false;  // A header-like pattern was rejected
    for (size_t length = shortest; length <= longest; length += slot) {
        if (length + FRAME_CONFIRM_BYTES > len) {
            if (len >= FREE_SEARCH_BYTES) {
                break;  // No candidate left
            }
            // More bytes may hold one. A call with no input decides nothing
            // here either: the caller may just have no new bytes yet.
            return FreeLength::NEED_MORE;
        }
        if (!continues_free_format(data, data + length)) {
            continue;
        }

        // Walk the frames after it at this length, as many as fit the search
        // (up to FREE_GAPS): each must end on a header too. Junk repeats
        // a header-like pattern now and then, but seldom at equal spacings
        // several times in a row. A frame is as long as the first, give or
        // take its own padding slot.
        const size_t base = length - info.padding;
        size_t end = length;  // End of the frames confirmed so far
        size_t gaps = 1;
        RunEnd run_end = RunEnd::FULL;
        size_t frame_end = 0;  // End of the frame after those
        while (gaps < FREE_GAPS) {
            // NOLINTNEXTLINE(readability-magic-numbers)
            frame_end = end + base + (((data[end + 2] & 0x02) != 0) ? slot : 0);
            if (frame_end + FRAME_CONFIRM_BYTES > FREE_SEARCH_BYTES) {
                run_end = RunEnd::SEARCH;
                break;
            }
            if (frame_end + FRAME_CONFIRM_BYTES > len) {
                if (input_ended && frame_end == len && gaps >= 2) {
                    run_end = RunEnd::INPUT;
                    break;
                }
                return FreeLength::NEED_MORE;  // This candidate cannot be decided yet
            }
            if (continues_free_format(data, data + frame_end)) {
                end = frame_end;
                gaps++;
                if (gaps == 2 && info.layer == 3 &&
                    same_free_stream(data, data + length, length, info, false)) {
                    run_end = RunEnd::PROVEN;
                    break;
                }
                continue;
            }
            if (starts_tag(data + frame_end)) {
                run_end = RunEnd::TAG;
                break;
            }
            run_end = RunEnd::BROKEN;
            if (gaps >= 2 && Mp3Decoder::starts_frame_or_tag(data + frame_end)) {
                // A header of another format or bitrate: a new stream, if its
                // own next header bears it out
                const FreeLength next =
                    Mp3Decoder::new_stream_follows(data, frame_end, len, input_ended);
                if (next == FreeLength::NEED_MORE) {
                    return FreeLength::NEED_MORE;
                }
                if (next == FreeLength::FOUND) {
                    run_end = RunEnd::NEW_STREAM;
                }
            }
            break;
        }

        // How the run ended decides how many gaps it needs:
        // - FULL (FREE_GAPS gaps), or a tag after any gaps: it stands.
        // - PROVEN (after two gaps, side information that fits together too:
        //   same_free_stream()): it stands, even among junk.
        // - INPUT (the input's end, after two gaps): it stands. After one it is
        //   undecided above: to a caller polling between small pieces, the
        //   bytes so far end at every candidate's end now and then.
        // - SEARCH (no room for more frames): two gaps, as one proves little.
        //   But a Layer III frame too long for two gaps in the search passes
        //   with one if both frames' side information bears it out
        //   (same_free_stream()).
        // - NEW_STREAM (after two gaps, a header of another format or bitrate
        //   that its own next header bears out): it stands.
        // - BROKEN (bytes that start no new stream): junk, or a stream
        //   damaged too soon to tell.
        bool passes = run_end != RunEnd::BROKEN;
        if (run_end == RunEnd::SEARCH) {
            passes = gaps >= 2;
            if (!passes && info.layer == 3) {
                if (len < FREE_SEARCH_BYTES && (!input_ended || frame_end > len)) {
                    return FreeLength::NEED_MORE;  // More of the second frame to come
                }
                passes = same_free_stream(data, data + length, length, info, true);
            }
        }
        if (!passes) {
            passed_over = true;
            continue;
        }
        if (holds_continuing_header(data + length, std::min(len - length, base))) {
            // The second frame holds a header too: several of the stream's
            // frames taken for one, as when the first one's next
            // header is damaged
            passed_over = true;
            continue;
        }
        if (passed_over && gaps < FREE_GAPS && run_end != RunEnd::PROVEN) {
            // A header-like pattern before this one was rejected: a frame's
            // body seldom holds one, so it marks junk, where a few equal
            // spacings in a row turn up by chance. Only a full run of gaps
            // outweighs it. Later candidates are longer, with no more gaps.
            break;
        }
        // A standard header inside the first frame whose own frame ends on a
        // header confirming it is the stream's real next frame: this one is
        // a header-like pattern repeated in every frame of a standard stream
        // (as at a fixed offset of ancillary data). Later candidates hold it
        // too.
        const FreeLength inside = Mp3Decoder::standard_frame_inside(data, length, len, input_ended);
        if (inside == FreeLength::NEED_MORE) {
            return FreeLength::NEED_MORE;
        }
        if (inside == FreeLength::FOUND) {
            break;
        }
        info.frame_length = static_cast<int32_t>(length);
        info.bitrate_kbps = free_format_bitrate(info, base);
        return FreeLength::FOUND;
    }
    return FreeLength::NONE;
}

Mp3Decoder::FreeLength Mp3Decoder::new_stream_follows(const uint8_t* data, size_t pos, size_t len,
                                                      bool input_ended) {
    const uint8_t* header = data + pos;
    Mp3FrameInfo n = Mp3Decoder::parse_mp3_frame_header(header, len - pos);
    // Bytes up to which a check is decided within the search; past it, or
    // past the end of a call with no input, the two gaps before stand
    const auto wait_for = [&](size_t end) {
        return (end > FREE_SEARCH_BYTES || input_ended) ? FreeLength::FOUND : FreeLength::NEED_MORE;
    };
    if (n.frame_length > 0) {
        const size_t end = pos + static_cast<size_t>(n.frame_length) + FRAME_CONFIRM_BYTES;
        if (end > len) {
            return wait_for(end);
        }
        return Mp3Decoder::confirms_frame(data + end - FRAME_CONFIRM_BYTES, n) ? FreeLength::FOUND
                                                                               : FreeLength::NONE;
    }
    // A free-format header of another format: the next header of its own
    // stream within its length range
    const size_t slot = (n.layer == 1) ? LAYER1_SLOT_BYTES : 1;
    const size_t longest = free_frame_ceiling(n);
    for (size_t length = free_frame_floor(n, header); length <= longest; length += slot) {
        const size_t end = pos + length + FRAME_CONFIRM_BYTES;
        if (end > len) {
            return wait_for(end);
        }
        if (continues_free_format(header, header + length)) {
            return FreeLength::FOUND;
        }
    }
    return FreeLength::NONE;
}

Mp3Decoder::FreeLength Mp3Decoder::standard_frame_inside(const uint8_t* data, size_t length,
                                                         size_t len, bool input_ended) {
    for (size_t off = 1; off < length && off + FRAME_CONFIRM_BYTES <= len; off++) {
        if (!is_sync_pair(data[off], data[off + 1])) {
            continue;
        }
        const Mp3FrameInfo n = Mp3Decoder::parse_mp3_frame_header(data + off, len - off);
        if (n.frame_length <= 0) {
            continue;
        }
        const size_t end = off + static_cast<size_t>(n.frame_length) + FRAME_CONFIRM_BYTES;
        if (end <= len) {
            if (Mp3Decoder::confirms_frame(data + end - FRAME_CONFIRM_BYTES, n)) {
                return FreeLength::FOUND;
            }
        } else if (end <= FREE_SEARCH_BYTES && !input_ended) {
            return FreeLength::NEED_MORE;  // Its confirmation is not here yet
        }
    }
    return FreeLength::NONE;
}

size_t Mp3Decoder::find_standard_start(const uint8_t* data, size_t len, bool input_ended,
                                       size_t& end) const {
    for (size_t off = 1; off + FRAME_CONFIRM_BYTES <= len; off++) {
        const uint8_t* p = data + off;
        if (!this->probe_done_ && Mp3Decoder::parse_id3v2_tag_size(p, len - off) > 0) {
            end = off + MP3_ID3V2_HEADER_SIZE;
            return off;
        }
        if (!is_sync_pair(p[0], p[1])) {
            continue;
        }
        const Mp3FrameInfo n = Mp3Decoder::parse_mp3_frame_header(p, len - off);
        if (n.frame_length <= 0) {
            continue;
        }
        const size_t length = static_cast<size_t>(n.frame_length);
        if (!this->needs_confirmation(n)) {
            // A frame of the current stream is taken once it is whole
            end = off + length;
            return (end <= len) ? off : 0;
        }
        end = off + length + FRAME_CONFIRM_BYTES;
        if (end <= len) {
            if (Mp3Decoder::confirms_frame(p + length, n)) {
                return off;
            }
            continue;  // Contradicted by the bytes after it
        }
        // The first header still open: without the free-format one before it,
        // the decoder would now wait for this frame too, or on a call with no
        // input take it, whole, as the only one. The last frame of a stream
        // joined near its end is found so. Free-format audio holds such
        // headers by chance, and a caller polling between small pieces makes
        // the input end anywhere, so the frame must end exactly there with
        // valid side information, before the free-format header has a next one.
        if (input_ended && !this->probe_done_ && end == len + FRAME_CONFIRM_BYTES && n.layer == 3 &&
            length >= layer3_header_bytes(n, p) && read_side_info(p, n).valid &&
            !holds_continuing_header(data, len)) {
            end = len;
            return off;
        }
        return 0;
    }
    return 0;
}

void Mp3Decoder::hold_free_candidate(const uint8_t* input, size_t input_len,
                                     size_t& bytes_consumed) {
    size_t end = 0;
    const size_t start =
        this->free_stream_ ? 0 : this->find_standard_start(input, input_len, false, end);
    if (start > 0) {
        bytes_consumed = start;
        return;
    }
    // Shorter than the search, which fits the buffer
    std::memcpy(this->input_buffer_, input, input_len);
    this->input_buffer_fill_ = input_len;
    bytes_consumed = input_len;
}

Mp3Decoder::FreeLength Mp3Decoder::measure_buffered_free_frame(const uint8_t* input,
                                                               size_t input_len,
                                                               size_t& bytes_consumed,
                                                               Mp3FrameInfo& info) {
    // The bytes held may decide it already: the input that did was reported as
    // taken, and the outcome left for this call
    const bool input_ended = input_len == 0;
    FreeLength found = Mp3Decoder::measure_free_frame(this->input_buffer_, this->input_buffer_fill_,
                                                      input_ended, info);
    if (found != FreeLength::NEED_MORE) {
        return found;
    }

    // Take what the search can use, and give back what the outcome does not
    // need: the caller may wait for more input before it calls again, so bytes
    // held back here would delay the frame they complete.
    const size_t fill_before = this->input_buffer_fill_;
    const size_t taken = std::min(input_len - bytes_consumed, FREE_SEARCH_BYTES - fill_before);
    std::memcpy(this->input_buffer_ + fill_before, input + bytes_consumed, taken);
    this->input_buffer_fill_ += taken;
    bytes_consumed += taken;
    const auto give_back_from = [&](size_t end) {
        const size_t keep = std::min(std::max(end, fill_before), this->input_buffer_fill_);
        bytes_consumed -= this->input_buffer_fill_ - keep;
        this->input_buffer_fill_ = keep;
    };

    if (taken > 0) {
        found = Mp3Decoder::measure_free_frame(this->input_buffer_, this->input_buffer_fill_,
                                               input_ended, info);
    }
    if (found == FreeLength::NONE) {
        give_back_from(fill_before);
    } else if (found == FreeLength::NEED_MORE && !this->free_stream_) {
        size_t end = 0;
        const size_t start = this->find_standard_start(this->input_buffer_,
                                                       this->input_buffer_fill_, input_ended, end);
        if (start > 0) {
            give_back_from(end);
            this->drop_buffered(start);
        }
    }
    return found;
}

bool Mp3Decoder::stream_resumes(const uint8_t* data, size_t len, bool input_ended,
                                const Mp3FrameInfo& info) const {
    return resumes_with_length(data, std::min(len, FREE_SEARCH_BYTES),
                               static_cast<size_t>(this->free_format_.frame_length),
                               (info.layer == 1) ? LAYER1_SLOT_BYTES : 1,
                               input_ended && this->free_trust_ != FreeTrust::DOUBTED);
}

void Mp3Decoder::doubt_free_length() {
    if (FREE_FORMAT_ENABLED && this->free_trust_ == FreeTrust::ASSUMED) {
        this->free_trust_ = FreeTrust::DOUBTED;
    }
}

void Mp3Decoder::accept_free_frame(const Mp3FrameInfo& info) {
    this->free_format_ = info;
    this->free_format_.frame_length = info.frame_length - info.padding;
    this->free_trust_ = FreeTrust::CONFIRMED;
}

size_t Mp3Decoder::parse_id3v2_tag_size(const uint8_t* data, size_t len) {
    // ID3v2 header is 10 bytes:
    //   Bytes 0-2: "ID3" signature
    //   Byte 3:    Major version (e.g., 3 for ID3v2.3, 4 for ID3v2.4)
    //   Byte 4:    Revision
    //   Byte 5:    Flags (bit 4 = footer present)
    //   Bytes 6-9: Size as syncsafe integer (each byte uses bits 0-6 only)
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (len < 10) {
        return 0;
    }

    // Check "ID3" signature
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (data[0] != 0x49 || data[1] != 0x44 || data[2] != 0x33) {
        return 0;
    }

    // Major version and revision must not be 0xFF
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (data[3] == 0xFF || data[4] == 0xFF) {
        return 0;
    }

    // Syncsafe integer: high bit of each size byte must be 0
    // NOLINTNEXTLINE(readability-magic-numbers)
    if ((data[6] | data[7] | data[8] | data[9]) & 0x80) {
        return 0;
    }

    // Decode syncsafe size (4 x 7-bit values)
    // NOLINTNEXTLINE(readability-magic-numbers)
    size_t body_size = (static_cast<size_t>(data[6]) << 21) | (static_cast<size_t>(data[7]) << 14) |
                       (static_cast<size_t>(data[8]) << 7) |
                       static_cast<size_t>(data[9]);  // NOLINT(readability-magic-numbers)

    // Total = 10 (header) + body + optional 10 (footer)
    // NOLINTNEXTLINE(readability-magic-numbers)
    size_t total = 10 + body_size;
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (data[5] & 0x10) {
        total += 10;  // Footer present  // NOLINT(readability-magic-numbers)
    }

    return total;
}

Mp3Decoder::PendingTag Mp3Decoder::classify_fragment(const uint8_t* data, size_t len) const {
    if (is_id3v2_prefix(data, len)) {
        return PendingTag::ID3V2;
    }
    // Trailing-tag magics are only meaningful once the stream is known;
    // before the probe, leading garbage goes through the resync path.
    if (this->probe_done_) {
        if (is_id3v1_prefix(data, len)) {
            return PendingTag::ID3V1;
        }
        if (is_ape_prefix(data, len)) {
            return PendingTag::APE;
        }
    }
    return PendingTag::NONE;
}

bool Mp3Decoder::parse_vbr_header(const uint8_t* frame, size_t frame_len, Mp3Version version,
                                  uint8_t channels, uint16_t& encoder_delay,
                                  uint16_t& encoder_padding, uint32_t& frame_count) {
    encoder_delay = 0;
    encoder_padding = 0;
    frame_count = 0;

    // A valid frame is at least the 4-byte header; guards the protection-bit read
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (frame_len < 4) {
        return false;
    }

    // The Xing/Info magic sits after the frame header (4 bytes) and the side
    // information (size depends on version and channel mode). LAME and
    // ffmpeg's parser both use that offset even when the header's protection
    // bit announces a 2-byte CRC between header and side info (the tag then
    // overlaps the nominal side-info region, which is all padding in a
    // metadata frame), so check the unadjusted offset first and fall back to
    // the CRC-adjusted one for encoders that do shift the tag.
    // NOLINTNEXTLINE(readability-magic-numbers)
    const bool mono = (channels == 1);
    size_t side_info_size = 0;
    if (version == MP3_MPEG1) {
        side_info_size = mono ? 17 : 32;  // NOLINT(readability-magic-numbers)
    } else {
        side_info_size = mono ? 9 : 17;  // NOLINT(readability-magic-numbers)
    }

    // NOLINTNEXTLINE(readability-magic-numbers)
    const size_t crc_size = ((frame[1] & 0x01) == 0) ? 2 : 0;
    // NOLINTNEXTLINE(readability-magic-numbers)
    size_t magic_off = 4 + side_info_size;

    const uint8_t* magic = nullptr;
    for (int attempt = 0; attempt < 2; attempt++) {
        // Need the 4-byte magic plus the 4-byte flags field to classify the frame
        // NOLINTNEXTLINE(readability-magic-numbers)
        if (frame_len < magic_off + 8) {
            return false;
        }
        const uint8_t* m = frame + magic_off;
        if ((m[0] == 'X' && m[1] == 'i' && m[2] == 'n' && m[3] == 'g') ||
            (m[0] == 'I' && m[1] == 'n' && m[2] == 'f' && m[3] == 'o')) {
            magic = m;
            break;
        }
        if (crc_size == 0) {
            return false;
        }
        magic_off += crc_size;  // second attempt: CRC-adjusted offset
    }
    if (!magic) {
        return false;
    }

    // This is a header (non-audio) frame. Walk past the optional Xing fields to
    // reach the LAME extension, which carries the encoder delay/padding.
    // NOLINTNEXTLINE(readability-magic-numbers)
    const uint32_t flags = (static_cast<uint32_t>(magic[4]) << 24) |
                           (static_cast<uint32_t>(magic[5]) << 16) |
                           (static_cast<uint32_t>(magic[6]) << 8) |
                           static_cast<uint32_t>(magic[7]);  // NOLINT(readability-magic-numbers)
    // NOLINTNEXTLINE(readability-magic-numbers)
    size_t pos = magic_off + 8;
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (flags & 0x0001) {
        // Frame count (excludes this header frame). Used to derive the total
        // audio length for end trimming. A truncated field leaves frame_count 0
        // (end trim stays off); pos still advances by the field's fixed 4-byte
        // width so later offsets stay correct.
        // NOLINTNEXTLINE(readability-magic-numbers)
        if (pos + 4 <= frame_len) {
            frame_count =
                (static_cast<uint32_t>(frame[pos]) << 24) |
                (static_cast<uint32_t>(frame[pos + 1]) << 16) |
                (static_cast<uint32_t>(frame[pos + 2]) << 8) |
                static_cast<uint32_t>(frame[pos + 3]);  // NOLINT(readability-magic-numbers)
        }
        pos += 4;  // NOLINT(readability-magic-numbers)
    }
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (flags & 0x0002) {
        pos += 4;  // bytes field  // NOLINT(readability-magic-numbers)
    }
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (flags & 0x0004) {
        pos += 100;  // TOC  // NOLINT(readability-magic-numbers)
    }
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (flags & 0x0008) {
        pos += 4;  // quality indicator  // NOLINT(readability-magic-numbers)
    }

    // LAME-tag extension layout (also written by Lavc and other encoders that
    // do not use the literal "LAME" version magic): a 9-byte encoder version
    // string followed by fixed fields, with the 3-byte encoder delay/padding
    // field at offset 21 (12 bits delay, 12 bits padding). The Xing/Info frame
    // is a dedicated reserved metadata frame, so this region is either the real
    // delay/padding or zero-filled. Read it unconditionally (matching ffmpeg)
    // rather than gating on a "LAME" magic that non-LAME encoders omit. A
    // truncated frame that cannot hold the field leaves delay/padding at 0; the
    // frame is still a header frame and must be skipped.
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (pos + 24 <= frame_len) {
        // NOLINTNEXTLINE(readability-magic-numbers)
        const uint32_t v =
            (static_cast<uint32_t>(frame[pos + 21]) << 16) |
            (static_cast<uint32_t>(frame[pos + 22]) << 8) |
            static_cast<uint32_t>(frame[pos + 23]);  // NOLINT(readability-magic-numbers)
        // NOLINTNEXTLINE(readability-magic-numbers)
        encoder_delay = static_cast<uint16_t>(v >> 12);
        // NOLINTNEXTLINE(readability-magic-numbers)
        encoder_padding = static_cast<uint16_t>(v & 0xFFF);
    }

    return true;
}

bool Mp3Decoder::record_vbr_header_frame(const uint8_t* frame, size_t frame_len) {
    // Xing/Info/LAME tags are a Layer III convention: the tag sits where Layer
    // III side information would. A Layer I or II frame is always audio.
    if (this->layer_ != 3) {
        return false;
    }
    uint16_t enc_delay = 0;
    uint16_t enc_padding = 0;
    uint32_t frame_count = 0;
    if (!Mp3Decoder::parse_vbr_header(frame, frame_len, this->version_, this->output_channels_,
                                      enc_delay, enc_padding, frame_count)) {
        return false;
    }

    // Inherent Layer III decoder delay in samples per channel (528 + 1): the
    // hybrid IMDCT + polyphase filterbank emits this many warm-up samples before
    // the first real audio sample. Drop the encoder's priming samples plus this
    // delay from the start. When no LAME extension was present enc_delay is 0, so
    // we still strip the decoder delay (the only component we can know).
    // NOLINTNEXTLINE(readability-magic-numbers)
    constexpr size_t DECODER_DELAY = 529;
    this->start_skip_remaining_ = static_cast<size_t>(enc_delay) + DECODER_DELAY;

    // End trim: the Xing frame count gives the exact decodable length up front,
    // so we can cap emitted samples without an explicit end-of-stream signal.
    //   total audio = frame_count * samples_per_frame - encoder_delay - padding
    // frame_count excludes this header frame. Needs the count field (flag bit 0);
    // when absent (frame_count == 0) or degenerate, the end is left untrimmed.
    if (frame_count > 0) {
        // NOLINTNEXTLINE(readability-magic-numbers)
        size_t spf = this->get_samples_per_frame();
        size_t decoded = static_cast<size_t>(frame_count) * spf;
        size_t trim = static_cast<size_t>(enc_delay) + static_cast<size_t>(enc_padding);
        if (decoded > trim) {
            this->output_samples_remaining_ = decoded - trim;
            this->end_trim_active_ = true;
        }
    }
    return true;
}

bool Mp3Decoder::detect_format_change(const Mp3FrameInfo& info) {
    // Only a validly parsed header can establish a format; ignore the rest.
    if (info.frame_length <= 0) {
        return false;
    }
    if (same_format(info, this->current_format())) {
        return false;
    }
    // Adopt the new format so the accessors report it; the caller re-reads them
    // after MP3_STREAM_INFO_CHANGED. Bitrate is left to finalize_decode, which
    // tracks the per-frame VBR value.
    this->sample_rate_ = info.sample_rate;
    this->output_channels_ = info.channels;
    this->version_ = info.version;
    this->layer_ = info.layer;
    this->free_stream_ = info.free_format;

    // Discard the prior stream's gapless trim state: it was armed from that
    // stream's Xing/Info header and does not apply here. Left in place, the
    // spent end-trim count would clamp every following frame to zero samples.
    this->start_skip_remaining_ = 0;
    this->output_samples_remaining_ = 0;
    this->end_trim_active_ = false;

    // Re-arm Xing/Info detection. A concatenated stream carries its own header
    // frame; recheck the next frame so that header is recognized and skipped
    // (and its delay/padding trimmed) instead of being decoded as audio. A
    // stream with no such header fails the recheck and decodes normally, like
    // any fresh stream's first frame.
    this->vbr_header_checked_ = false;
    return true;
}

bool Mp3Decoder::needs_confirmation(const Mp3FrameInfo& info) const {
    // A free-format stream's audio holds standard headers by chance: leaving
    // free format is confirmed like a change of format
    if (FREE_FORMAT_ENABLED && this->free_stream_ && !info.free_format) {
        return true;
    }
    // A stream's first header, or one that would change the stream's format
    return !this->probe_done_ || !same_format(info, this->current_format());
}

Mp3FrameInfo Mp3Decoder::current_format() const {
    Mp3FrameInfo info{};
    info.sample_rate = this->sample_rate_;
    info.bitrate_kbps = this->bitrate_;
    info.channels = this->output_channels_;
    info.version = this->version_;
    info.layer = this->layer_;
    return info;
}

bool Mp3Decoder::holds_current_stream_frame() const {
    // Look past the buffer's first byte for a header of the current stream
    // whose whole frame is buffered and is confirmed by what follows it (the
    // next header, a tag, or the end of the buffered bytes)
    const Mp3FrameInfo current = this->current_format();
    for (size_t off = 1; off + FRAME_CONFIRM_BYTES <= this->input_buffer_fill_; off++) {
        const Mp3FrameInfo info =
            this->parse_header(this->input_buffer_ + off, this->input_buffer_fill_ - off);
        if (info.frame_length <= 0 || !same_format(info, current)) {
            continue;
        }
        const size_t end = off + static_cast<size_t>(info.frame_length);
        const bool doubted = info.free_format && this->free_trust_ == FreeTrust::DOUBTED;
        if ((end == this->input_buffer_fill_ && !doubted) ||
            (end + FRAME_CONFIRM_BYTES <= this->input_buffer_fill_ &&
             Mp3Decoder::confirms_frame(this->input_buffer_ + end, info))) {
            return true;
        }
    }
    return false;
}

void Mp3Decoder::classify_leftover() {
    // Bytes left in the buffer after a frame start at a frame boundary: a tag
    // that confirmed a frame's header, or anything a resync inside a longer
    // buffered candidate left behind. A tag starting there is skipped like one
    // found in the input, rather than resynced into (a frame header inside it
    // would be decoded as audio). A whole buffered tag is removed and the
    // bytes after it are classified in turn; the start of one is left to the
    // tag-continuation paths, which take fragments shorter than the header
    // they complete.
    while (this->input_buffer_fill_ > 0) {
        const uint8_t* buf = this->input_buffer_;
        const size_t fill = this->input_buffer_fill_;
        size_t tag_size = 0;
        if (is_id3v2_prefix(buf, fill)) {
            if (fill < MP3_ID3V2_HEADER_SIZE) {
                this->pending_tag_ = PendingTag::ID3V2;
                return;
            }
            tag_size = Mp3Decoder::parse_id3v2_tag_size(buf, fill);
            if (this->probe_done_ && tag_size > MP3_MAX_MIDSTREAM_TAG_SIZE) {
                tag_size = 0;
            }
        } else if (this->probe_done_ && is_id3v1_prefix(buf, fill)) {
            if (fill < MP3_ID3V1_MAGIC_SIZE) {
                this->pending_tag_ = PendingTag::ID3V1;
                return;
            }
            tag_size = MP3_ID3V1_TAG_SIZE;
        } else if (this->probe_done_ && is_ape_prefix(buf, fill)) {
            if (fill < MP3_APE_BLOCK_SIZE) {
                this->pending_tag_ = PendingTag::APE;
                return;
            }
            tag_size = parse_ape_tag_size(buf, fill);
        }
        if (tag_size == 0) {
            return;  // No tag here (or an implausible one): the resync path takes it
        }
        const size_t skip = std::min(fill, tag_size);
        std::memmove(this->input_buffer_, this->input_buffer_ + skip, fill - skip);
        this->input_buffer_fill_ = fill - skip;
        this->tag_skip_remaining_ = tag_size - skip;
    }
}

bool Mp3Decoder::confirms_frame(const uint8_t* next, const Mp3FrameInfo& info) {
    // A tag after a stream's last frame
    if (starts_tag(next)) {
        return true;
    }
    // A header of the same format. A free-format frame may be followed by a
    // header of either kind (a free-format header's length is not in it); a
    // standard frame only by a standard one, as before free format was
    // decoded: random bytes match a free-format pattern as often as a
    // standard header, so accepting either would double the chance that junk
    // confirms junk.
    const Mp3FrameInfo n = Mp3Decoder::parse_mp3_frame_header(next, FRAME_CONFIRM_BYTES);
    if (!same_format(n, info)) {
        return false;
    }
    return n.frame_length > 0 || (n.free_format && info.free_format);
}

void Mp3Decoder::resync_buffer() {
    // Stop where the direct path would: at a header that is valid or still
    // incomplete, and before the probe also at an ID3v2 tag (the probe checks
    // for one at every byte it drops; later resyncs skip to the next sync
    // pair and pass over tags). Positions whose header is invalid are passed
    // over here too, since stopping at each would shift the buffer once per
    // byte of a run like FF FF FF.
    this->doubt_free_length();
    const size_t fill = this->input_buffer_fill_;
    size_t shift = 1;
    for (; shift < fill; shift++) {
        const uint8_t* p = this->input_buffer_ + shift;
        const size_t left = fill - shift;
        if (!this->probe_done_ && is_id3v2_prefix(p, left)) {
            break;
        }
        if (left == 1) {
            if (p[0] == MP3_SYNC_BYTE0) {
                break;  // Could start a sync pair once more input comes
            }
        } else if (is_sync_pair(p[0], p[1])) {
            const Mp3FrameInfo candidate = Mp3Decoder::parse_mp3_frame_header(p, left);
            if (candidate.frame_length >= 0 || candidate.free_format) {
                break;
            }
        }
    }
    this->drop_buffered(shift);
}

void Mp3Decoder::drop_buffered(size_t bytes) {
    const size_t remaining =
        (bytes < this->input_buffer_fill_) ? this->input_buffer_fill_ - bytes : 0;
    if (remaining > 0) {
        std::memmove(this->input_buffer_, this->input_buffer_ + bytes, remaining);
    }
    this->input_buffer_fill_ = remaining;
    // An ID3v2 tag found here is skipped like one in the input, not resynced into
    this->classify_leftover();
}

void Mp3Decoder::setup_decode_ext(tPVMP3DecoderExternal& ext, size_t output_size) {
    std::memset(&ext, 0, sizeof(ext));

    ext.inputBufferUsedLength = 0;
    ext.equalizerType = static_cast<e_equalization>(this->equalizer_);
    // Verify the CRC-16 of protected frames. On a mismatch pvmp3 mutes the
    // frame (silence, full sample count) rather than decoding corrupt side
    // info; unprotected frames (no protection bit) are unaffected, so this is
    // free for the streams almost every encoder produces.
    ext.crcEnabled = 1;

    // Declare the caller's output capacity in int16 samples, capped at the
    // worst-case frame: no frame needs more, and the cap keeps the size_t to
    // int32 conversion in range for an outsized buffer. OpenCore checks it
    // holds one sample for each of the frame's channels right after
    // parsing the header, and returns OUTPUT_BUFFER_TOO_SMALL before running
    // any DSP or consuming the frame. This backstops the size check in
    // decode(). OpenCore writes no PCM itself; emit_pending() writes it with
    // pvmp3_synthesize(), bounded by the same capacity.
    ext.outputFrameSize =
        static_cast<int32>(std::min(output_size, MP3_MIN_OUTPUT_BUFFER_BYTES) / sizeof(int16_t));
}

Mp3Result Mp3Decoder::decode_direct(tPVMP3DecoderExternal& ext, const uint8_t* input,
                                    size_t input_len, size_t& bytes_consumed, bool& frame_decoded) {
    frame_decoded = false;

    Mp3FrameInfo info = this->parse_header(input, input_len);
    int32_t mp3_len = info.frame_length;

    if (mp3_len == 0) {
        // Fewer than 4 bytes available -- can't parse header yet.
        // Buffer what we have and wait for more data. Classify the fragment
        // now: only a prefix of a tag magic may later enter a
        // tag-continuation path (a real frame fragment always starts with
        // 0xFF; anything else is garbage the resync path handles).
        std::memcpy(this->input_buffer_, input, input_len);
        this->input_buffer_fill_ = input_len;
        this->pending_tag_ = this->classify_fragment(input, input_len);
        bytes_consumed = input_len;
        return MP3_NEED_MORE_DATA;
    }

    // The stream's measured free-format length, set aside when the bytes after
    // it start no frame or tag: bytes were lost, or a free-format stream of
    // the same format but another bitrate began. The frame is measured again,
    // and decoded with this length only if no other fits either (trailing
    // bytes after the stream's last frame, say).
    int32_t stale_len = 0;
    if (FREE_FORMAT_ENABLED && info.free_format && mp3_len > 0 &&
        input_len >= static_cast<size_t>(mp3_len) + FRAME_CONFIRM_BYTES) {
        if (!Mp3Decoder::starts_frame_or_tag(input + mp3_len) ||
            holds_several_frames(input, static_cast<size_t>(mp3_len),
                                 (info.layer == 1) ? LAYER1_SLOT_BYTES : 1)) {
            stale_len = mp3_len;
            mp3_len = -1;
            info.frame_length = -1;
        } else {
            this->free_trust_ = FreeTrust::CONFIRMED;
        }
    }

    if (FREE_FORMAT_ENABLED && info.free_format && mp3_len < 0) {
        // A free-format header whose length is not known yet: find the header
        // after its frame, which confirms it too (see run_probe()). If the
        // input does not reach that far, buffer it all (it is shorter than
        // the search, which fits the buffer): decode_buffered() takes the
        // rest. Not found within the longest frame, it is junk, resynced
        // below.
        const FreeLength found = Mp3Decoder::measure_free_frame(input, input_len, false, info);
        // Only damaged, if the stream goes on at the known length: no wait then
        const bool damaged = found != FreeLength::FOUND && stale_len > 0 &&
                             this->stream_resumes(input, input_len, false, info);
        if (found == FreeLength::NEED_MORE && !damaged) {
            this->hold_free_candidate(input, input_len, bytes_consumed);
            this->expected_frame_length_ = 0;
            this->expected_frame_info_ = Mp3FrameInfo{};
            return MP3_NEED_MORE_DATA;
        }
        if (found == FreeLength::FOUND) {
            mp3_len = info.frame_length;
            this->accept_free_frame(info);
        } else if (stale_len > 0) {
            mp3_len = stale_len;
            info.frame_length = stale_len;
        }
    }

    if (FREE_FORMAT_ENABLED && mp3_len > 0 && info.free_format && stale_len == 0 &&
        input_len < static_cast<size_t>(mp3_len) + FRAME_CONFIRM_BYTES &&
        !this->needs_confirmation(info)) {
        // A free-format frame with the stream's length but not the 4 bytes
        // after it, which would show the length stale: buffer it all, as for
        // a confirmation below. decode_buffered() takes the rest and checks.
        std::memcpy(this->input_buffer_, input, input_len);
        this->input_buffer_fill_ = input_len;
        this->expected_frame_length_ = static_cast<size_t>(mp3_len);
        this->expected_frame_info_ = info;
        bytes_consumed = input_len;
        return MP3_NEED_MORE_DATA;
    }

    if (mp3_len > 0 && this->needs_confirmation(info)) {
        // A header that would change the stream's format must be confirmed by
        // the header after its frame. If the input does not reach that far,
        // buffer it all (frame + 4 <= MP3_INPUT_BUFFER_SIZE): decode_buffered()
        // takes the rest and confirms. A header the next bytes contradict is
        // junk, resynced below like any invalid header.
        const size_t need = static_cast<size_t>(mp3_len) + FRAME_CONFIRM_BYTES;
        if (input_len < need) {
            std::memcpy(this->input_buffer_, input, input_len);
            this->input_buffer_fill_ = input_len;
            this->expected_frame_length_ = static_cast<size_t>(mp3_len);
            this->expected_frame_info_ = info;
            bytes_consumed = input_len;
            return MP3_NEED_MORE_DATA;
        }
        if (!Mp3Decoder::confirms_frame(input + mp3_len, info)) {
            mp3_len = -1;
        }
    }

    if (mp3_len > 0) {
        size_t frame_size = static_cast<size_t>(mp3_len);

        if (input_len >= frame_size) {
            // The first frame may be a Xing/Info gapless header (silent payload,
            // not audio). Detect it once, record the trim metadata, and skip it
            // without decoding. Feeding it to pvmp3 is unnecessary and would
            // emit a frame of silence. The filterbank stays cold either way, so
            // the first real frame still carries the standard decoder delay that
            // the start trim removes.
            if (!this->vbr_header_checked_) {
                this->vbr_header_checked_ = true;
                if (this->record_vbr_header_frame(input, frame_size)) {
                    bytes_consumed = frame_size;
                    return MP3_OK;  // frame_decoded stays false -> no PCM emitted
                }
            }

            // A mid-stream change in sample rate, channel count, or version
            // invalidates the pipeline the caller configured at the probe. Report
            // it before decoding so the caller reconfigures (and resizes the
            // output buffer if needed) and re-calls; consume nothing so this same
            // frame is decoded on the next call.
            if (this->detect_format_change(info)) {
                bytes_consumed = 0;
                return MP3_STREAM_INFO_CHANGED;
            }

            // Complete frame available -- zero-copy decode.
            // Bound OpenCore's reads to exactly this frame, preventing
            // it from reading past the frame into unrelated data.
            // const_cast is safe: OpenCore only reads from pInputBuffer
            ext.pInputBuffer = const_cast<uint8*>(input);
            ext.inputBufferCurrentLength = static_cast<int32>(frame_size);
            ext.inputBufferMaxLength = static_cast<int32>(frame_size);
            ext.freeFormatFrameLength = static_cast<int32>(frame_size);
            this->free_stream_ = info.free_format;

            ERROR_CODE status = pvmp3_framedecoder(&ext, this->decoder_memory_);

            if (status == NO_DECODING_ERROR) {
                bytes_consumed = static_cast<size_t>(ext.inputBufferUsedLength);
                frame_decoded = true;
                return MP3_OK;
            }
            if (status == NO_ENOUGH_MAIN_DATA_ERROR) {
                // The buffer is bounded to exactly frame_size, so more input
                // can't help: the frame is genuinely short on main data (e.g. a
                // bit-reservoir reference the bounded slice can't reach). Skip
                // the frame and resync.
                bytes_consumed = frame_size;
                return MP3_DECODE_ERROR;
            }
            if (status == OUTPUT_BUFFER_TOO_SMALL) {
                // The buffer is too small for this frame; OpenCore's outputFrameSize
                // bound caught it before any write. Consume nothing so the frame
                // stays in the caller's input for a retry with a larger buffer
                // (MP3_MIN_OUTPUT_BUFFER_BYTES always fits).
                bytes_consumed = 0;
                return MP3_OUTPUT_BUFFER_TOO_SMALL;
            }
            // Genuine decode error -- skip the entire bad frame so the caller
            // advances to the next potential MP3 header
            bytes_consumed = frame_size;
            return MP3_DECODE_ERROR;
        }
        // Incomplete frame -- copy available data to internal buffer
        std::memcpy(this->input_buffer_, input, input_len);
        this->input_buffer_fill_ = input_len;
        this->expected_frame_length_ = frame_size;
        this->expected_frame_info_ = info;
        bytes_consumed = input_len;
        return MP3_NEED_MORE_DATA;
    }

    // mp3_len == -1: no valid MP3 sync at position 0.
    //
    // We deliberately do NOT hand the raw slice to pvmp3 for sync scanning
    // here. pvmp3's sync-scan path (pvmp3_header_sync / fillMainDataBuf) does
    // not bound-check the caller's buffer against the position of the found
    // sync, so a sync discovered near the tail of a short buffer causes
    // reads past the end. Instead, do a lightweight
    // byte-level scan for a candidate sync pair and let the next decode()
    // call re-probe at that position through the validated happy path.
    this->doubt_free_length();
    size_t skip = 1;  // offset 0 already failed; guarantee forward progress
    while (skip + 1 < input_len && !is_sync_pair(input[skip], input[skip + 1])) {
        skip++;
    }
    // If no candidate was found in input[1..input_len-2], consume everything
    // except a possible trailing 0xFF that could be the first half of a sync
    // straddling the chunk boundary.
    if (skip + 1 >= input_len) {
        // NOLINTNEXTLINE(readability-magic-numbers)
        if (input_len >= 2 && input[input_len - 1] == MP3_SYNC_BYTE0) {
            skip = input_len - 1;
        } else {
            skip = (input_len > 0) ? input_len : 1;
        }
    }
    bytes_consumed = skip;
    return MP3_NEED_MORE_DATA;
}

Mp3Result Mp3Decoder::decode_buffered(tPVMP3DecoderExternal& ext, const uint8_t* input,
                                      size_t input_len, size_t& bytes_consumed,
                                      bool& frame_decoded) {
    frame_decoded = false;

    // A free-format frame of the stream, held with the stream's measured
    // length while the bytes after it arrive: decide again below, with what
    // has arrived since (see free_length_stale())
    if (FREE_FORMAT_ENABLED && this->expected_frame_length_ > 0 &&
        this->expected_frame_info_.free_format &&
        !this->needs_confirmation(this->expected_frame_info_)) {
        this->expected_frame_length_ = 0;
    }

    // Try to determine frame length if we don't know it yet
    if (this->expected_frame_length_ == 0) {
        Mp3FrameInfo info = this->parse_header(this->input_buffer_, this->input_buffer_fill_);
        int32_t mp3_len = info.frame_length;

        // The stream's measured free-format length: take the 4 bytes after
        // the frame too, and set the length aside if what is buffered shows
        // it stale (see decode_direct())
        int32_t stale_len = 0;
        if (FREE_FORMAT_ENABLED && info.free_format && mp3_len > 0) {
            const size_t length = static_cast<size_t>(mp3_len);
            const size_t target = length + FRAME_CONFIRM_BYTES;
            if (this->input_buffer_fill_ < target && input_len > bytes_consumed) {
                const size_t to_copy =
                    std::min(target - this->input_buffer_fill_, input_len - bytes_consumed);
                std::memcpy(this->input_buffer_ + this->input_buffer_fill_, input + bytes_consumed,
                            to_copy);
                this->input_buffer_fill_ += to_copy;
                bytes_consumed += to_copy;
            }
            if (this->input_buffer_fill_ < target &&
                (input_len > 0 || this->input_buffer_fill_ < length ||
                 this->free_trust_ == FreeTrust::DOUBTED)) {
                // All of the input was taken: decide on a later call. (Not on
                // one with no input, either, when the last frame decoded that
                // way turned out to end on no header.)
                this->expected_frame_length_ = length;
                this->expected_frame_info_ = info;
                return MP3_NEED_MORE_DATA;
            }
            if (this->free_length_stale(length, input_len == 0)) {
                stale_len = mp3_len;
                mp3_len = -1;
                info.frame_length = -1;
            } else {
                this->free_trust_ =
                    (this->input_buffer_fill_ < target) ? FreeTrust::ASSUMED : FreeTrust::CONFIRMED;
            }
        }

        if (FREE_FORMAT_ENABLED && info.free_format && mp3_len < 0) {
            // A free-format header whose length is not known yet: find the
            // header after its frame (see decode_direct()), taking input up to
            // the search's end
            const FreeLength found =
                this->measure_buffered_free_frame(input, input_len, bytes_consumed, info);
            const bool damaged = found != FreeLength::FOUND && stale_len > 0 &&
                                 this->stream_resumes(this->input_buffer_, this->input_buffer_fill_,
                                                      input_len == 0, info);
            if (found == FreeLength::NEED_MORE && !damaged) {
                if (input_len > 0) {
                    return MP3_NEED_MORE_DATA;
                }
                // A call with no input, before the next header, decides
                // nothing: the caller may just have no new bytes yet. So a
                // frame with a stale length is not decoded with it here; at
                // the true end of the input, followed by trailing bytes that
                // are no tag, it is lost. As for an unconfirmed format change
                // (further below), junk right before the end of the input
                // must not swallow the stream's last frames.
                if (this->holds_current_stream_frame()) {
                    this->resync_buffer();
                    return MP3_NEED_MORE_DATA;
                }
                return MP3_OK;
            }
            if (found == FreeLength::FOUND) {
                mp3_len = info.frame_length;
                this->accept_free_frame(info);
            } else if (stale_len > 0) {
                mp3_len = stale_len;
                info.frame_length = stale_len;
            }
        }

        if (mp3_len > 0) {
            this->expected_frame_length_ = static_cast<size_t>(mp3_len);
            this->expected_frame_info_ = info;
        } else if (mp3_len == 0) {
            // Still not enough header bytes -- copy a small amount and return
            size_t space_available = MP3_INPUT_BUFFER_SIZE - this->input_buffer_fill_;
            size_t to_copy = std::min(
                input_len,
                std::min(space_available, static_cast<size_t>(4) - this->input_buffer_fill_));
            if (to_copy > 0) {
                std::memcpy(this->input_buffer_ + this->input_buffer_fill_, input, to_copy);
                this->input_buffer_fill_ += to_copy;
                bytes_consumed = to_copy;
            }
            return MP3_NEED_MORE_DATA;
        } else {
            // mp3_len == -1: the byte at input_buffer_[0] looked like a sync
            // word but the rest of the header was invalid. Do NOT hand
            // unvalidated bytes to pvmp3 -- its internal parser has
            // out-of-bounds read paths when given adversarial data (the
            // internal buffer is MP3_INPUT_BUFFER_SIZE bytes but pvmp3
            // treats pBuffer as a BUFSIZE-byte circular buffer, so reads
            // past our allocation slip past pvmp3's own bounds checks).
            // Scan forward in the already-buffered bytes for the next sync
            // candidate and shift it to the start.
            this->resync_buffer();
            return MP3_NEED_MORE_DATA;
        }
    }

    // By construction above, expected_frame_length_ is now > 0 (the invalid-
    // header path already returned via MP3_NEED_MORE_DATA after shifting).
    // A header that needs confirmation (see needs_confirmation()) also takes
    // the 4 bytes after its frame. After the probe, that is a header that
    // changes the stream's format.
    const bool confirm = this->needs_confirmation(this->expected_frame_info_);
    const size_t target = this->expected_frame_length_ + (confirm ? FRAME_CONFIRM_BYTES : 0);
    if (this->input_buffer_fill_ < target) {
        // We know the frame size -- copy only what's needed
        size_t needed = target - this->input_buffer_fill_;
        size_t space_available = MP3_INPUT_BUFFER_SIZE - this->input_buffer_fill_;
        size_t to_copy = std::min({needed, input_len, space_available});
        if (to_copy > 0) {
            std::memcpy(this->input_buffer_ + this->input_buffer_fill_, input, to_copy);
            this->input_buffer_fill_ += to_copy;
            bytes_consumed = to_copy;
        }

        if (this->input_buffer_fill_ < target) {
            if (!confirm || input_len > 0) {
                // Still incomplete -- wait for more data
                return MP3_NEED_MORE_DATA;
            }
            // A format change that a call with no input finds unconfirmed. A
            // format change is never taken unconfirmed, and junk right before
            // the end of the input must not swallow the stream's last frames:
            // when the bytes behind it hold a whole frame of the current
            // stream, resync onto them.
            if (this->holds_current_stream_frame()) {
                this->expected_frame_length_ = 0;
                this->resync_buffer();
                return MP3_NEED_MORE_DATA;
            }
            // Otherwise keep the bytes: the call may just be a caller with no
            // new bytes yet, and the change can still be confirmed. Report what
            // an empty call with nothing buffered reports, so trailing junk
            // that looks like a format change ends a stream cleanly.
            return MP3_OK;
        }
    }
    if (confirm && this->input_buffer_fill_ >= target &&
        !Mp3Decoder::confirms_frame(this->input_buffer_ + this->expected_frame_length_,
                                    this->expected_frame_info_)) {
        // Contradicted by the next bytes: junk, not a frame
        this->expected_frame_length_ = 0;
        this->resync_buffer();
        return MP3_NEED_MORE_DATA;
    }

    // First complete frame may be a Xing/Info gapless header: detect, record
    // the trim metadata, and skip it without decoding (mirrors decode_direct).
    if (!this->vbr_header_checked_) {
        this->vbr_header_checked_ = true;
        if (this->record_vbr_header_frame(this->input_buffer_, this->expected_frame_length_)) {
            // Compact the internal buffer past the skipped header frame.
            size_t used = this->expected_frame_length_;
            size_t remaining = this->input_buffer_fill_ - used;
            if (remaining > 0) {
                memmove(this->input_buffer_, this->input_buffer_ + used, remaining);
            }
            this->input_buffer_fill_ = remaining;
            this->expected_frame_length_ = 0;
            this->classify_leftover();
            // bytes_consumed already reflects the bytes taken from `input` this
            // call; frame_decoded stays false so no PCM is emitted.
            return MP3_OK;
        }
    }

    // Report a mid-stream format change before decoding (mirrors decode_direct).
    // Keep the buffered frame and expected_frame_length_ intact so the re-call
    // decodes it; bytes_consumed already reflects the input pulled this call.
    // expected_frame_info_ was cached when expected_frame_length_ was
    // established from these same buffered header bytes.
    if (this->detect_format_change(this->expected_frame_info_)) {
        return MP3_STREAM_INFO_CHANGED;
    }

    // Bound OpenCore to the frame, as decode_direct() does: bytes buffered after
    // it (the 4 that confirmed its header) must not change how it decodes.
    ext.pInputBuffer = this->input_buffer_;
    ext.inputBufferCurrentLength = static_cast<int32>(this->expected_frame_length_);
    ext.inputBufferMaxLength = static_cast<int32>(MP3_INPUT_BUFFER_SIZE);
    ext.freeFormatFrameLength = static_cast<int32>(this->expected_frame_length_);
    this->free_stream_ = this->expected_frame_info_.free_format;

    ERROR_CODE status = pvmp3_framedecoder(&ext, this->decoder_memory_);

    if (status == NO_DECODING_ERROR) {
        this->expected_frame_length_ = 0;

        // Compact the internal buffer past consumed bytes
        if (ext.inputBufferUsedLength > 0 &&
            ext.inputBufferUsedLength <= static_cast<int32>(this->input_buffer_fill_)) {
            size_t used = static_cast<size_t>(ext.inputBufferUsedLength);
            size_t remaining = this->input_buffer_fill_ - used;
            if (remaining > 0) {
                memmove(this->input_buffer_, this->input_buffer_ + used, remaining);
            }
            this->input_buffer_fill_ = remaining;
            this->classify_leftover();
        }

        frame_decoded = true;
        return MP3_OK;
    }
    if (status == OUTPUT_BUFFER_TOO_SMALL) {
        // The buffer is too small for this frame; OpenCore wrote nothing. Keep the
        // buffered frame and expected_frame_length_ (do not flush like a decode
        // error) so a retry with a larger buffer decodes it. bytes_consumed already
        // covers the input pulled this call; those bytes are safe in the buffer.
        return MP3_OUTPUT_BUFFER_TOO_SMALL;
    }
    // Any other non-success status is terminal here. The full frame is already
    // buffered (see decode_direct for why more input can't help), so drop it
    // and skip like any decode error. Returning MP3_NEED_MORE_DATA instead
    // would re-decode the same bytes forever, since no new input is consumed.
    // Bytes buffered past the frame (the 4 that confirmed its header)
    // are the next frame's start, and are kept.
    const size_t used = std::min(this->expected_frame_length_, this->input_buffer_fill_);
    const size_t remaining = this->input_buffer_fill_ - used;
    if (remaining > 0) {
        std::memmove(this->input_buffer_, this->input_buffer_ + used, remaining);
    }
    this->input_buffer_fill_ = remaining;
    this->expected_frame_length_ = 0;
    this->classify_leftover();
    return MP3_DECODE_ERROR;
}

void Mp3Decoder::finalize_decode(const tPVMP3DecoderExternal& ext) {
    uint8_t num_channels = static_cast<uint8_t>(ext.num_channels);

    // Update stream properties
    if (ext.samplingRate > 0) {
        this->sample_rate_ = static_cast<uint32_t>(ext.samplingRate);
    }

    if (num_channels > 0) {
        this->output_channels_ = num_channels;
    }

    if (ext.bitRate > 0) {
        this->bitrate_ = static_cast<uint32_t>(ext.bitRate);
    }

    this->version_ = static_cast<Mp3Version>(ext.version);

    // OpenCore left the frame's PCM pending (outputFrameSize int16 samples,
    // all channels): 18 synthesis time steps per Layer III granule (two per
    // Layer II frame, 12 steps per Layer I frame). emit_pending() writes it
    // out.
    this->pending_steps_ = static_cast<uint8_t>(static_cast<size_t>(ext.outputFrameSize) /
                                                (SYNTHESIS_STEP_FRAMES * this->output_channels_));
}

size_t Mp3Decoder::emit_pending(int16_t* output, size_t capacity) {
    const size_t channels = this->output_channels_;

    // The rest of a time step split by an earlier call goes out first
    size_t written = this->take_staged(output, capacity);

    while (this->pending_steps_ > 0) {
        const size_t room = capacity - written;  // Frames left in the output
        int16_t* dest = output + (written * channels);

        // Steps that fall wholly inside a gapless trim: the whole steps of the
        // start trim, or every step once the end trim is spent (the rest of
        // the stream is padding). Each must still be synthesized, since it
        // feeds the filterbank history of the steps after it, then is dropped.
        // They are synthesized over the unused part of the output, or into the
        // step buffer when less than a step is left there. The step buffer may
        // still hold kept frames of a split step; those go out first, and the
        // next call drops the rest.
        size_t drop = 0;
        if (this->start_skip_remaining_ >= SYNTHESIS_STEP_FRAMES) {
            drop = this->start_skip_remaining_ / SYNTHESIS_STEP_FRAMES;
        } else if (this->end_trim_active_ && this->output_samples_remaining_ == 0) {
            drop = this->pending_steps_;
        }
        if (drop > 0) {
            drop = std::min<size_t>(drop, this->pending_steps_);
            if (room >= SYNTHESIS_STEP_FRAMES) {
                drop = std::min(drop, room / SYNTHESIS_STEP_FRAMES);
                this->synthesize(dest, drop);
            } else if (this->staged_frames() == 0) {
                drop = 1;
                this->synthesize(pvmp3_stepBuffer(this->decoder_memory_), drop);
            } else {
                break;
            }
            if (this->start_skip_remaining_ >= SYNTHESIS_STEP_FRAMES) {
                this->start_skip_remaining_ -= drop * SYNTHESIS_STEP_FRAMES;
            }
            continue;
        }

        if (room == 0) {
            break;  // Output full; the rest stays pending
        }

        // Less than a step of room: synthesize the next step into the step
        // buffer and copy out what fits. The rest of the step goes out first
        // on the next call.
        if (room < SYNTHESIS_STEP_FRAMES) {
            int16_t* step = pvmp3_stepBuffer(this->decoder_memory_);
            this->synthesize(step, 1);
            this->staged_begin_ = 0;
            this->staged_end_ =
                static_cast<uint8_t>(this->keep_frames(step, SYNTHESIS_STEP_FRAMES));
            written += this->take_staged(dest, room);
            continue;
        }

        // Whole steps straight into the output
        const size_t steps = std::min<size_t>(this->pending_steps_, room / SYNTHESIS_STEP_FRAMES);
        this->synthesize(dest, steps);
        written += this->keep_frames(dest, steps * SYNTHESIS_STEP_FRAMES);
    }

    return written;
}

size_t Mp3Decoder::keep_frames(int16_t* pcm, size_t frames) {
    const size_t channels = this->output_channels_;

    // The last part of the start trim, less than one step: shift the kept part
    // of the step down over it
    if (this->start_skip_remaining_ > 0) {
        const size_t skip = this->start_skip_remaining_;
        frames -= skip;
        std::memmove(pcm, pcm + (skip * channels), frames * channels * sizeof(int16_t));
        this->start_skip_remaining_ = 0;
    }

    // Gapless end trim: cap the total output at the length derived from the
    // Xing frame count, dropping the trailing encoder padding. Active only
    // when the frame count armed it.
    if (this->end_trim_active_) {
        frames = std::min(frames, this->output_samples_remaining_);
        this->output_samples_remaining_ -= frames;
    }

    return frames;
}

size_t Mp3Decoder::take_staged(int16_t* output, size_t room) {
    const size_t channels = this->output_channels_;
    const size_t frames = std::min<size_t>(this->staged_frames(), room);
    if (frames > 0) {
        const int16_t* step = pvmp3_stepBuffer(this->decoder_memory_);
        std::memcpy(output, step + (this->staged_begin_ * channels),
                    frames * channels * sizeof(int16_t));
        this->staged_begin_ = static_cast<uint8_t>(this->staged_begin_ + frames);
    }
    return frames;
}

void Mp3Decoder::synthesize(int16_t* output, size_t steps) {
    // steps <= pending_steps_ (at most 36), so pvmp3_synthesize writes all of them
    pvmp3_synthesize(this->decoder_memory_, output, static_cast<int32>(steps));
    this->pending_steps_ = static_cast<uint8_t>(this->pending_steps_ - steps);
}

}  // namespace micro_mp3
