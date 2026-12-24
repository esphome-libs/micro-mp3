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

#include "frame_header.h"

#include "metadata_tags.h"

#include <cstring>

namespace micro_mp3 {

namespace {

// Frame length is samples_per_frame / 8 bytes per (bits per second / Hz). A
// Layer I frame counts in 4-byte slots: 384 / 8 / 4 = 12 slots per (bps / Hz).
constexpr uint32_t LAYER1_SLOTS_PER_BPS_HZ = 12;
constexpr uint32_t BYTES_PER_BPS_HZ_FULL = 144;  // 1152 samples
constexpr uint32_t BYTES_PER_BPS_HZ_HALF = 72;   // 576 samples
constexpr uint32_t BPS_PER_KBPS = 1000;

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

}  // namespace

// ============================================================================
// Header parsing
// ============================================================================

Mp3FrameInfo parse_mp3_frame_header(const uint8_t* data, size_t len) {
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

// ============================================================================
// Frame lengths
// ============================================================================

const uint16_t* bitrate_table(uint8_t layer, Mp3Version version) {
    if (version == MP3_MPEG1) {
        return (layer == 1) ? K_BITRATES_MPEG1_L1
                            : ((layer == 2) ? K_BITRATES_MPEG1_L2 : K_BITRATES_MPEG1_L3);
    }
    return (layer == 1) ? K_BITRATES_MPEG2_L1 : K_BITRATES_MPEG2;
}

size_t frame_bytes_unpadded(const Mp3FrameInfo& info, uint32_t bitrate_kbps) {
    const uint32_t bps = bitrate_kbps * BPS_PER_KBPS;
    if (info.layer == 1) {
        return static_cast<size_t>((LAYER1_SLOTS_PER_BPS_HZ * bps) / info.sample_rate) *
               LAYER1_SLOT_BYTES;
    }
    return static_cast<size_t>((frame_bytes_per_bps_hz(info) * bps) / info.sample_rate);
}

uint32_t free_format_bitrate(const Mp3FrameInfo& info, size_t bytes) {
    const uint32_t den = frame_bytes_per_bps_hz(info) * BPS_PER_KBPS;
    return static_cast<uint32_t>((bytes * info.sample_rate + (den / 2)) / den);
}

// ============================================================================
// Bytes after a frame
// ============================================================================

bool confirms_frame(const uint8_t* next, const Mp3FrameInfo& info) {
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
    const Mp3FrameInfo n = parse_mp3_frame_header(next, FRAME_CONFIRM_BYTES);
    if (!same_format(n, info)) {
        return false;
    }
    return n.frame_length > 0 || (n.free_format && info.free_format);
}

bool starts_frame_or_tag(const uint8_t* next) {
    if (starts_tag(next)) {
        return true;
    }
    const Mp3FrameInfo n = parse_mp3_frame_header(next, FRAME_CONFIRM_BYTES);
    return n.frame_length > 0 || n.free_format;
}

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

}  // namespace micro_mp3
