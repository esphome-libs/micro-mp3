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

/// @file free_format.h
/// @brief Free-format frame length measuring
///
/// A free-format header (bitrate index 0) gives no frame length. It is found from
/// the headers after it. These functions look at bytes only; what is known about
/// the current stream is kept by Mp3Decoder.

#pragma once

// Paths are relative to this file so it compiles with no include directories
// configured, e.g. under build systems that only add src/ to the search path.
#include "../include/micro_mp3/mp3_decoder.h"

#include <cstddef>
#include <cstdint>

namespace micro_mp3 {

// Bytes measure_free_frame() looks through for the end of a free-format frame:
// the whole input buffer
constexpr size_t FREE_SEARCH_BYTES = MP3_INPUT_BUFFER_SIZE;

/// Outcome of looking for the end of a free-format frame (measure_free_frame())
enum class FreeLength : uint8_t {
    FOUND,      ///< The next header was found: the frame's length is known
    NEED_MORE,  ///< Not found in the bytes so far; more could hold it
    NONE,       ///< No next header within the longest possible frame: junk
};

/// What a Layer III frame's side information says about its main data
struct SideInfoSummary {
    bool valid;           // False for values no encoder writes
    uint32_t main_begin;  // Bytes its main data starts before the frame (main_data_begin)
    uint32_t main_bits;   // Length of its main data in bits
};

/// @brief Get the length of a Layer III frame up to the end of its side information
///
/// @param info The frame's parsed header
/// @param header The frame's first 4 bytes
/// @return Bytes of header, CRC word (if there is one) and side information
size_t layer3_header_bytes(const Mp3FrameInfo& info, const uint8_t* header);

/// @brief Read the side information of a Layer III frame
///
/// Junk that looks like a header seldom has valid side information: big_values
/// above 288, a switched window with the normal block type, the reserved
/// emphasis or a wrong CRC give it away. The last two leave the lengths readable,
/// so they are given even then.
///
/// @param frame The frame, of which at least layer3_header_bytes() are there
/// @param info The frame's parsed header
/// @return What it says about the main data; valid is false for values no
///         encoder writes
SideInfoSummary read_side_info(const uint8_t* frame, const Mp3FrameInfo& info);

/// @brief Measure a free-format frame: find the header after it
///
/// A free-format header gives no frame length, so it is found from the
/// next header: one with the same MPEG version, layer, protection bit,
/// sample rate and channel count, also free format. Lengths are tried
/// from the shortest frame that holds the header, CRC and (Layer III)
/// side information, up to 640 kbps for Layer III, the most lame writes, as
/// far as the frame fits the input buffer, or the highest standard bitrate
/// for Layers I and II, each plus this frame's padding; a Layer I frame is
/// a whole number of 4-byte slots.
///
/// Most junk is rejected at once: a Layer III frame's side information
/// must be valid. But junk repeats a header-like pattern now and then, so
/// the frames after a candidate must end on such headers too: four in all,
/// or for Layer III two if the first two frames' side information fits
/// together. The run may end early: at a tag after any frames; for lack of
/// room, or at the end of the input (a call with no input), after two;
/// after two at a header of another format or bitrate that its own next
/// header bears out (new_stream_follows()). A Layer III frame too long for
/// the buffer to hold two passes after one if both frames' side
/// information fits together, once the buffer is full or the input ends
/// with the second frame whole; a Layer I or II frame that long never
/// passes. Once a header-like pattern was rejected, which marks junk, none
/// of these shorter runs do. A candidate whose second frame holds a header
/// of the stream too is several frames taken for one, and one whose first
/// frame holds a confirmed standard frame (standard_frame_inside()) belongs
/// to a standard stream; both are rejected. The shortest length that passes
/// is the frame's. Finding it confirms the header too, as confirms_frame()
/// does for a frame of known length.
///
/// For the same `input_ended`, more bytes only decide a NEED_MORE, never
/// change a decided result (but for a run accepted at the end of the input,
/// when more bytes show it is none).
///
/// @param data The frame, starting with its free-format header
/// @param len Bytes available at data
/// @param input_ended The call has no input: a run of frames that ends
///                    exactly at data + len passes, its last frame as the
///                    stream's last. Nothing is rejected for it: the
///                    caller may just have no new bytes yet.
/// @param[in,out] info The header's parse; on FOUND, frame_length and
///                bitrate_kbps are set from the measured length
/// @return FOUND; NEED_MORE when the bytes so far cannot decide it (fewer
///         than the input buffer's size); NONE when no length passes
FreeLength measure_free_frame(const uint8_t* data, size_t len, bool input_ended,
                              Mp3FrameInfo& info);

/// @brief Whether a free-format frame holds a header continuing its stream
///
/// Then the stream's frames are shorter than that.
///
/// @param frame The frame, starting with its header
/// @param length The frame's length in bytes
/// @return true if there is one past the first byte
bool holds_continuing_header(const uint8_t* frame, size_t length);

/// @brief Whether a free-format frame is really two or more frames of its stream
///
/// A header continuing the stream divides it evenly then, give or take padding
/// slots. (One anywhere else inside is chance: a few hours of audio hold some.)
///
/// @param frame The frame, starting with its header
/// @param length The frame's length in bytes
/// @param slot Bytes in a padding slot: 4 for Layer I, 1 for the others
/// @return true if it holds several frames
bool holds_several_frames(const uint8_t* frame, size_t length, size_t slot);

/// @brief Whether a free-format stream goes on further along at a known length
///
/// It does if two headers continuing it are that far apart. Then a frame that
/// ends on no header was only damaged.
///
/// @param data Bytes of the stream, starting with a header
/// @param len Bytes available at data
/// @param base Length of the stream's frames without padding
/// @param slot Bytes in a padding slot: 4 for Layer I, 1 for the others
/// @param at_end A frame that ends exactly at data + len counts too
/// @return true if the stream goes on
bool resumes_with_length(const uint8_t* data, size_t len, size_t base, size_t slot, bool at_end);

}  // namespace micro_mp3
