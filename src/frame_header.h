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

/// @file frame_header.h
/// @brief MPEG audio frame header parsing and checks
///
/// Everything a 4-byte header says: stream format, bitrate and frame length, and
/// whether the bytes after a frame bear its header out.

#pragma once

// Paths are relative to this file so it compiles with no include directories
// configured, e.g. under build systems that only add src/ to the search path.
#include "../include/micro_mp3/mp3_decoder.h"

#include <cstddef>
#include <cstdint>

namespace micro_mp3 {

// ============================================================================
// Build options
// ============================================================================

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

// ============================================================================
// Constants
// ============================================================================

// Bytes after a frame that confirm its header (see needs_confirmation())
constexpr size_t FRAME_CONFIRM_BYTES = 4;

// Highest standard bitrate index
constexpr uint8_t BITRATE_INDEX_MAX = 14;

// A Layer I frame counts in slots of 4 bytes, its padding included
constexpr uint32_t LAYER1_SLOT_BYTES = 4;

// MP3 frame sync word: 11 bits set. The first byte is all ones and the top
// three bits of the second byte are ones.
constexpr uint8_t MP3_SYNC_BYTE0 = 0xFF;
constexpr uint8_t MP3_SYNC_BYTE1_MASK = 0xE0;

// ============================================================================
// Header parsing
// ============================================================================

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

/// @brief Parse an MP3 frame header for length and stream properties
///
/// Extracts version, layer, bitrate, sample rate, channel count, and padding
/// from the 4-byte MP3 header. Validates the sync word and the layer
/// (Layer III in any MPEG version; Layers I and II in MPEG1 and MPEG2 when
/// built with MICRO_MP3_LAYER12).
/// Calculates frame size using standard formulas.
///
/// @param data Pointer to potential MP3 frame header
/// @param len Number of bytes available at data
/// @return Mp3FrameInfo with frame_length:
///          >0: total frame bytes (including header), other fields valid
///           0: need more data (fewer than 4 bytes available)
///          -1: invalid (no sync word, unsupported layer, or bad indices),
///              or a free-format header (free_format set, other fields
///              valid but bitrate_kbps 0), whose length is not in it
Mp3FrameInfo parse_mp3_frame_header(const uint8_t* data, size_t len);

// ============================================================================
// Frame lengths
// ============================================================================

/// @brief Get the bitrate table for a layer and MPEG version
///
/// @param layer MPEG audio layer: 1, 2 or 3
/// @param version MPEG version
/// @return Bitrates in kbps by bitrate index, 0 to BITRATE_INDEX_MAX (0 for index 0)
const uint16_t* bitrate_table(uint8_t layer, Mp3Version version);

/// @brief Compute a frame's length without padding at a bitrate
///
/// A Layer I frame is a whole number of 4-byte slots.
///
/// @param info Header that gives the layer, MPEG version and sample rate
/// @param bitrate_kbps Bitrate in kbps
/// @return Length in bytes
size_t frame_bytes_unpadded(const Mp3FrameInfo& info, uint32_t bitrate_kbps);

/// @brief Compute the bitrate of a free-format frame from its length
///
/// pvmp3_free_format_bitrate() reports the same.
///
/// @param info Header that gives the layer, MPEG version and sample rate
/// @param bytes Length of the frame without padding
/// @return Bitrate in kbps, rounded to the nearest
uint32_t free_format_bitrate(const Mp3FrameInfo& info, size_t bytes);

// ============================================================================
// Bytes after a frame
// ============================================================================

/// @brief Check that the 4 bytes after a frame confirm its header
///
/// They confirm it when they are a header of the same layer, MPEG version,
/// sample rate and channel count, or the start of an ID3v1, ID3v2 or APE
/// tag (a tag may follow a stream's last frame). A free-format header
/// confirms only a free-format frame.
///
/// @param next The 4 bytes right after the frame
/// @param info The header being confirmed
/// @return true if the header is confirmed
bool confirms_frame(const uint8_t* next, const Mp3FrameInfo& info);

/// @brief Check whether a frame ends on a boundary: the 4 bytes after it
///        start a frame (a valid header of any format, free format
///        included) or an ID3v1, ID3v2 or APE tag
///
/// Checked after a free-format frame whose length is the stream's
/// measured one, when those bytes are already at hand: a length that ends
/// elsewhere may be stale (bytes were lost, or a stream of the same format
/// but another bitrate began), and the frame is measured again. If no
/// other length fits either (trailing bytes after the stream's last
/// frame), it is decoded with the stream's length.
///
/// @param next The 4 bytes right after the frame
/// @return true if a frame or tag starts there
bool starts_frame_or_tag(const uint8_t* next);

/// @brief Whether bytes can be the start of a frame header or tag
///
/// @param next The bytes
/// @param n Number of bytes at next, 0 to 3
/// @return true if they can (always when n is 0)
bool could_start_frame_or_tag(const uint8_t* next, size_t n);

}  // namespace micro_mp3
