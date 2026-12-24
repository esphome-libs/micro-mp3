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

namespace {

// Largest tag accepted mid-stream (after the first frame was probed).
// Leading ID3v2 tags keep the full 256 MB the syncsafe size field can
// express, but a mid-stream magic match can also be desynced garbage whose
// fabricated size would silently swallow real audio, so bound the damage.
// Genuine mid-stream tags come from stream stitching and are small; even
// album art fits easily.
constexpr size_t MAX_MIDSTREAM_TAG_SIZE = static_cast<size_t>(16) * 1024 * 1024;

// ID3v2: 10-byte header starting with "ID3".
constexpr size_t ID3V2_HEADER_SIZE = 10;

// ID3v1: fixed 128-byte trailer starting with "TAG".
constexpr size_t ID3V1_TAG_SIZE = 128;
constexpr size_t ID3V1_MAGIC_SIZE = 3;

// APEv1/v2: 32-byte header/footer starting with "APETAGEX".
constexpr size_t APE_BLOCK_SIZE = 32;
constexpr size_t APE_MAGIC_SIZE = 8;
constexpr uint8_t APE_MAGIC[APE_MAGIC_SIZE] = {'A', 'P', 'E', 'T', 'A', 'G', 'E', 'X'};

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
    for (size_t i = 0; i < len && i < APE_MAGIC_SIZE; i++) {
        if (data[i] != APE_MAGIC[i]) {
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
    if (len < APE_BLOCK_SIZE || !is_ape_prefix(data, APE_MAGIC_SIZE)) {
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
    if (size < APE_BLOCK_SIZE || size > MAX_MIDSTREAM_TAG_SIZE) {
        return 0;
    }
    const bool is_header = (flags & 0x20000000U) != 0;
    // NOLINTEND(readability-magic-numbers)
    return is_header ? APE_BLOCK_SIZE + size : APE_BLOCK_SIZE;
}

}  // namespace

TagType tag_prefix(const uint8_t* data, size_t len, bool probed) {
    if (is_id3v2_prefix(data, len)) {
        return TagType::ID3V2;
    }
    if (probed && is_id3v1_prefix(data, len)) {
        return TagType::ID3V1;
    }
    if (probed && is_ape_prefix(data, len)) {
        return TagType::APE;
    }
    return TagType::NONE;
}

size_t tag_header_size(TagType tag) {
    switch (tag) {
        case TagType::ID3V2:
            return ID3V2_HEADER_SIZE;
        case TagType::ID3V1:
            return ID3V1_MAGIC_SIZE;
        case TagType::APE:
            return APE_BLOCK_SIZE;
        case TagType::NONE:
            break;
    }
    return 0;
}

size_t parse_tag_size(TagType tag, const uint8_t* data, size_t len, bool probed) {
    switch (tag) {
        case TagType::ID3V2: {
            const size_t size = parse_id3v2_tag_size(data, len);
            return (probed && size > MAX_MIDSTREAM_TAG_SIZE) ? 0 : size;
        }
        case TagType::ID3V1:
            // A frame can never start with 'T', so at worst a desynced stream
            // loses 128 garbage bytes here before resyncing
            return (len >= ID3V1_MAGIC_SIZE && is_id3v1_prefix(data, len)) ? ID3V1_TAG_SIZE : 0;
        case TagType::APE:
            return parse_ape_tag_size(data, len);
        case TagType::NONE:
            break;
    }
    return 0;
}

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

}  // namespace micro_mp3
