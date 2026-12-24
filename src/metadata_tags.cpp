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

#include "metadata_tags.h"

namespace micro_mp3 {

bool starts_tag(const uint8_t* next) {
    return (next[0] == 'T' && next[1] == 'A' && next[2] == 'G') ||
           (next[0] == 'I' && next[1] == 'D' && next[2] == '3') ||
           (next[0] == 'A' && next[1] == 'P' && next[2] == 'E' && next[3] == 'T');
}

size_t parse_id3v2_tag_size(const uint8_t* data, size_t len) {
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

}  // namespace micro_mp3
