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

/// @file vbr_header.h
/// @brief Xing/Info/LAME and VBRI header frame parsing
///
/// The frame gives the track's frame count and, with a LAME tag, the gapless
/// trims: encoder delay and padding.

#pragma once

// Paths are relative to this file so it compiles with no include directories
// configured, e.g. under build systems that only add src/ to the search path.
#include "../include/micro_mp3/mp3_decoder.h"

#include <cstddef>
#include <cstdint>

namespace micro_mp3 {

/// @brief Detect a Xing/Info or VBRI header frame and extract its metadata
///
/// The first frame of many streams is an informational frame (silent audio
/// payload). Most encoders write "Xing" or "Info" after the side information;
/// when a LAME extension follows, it stores the encoder delay and padding.
/// Fraunhofer encoders write "VBRI" at a fixed offset. This frame must not be
/// emitted as audio.
///
/// A VBRI header has a delay field too, but no padding, and what the field
/// counts is undocumented and disputed. It is not used: a wrong start trim
/// would cut audio.
///
/// @param frame         Pointer to a complete frame (header + body)
/// @param frame_len     Length of the frame in bytes
/// @param version       MPEG version (determines side-info size)
/// @param channels      Channel count (1 = mono, determines side-info size)
/// @param[out] encoder_delay   Encoder delay from the LAME tag (0 if absent)
/// @param[out] encoder_padding Encoder padding from the LAME tag (0 if absent)
/// @param[out] frame_count     Frames in the track, excluding this header
///                             frame (0 if the header does not say)
/// @return true if the frame is a Xing/Info or VBRI header frame (and must be
///         skipped); false if it is an ordinary audio frame
bool parse_vbr_header(const uint8_t* frame, size_t frame_len, Mp3Version version, uint8_t channels,
                      uint16_t& encoder_delay, uint16_t& encoder_padding, uint32_t& frame_count);

}  // namespace micro_mp3
