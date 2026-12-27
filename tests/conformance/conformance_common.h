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

/* Shared helpers for the MP3 conformance prototype tools (conformance, analyze,
 * partial): file slurping, little-endian sample reads, and whole-bitstream
 * decode. Kept in one place so the tools cannot drift apart.
 */

#pragma once

#include "micro_mp3/mp3_decoder.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <vector>

namespace conformance {

// Read an entire file into a byte buffer. Returns false if it cannot be opened
// or read.
inline bool read_file(const char* path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        return false;
    }
    const std::streamsize size = f.tellg();
    if (size < 0) {
        return false;  // tellg() failed; a negative size would resize() to ~SIZE_MAX
    }
    f.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(size));
    return !(size > 0 && !f.read(reinterpret_cast<char*>(out.data()), size));
}

// Read a signed 16-bit little-endian sample.
inline int16_t read16le(const uint8_t* p) {
    return static_cast<int16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

// Stream metadata gathered while decoding a whole bitstream.
struct DecodeInfo {
    uint32_t sample_rate = 0;
    uint8_t channels = 0;
    size_t samples_per_frame = 0;  // per channel
    size_t decode_errors = 0;      // recoverable MP3_DECODE_ERROR frames skipped
    size_t format_changes = 0;     // MP3_STREAM_INFO_CHANGED returns
};

// Decode the whole bitstream into an interleaved int16 buffer, recovering from
// bad frames (advancing past them) the way a streaming caller would. Returns
// false on a fatal (non-recoverable) decoder error.
//
// output_frames sizes the output buffer in frames (0 = the recommended
// MP3_MIN_OUTPUT_BUFFER_BYTES, a whole MP3 frame); a smaller buffer receives each
// MP3 frame across several calls. chunk caps the input bytes offered per call
// (the window grows while a partial frame needs more). After the input runs out,
// the loop keeps calling with a null input until a call makes no progress: that
// drains pending output, and decodes a frame the decoder held back when it
// reported MP3_STREAM_INFO_CHANGED (which get_pending_samples() does not count).
// polls adds a call with no input after every call that offers input, as a
// caller does that polls for output while its input is still arriving; it must
// not change the output. output_channels is the decoder's output channel count
// (0 = the stream's).
inline bool decode_all(const std::vector<uint8_t>& bitstream, std::vector<int16_t>& pcm,
                       DecodeInfo& info, size_t output_frames = 0, size_t chunk = SIZE_MAX,
                       bool polls = false, uint8_t output_channels = 0) {
    micro_mp3::Mp3Decoder decoder(output_channels);

    // Allocated at exactly the size passed to decode(), so ASan traps any write
    // past it
    std::unique_ptr<int16_t[]> scratch;
    size_t scratch_bytes = 0;
    auto size_output = [&](uint8_t channels) {
        scratch_bytes = (output_frames == 0)
                            ? micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES
                            : output_frames * (channels ? channels : 2) * sizeof(int16_t);
        scratch.reset(new int16_t[scratch_bytes / sizeof(int16_t)]);
    };
    size_output(0);

    const uint8_t* ptr = bitstream.data();
    size_t remaining = bitstream.size();
    size_t window = chunk;
    bool poll_turn = false;

    while (true) {
        const bool poll = polls && poll_turn && remaining > 0;
        poll_turn = !poll_turn;
        const size_t avail = poll ? 0 : std::min(window, remaining);
        size_t consumed = 0;
        size_t samples = 0;
        const micro_mp3::Mp3Result result = decoder.decode(
            avail > 0 ? ptr : nullptr, avail, reinterpret_cast<uint8_t*>(scratch.get()),
            scratch_bytes, consumed, samples);

        // MP3_STREAM_INFO_READY (initial probe) and MP3_STREAM_INFO_CHANGED (a
        // mid-stream sample-rate / channel / version switch) are both reported
        // before the frame is decoded, emit no PCM, and just ask the caller to
        // re-read the format. Adopt it and retry the frame; the per-frame append
        // below then uses the updated channel count, so a mono<->stereo switch is
        // emitted in the stream's native layout -- matching ISO references like
        // l3-he_mode that change format mid-file.
        if (result == micro_mp3::MP3_STREAM_INFO_READY ||
            result == micro_mp3::MP3_STREAM_INFO_CHANGED) {
            info.sample_rate = decoder.get_sample_rate();
            info.channels = decoder.get_channels();
            if (result == micro_mp3::MP3_STREAM_INFO_CHANGED) {
                info.format_changes++;
            }
            size_output(info.channels);
            ptr += consumed;
            remaining -= consumed;
            continue;  // no PCM on this call
        }

        if (result == micro_mp3::MP3_DECODE_ERROR) {
            // Always progress: the direct path consumes the bad frame, and the
            // buffered path empties its buffer (consuming nothing when the frame
            // was already buffered, e.g. held back by a format change)
            info.decode_errors++;
            ptr += consumed;
            remaining -= consumed;
            continue;
        }

        if (result < 0) {
            std::fprintf(stderr, "fatal decoder error %d\n", static_cast<int>(result));
            return false;
        }

        if (samples > 0) {
            const size_t n = samples * (info.channels ? info.channels : 1);
            pcm.insert(pcm.end(), scratch.get(), scratch.get() + n);
        }

        ptr += consumed;
        remaining -= consumed;

        if (poll) {
            continue;  // A poll's progress decides neither the window nor the end
        }
        if (consumed == 0 && samples == 0) {
            if (avail == remaining) {
                break;  // need more data / end of stream
            }
            window += chunk;  // a partial frame needs more of the input
        } else {
            window = chunk;
        }
    }

    // Refresh in case channels/rate/frame size were only finalized late.
    if (info.sample_rate == 0) {
        info.sample_rate = decoder.get_sample_rate();
    }
    if (info.channels == 0) {
        info.channels = decoder.get_channels();
    }
    info.samples_per_frame = decoder.get_samples_per_frame();
    return true;
}

}  // namespace conformance
