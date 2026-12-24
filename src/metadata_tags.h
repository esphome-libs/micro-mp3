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

/// Kind of metadata tag
enum class TagType : uint8_t {
    NONE = 0,  ///< No tag
    ID3V2,     ///< "ID3": before a stream, or between chained ones
    ID3V1,     ///< "TAG": 128 bytes at the end of a stream
    APE,       ///< "APETAGEX": usually at the end of a stream
};

/// @brief Find the kind of tag that bytes could be the start of
///
/// Compares as much of each magic as there are bytes, so a single byte may do.
///
/// @param data The bytes
/// @param len Number of bytes at data (may be 0)
/// @param probed The stream's format is known: ID3v1 and APE tags, which follow
///               a stream, only mean something then
/// @return The kind of tag, or NONE
TagType tag_prefix(const uint8_t* data, size_t len, bool probed);

/// @brief Get how many bytes of a tag's start parse_tag_size() needs
///
/// @param tag Kind of tag
/// @return Bytes, or 0 for NONE
size_t tag_header_size(TagType tag);

/// @brief Parse the size of a tag that tag_prefix() found
///
/// @param tag Kind of tag
/// @param data The tag's start
/// @param len Bytes available at data, at least tag_header_size(tag)
/// @param probed The stream's format is known: an ID3v2 tag over 16 MB is then
///               taken for damaged audio instead
/// @return Bytes to skip from data on (at least tag_header_size(tag)), or 0 if
///         this is no plausible tag
size_t parse_tag_size(TagType tag, const uint8_t* data, size_t len, bool probed);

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

}  // namespace micro_mp3
