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

/// @file metadata_tags.h
/// @brief ID3v1, ID3v2 and APE tag detection
///
/// Tags may come before a stream, after it or between chained streams. These
/// functions recognize and size them; skipping them is up to Mp3Decoder.

#pragma once

#include <cstddef>
#include <cstdint>

namespace micro_mp3 {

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

/// @brief Whether 4 bytes start an ID3v1, ID3v2 or APE tag
///
/// Such a tag may follow a stream's last frame.
///
/// @param next The 4 bytes
/// @return true if a tag starts there
bool starts_tag(const uint8_t* next);

/// @brief Parse the total size of an ID3v2 tag
///
/// Detects the "ID3" signature and decodes the syncsafe size field.
/// Accounts for the 10-byte header and optional 10-byte footer.
///
/// @param data Pointer to potential ID3v2 header
/// @param len Number of bytes available at data
/// @return Total tag size in bytes (header + body + optional footer),
///         or 0 if not a valid ID3v2 header (requires at least 10 bytes)
size_t parse_id3v2_tag_size(const uint8_t* data, size_t len);

/// @brief Parse the size of an APE tag from a header or footer block
///
/// The declared tag size covers the items and footer but not the header, so a
/// header block (flags bit 29) skips 32 + size. A footer block encountered while
/// reading forward means the items already went by (headerless APEv1), so only
/// the 32 footer bytes remain to skip.
///
/// @param data Pointer to a potential 32-byte APE block, starting at its magic
/// @param len Number of bytes available at data
/// @return Bytes to skip from data on, or 0 if the block is not a plausible APE
///         tag
size_t parse_ape_tag_size(const uint8_t* data, size_t len);

}  // namespace micro_mp3
