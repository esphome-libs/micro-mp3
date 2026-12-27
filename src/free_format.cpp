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

#include "free_format.h"

#include "frame_header.h"
#include "metadata_tags.h"
#include "opencore-mp3dec/pvmp3_audio_type_defs.h"
#include "opencore-mp3dec/pvmp3_crc.h"  // IWYU pragma: keep (calls are renamed by symbol_prefix.h)

#include <algorithm>

namespace micro_mp3 {

namespace {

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

// The most layer3_header_bytes() returns
constexpr size_t LAYER3_HEADER_BYTES_MAX = 4 + FRAME_CRC_BYTES + SIDE_INFO_MPEG1_STEREO;

/// How measure_free_frame()'s run of frames after a candidate length ended
enum class RunEnd : uint8_t {
    FULL,        ///< As many frames as asked for ended on a header
    PROVEN,      ///< Two did, and the side information fits together (Layer III)
    SEARCH,      ///< The next frame would run past the search
    INPUT,       ///< A call with no input: the bytes end with the last frame
    TAG,         ///< A tag after the last frame
    NEW_STREAM,  ///< A new stream's header after the last frame (new_stream_follows())
    BROKEN,      ///< Bytes that start no new stream after the last frame
};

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

/// @brief Check that a header ending a free-format run starts a new stream
///
/// A standard header must be confirmed by the header after its frame
/// (confirms_frame()); a free-format header of another format must have a
/// header continuing it within its own length range. A check that would
/// need bytes past the search, or past the end of a call with no input,
/// passes.
///
/// @param data The free-format candidate frame, starting with its header
/// @param pos Offset of the header at the run's end
/// @param len Bytes available at data
/// @param input_ended The call has no input
/// @return FOUND if it starts a new stream, NONE if not, NEED_MORE if the
///         bytes so far cannot tell
FreeLength new_stream_follows(const uint8_t* data, size_t pos, size_t len, bool input_ended) {
    const uint8_t* header = data + pos;
    Mp3FrameInfo n = parse_mp3_frame_header(header, len - pos);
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
        return confirms_frame(data + end - FRAME_CONFIRM_BYTES, n) ? FreeLength::FOUND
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

/// @brief Look for a standard frame inside a free-format candidate's first frame
///
/// A standard header past the candidate's first byte and before its end,
/// whose frame ends on a header confirming it (confirms_frame()), is the
/// real next frame: the candidate is a pattern a standard stream repeats.
///
/// @param data The candidate frame, starting with its header
/// @param length The candidate's length
/// @param len Bytes available at data
/// @param input_ended The call has no input: a confirmation past the
///                    bytes so far is not waited for
/// @return FOUND if such a standard frame is there, NONE if not, NEED_MORE
///         if a standard header's confirmation lies past the bytes so far
///         but within the free-format search
FreeLength standard_frame_inside(const uint8_t* data, size_t length, size_t len, bool input_ended) {
    for (size_t off = 1; off < length && off + FRAME_CONFIRM_BYTES <= len; off++) {
        if (!is_sync_pair(data[off], data[off + 1])) {
            continue;
        }
        const Mp3FrameInfo n = parse_mp3_frame_header(data + off, len - off);
        if (n.frame_length <= 0) {
            continue;
        }
        const size_t end = off + static_cast<size_t>(n.frame_length) + FRAME_CONFIRM_BYTES;
        if (end <= len) {
            if (confirms_frame(data + end - FRAME_CONFIRM_BYTES, n)) {
                return FreeLength::FOUND;
            }
        } else if (end <= FREE_SEARCH_BYTES && !input_ended) {
            return FreeLength::NEED_MORE;  // Its confirmation is not here yet
        }
    }
    return FreeLength::NONE;
}

}  // namespace

size_t layer3_header_bytes(const Mp3FrameInfo& info, const uint8_t* header) {
    const size_t bytes = 4 + (((header[1] & 0x01) == 0) ? FRAME_CRC_BYTES : 0);
    if (info.version == MP3_MPEG1) {
        return bytes + ((info.channels == 1) ? SIDE_INFO_MPEG1_MONO : SIDE_INFO_MPEG1_STEREO);
    }
    return bytes + ((info.channels == 1) ? SIDE_INFO_LSF_MONO : SIDE_INFO_LSF_STEREO);
}

SideInfoSummary read_side_info(const uint8_t* frame, const Mp3FrameInfo& info) {
    // NOLINTBEGIN(readability-magic-numbers)
    SideInfoSummary out = {false, 0, 0};
    const size_t end = layer3_header_bytes(info, frame);
    bool valid = (frame[3] & 0x03) != 0x02;  // Reserved emphasis
    size_t pos = 4;                          // Next byte
    if ((frame[1] & 0x01) == 0) {
        // The CRC covers the last two header bytes and the side information
        const uint32_t sent = (static_cast<uint32_t>(frame[4]) << 8) | frame[5];
        uint32 crc = 0xFFFF;
        calculate_crc((static_cast<uint32_t>(frame[2]) << 8) | frame[3], 16, &crc);
        pos += FRAME_CRC_BYTES;
        for (size_t i = pos; i < end; i++) {
            calculate_crc(frame[i], 8, &crc);
        }
        valid = valid && crc == sent;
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
    out.valid = valid;
    return out;
    // NOLINTEND(readability-magic-numbers)
}

FreeLength measure_free_frame(const uint8_t* data, size_t len, bool input_ended,
                              Mp3FrameInfo& info) {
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
            if (gaps >= 2 && starts_frame_or_tag(data + frame_end)) {
                // A header of another format or bitrate: a new stream, if its
                // own next header bears it out
                const FreeLength next = new_stream_follows(data, frame_end, len, input_ended);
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
        const FreeLength inside = standard_frame_inside(data, length, len, input_ended);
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

bool holds_continuing_header(const uint8_t* frame, size_t length) {
    for (size_t off = 1; off + FRAME_CONFIRM_BYTES <= length; off++) {
        if (continues_free_format(frame, frame + off)) {
            return true;
        }
    }
    return false;
}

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

}  // namespace micro_mp3
