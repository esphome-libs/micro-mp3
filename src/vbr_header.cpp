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

#include "vbr_header.h"

namespace micro_mp3 {

// VBRI header: at a fixed offset, whatever the MPEG version and channel count.
// The magic, version, delay and quality (2 bytes each) and the stream's byte
// count come before the frame count.
static constexpr size_t VBRI_OFFSET = 4 + 32;
static constexpr size_t VBRI_FRAME_COUNT_OFFSET = VBRI_OFFSET + 14;

static uint32_t read_be32(const uint8_t* p) {
    // NOLINTNEXTLINE(readability-magic-numbers)
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

static bool parse_vbri_header(const uint8_t* frame, size_t frame_len, uint32_t& frame_count) {
    if (frame_len < VBRI_FRAME_COUNT_OFFSET + 4) {
        return false;
    }
    const uint8_t* m = frame + VBRI_OFFSET;
    if (m[0] != 'V' || m[1] != 'B' || m[2] != 'R' || m[3] != 'I') {
        return false;
    }
    // Unlike the Xing count, this one includes the header frame
    const uint32_t count = read_be32(frame + VBRI_FRAME_COUNT_OFFSET);
    frame_count = (count > 0) ? count - 1 : 0;
    return true;
}

bool parse_vbr_header(const uint8_t* frame, size_t frame_len, Mp3Version version, uint8_t channels,
                      uint16_t& encoder_delay, uint16_t& encoder_padding, uint32_t& frame_count) {
    encoder_delay = 0;
    encoder_padding = 0;
    frame_count = 0;

    // A valid frame is at least the 4-byte header; guards the protection-bit read
    // NOLINTNEXTLINE(readability-magic-numbers)
    if (frame_len < 4) {
        return false;
    }

    if (parse_vbri_header(frame, frame_len, frame_count)) {
        return true;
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
    const uint32_t flags = read_be32(magic + 4);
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
            frame_count = read_be32(frame + pos);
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

}  // namespace micro_mp3
