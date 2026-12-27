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

/* Unit tests for the Mp3Decoder wrapper.
 *
 * These tests target the wrapper's own logic: header probing, frame
 * synchronization and resync, internal buffering across chunk boundaries,
 * ID3v2 skipping, corrupt-frame recovery, and gapless (Xing/Info/LAME)
 * trimming. The OpenCore fixed-point decode math is validated separately
 * against ffmpeg; here, the all-at-once full-buffer decode of a fixture is the
 * self-consistency reference that the streamed and modified-input decodes must
 * match, so intentional decoder changes don't invalidate golden data.
 *
 * The one exception is decode_accuracy, which checks the recovered tones with a
 * tolerance wide enough to survive benign numerical changes but tight enough to
 * catch a channel swap or a gross DSP regression.
 *
 * partial_output decodes with output buffers smaller than an MP3 frame and
 * requires output byte-identical to the full-buffer decode.
 *
 * Each fixture is a pure sine tone (distinct frequency per stereo channel) of a
 * known duration, so a sample-accurate gapless decoder recovers exactly the
 * original sample count -- see gapless_trim.
 *
 * Usage: test_mp3_decoder <data_dir> [test_name]
 */

#include "micro_mp3/mp3_decoder.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using micro_mp3::Mp3Decoder;
using micro_mp3::Mp3Result;
using micro_mp3::Mp3Version;

static std::string g_data_dir;

// Abort the current test on the first failed condition, reporting the line.
#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::printf("    CHECK failed: %s (line %d)\n", #cond, __LINE__); \
            return false;                                                     \
        }                                                                     \
    } while (0)

// Like CHECK(a == b) but reports both operands' values on failure.
#define CHECK_EQ(a, b)                                                  \
    do {                                                                \
        const long long _va = static_cast<long long>(a);                \
        const long long _vb = static_cast<long long>(b);                \
        if (_va != _vb) {                                               \
            std::printf("    CHECK_EQ failed: %s == %s (%lld vs %lld) " \
                        "(line %d)\n",                                  \
                        #a, #b, _va, _vb, __LINE__);                    \
            return false;                                               \
        }                                                               \
    } while (0)

static std::vector<uint8_t> read_file(const std::string& name) {
    std::ifstream f(g_data_dir + "/" + name, std::ios::binary);
    if (!f) {
        std::printf("    cannot open fixture: %s\n", name.c_str());
        return {};
    }
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)),
                                std::istreambuf_iterator<char>());
}

// ============================================================================
// Fixture metadata
//
// bitrate == 0 means "do not assert an exact bitrate" (VBR: the leading Xing
// frame's header bitrate is incidental). orig_samples is the exact per-channel
// PCM length of the source tone; a sample-accurate gapless decode recovers it.
// ============================================================================

struct Fixture {
    const char* file;
    uint32_t sample_rate;
    uint8_t channels;
    Mp3Version version;
    uint32_t bitrate;     // kbps from the first frame header, 0 = don't check
    size_t orig_samples;  // per-channel sample count of the source tone
    bool has_xing;        // true if a Xing/Info gapless header frame is present
    uint8_t layer;        // MPEG audio layer
};

static const Fixture FIXTURES[] = {
    {"sine_stereo_44100.mp3", 44100, 2, micro_mp3::MP3_MPEG1, 128, 88200, true, 3},
    {"sine_mono_44100.mp3", 44100, 1, micro_mp3::MP3_MPEG1, 128, 66150, true, 3},
    {"sine_stereo_22050.mp3", 22050, 2, micro_mp3::MP3_MPEG2, 96, 33075, true, 3},
    {"sine_mono_8000.mp3", 8000, 1, micro_mp3::MP3_MPEG2_5, 32, 12000, true, 3},
    {"sine_mono_24000_8kbps.mp3", 24000, 1, micro_mp3::MP3_MPEG2, 0, 36000, true, 3},
    {"sine_stereo_44100_vbr.mp3", 44100, 2, micro_mp3::MP3_MPEG1, 0, 88200, true, 3},
    {"sine_stereo_44100_noxing.mp3", 44100, 2, micro_mp3::MP3_MPEG1, 128, 0, false, 3},
    // Ends on an 8 kbps frame: 24 bytes, one of them after CRC and side info
    {"noise_stereo_24000_crc.mp3", 24000, 2, micro_mp3::MP3_MPEG2, 0, 2400, true, 3},
    // Channels with different block types; mid/side stereo throughout
    {"clicks_dual_44100.mp3", 44100, 2, micro_mp3::MP3_MPEG1, 128, 30870, true, 3},
    {"clicks_midside_44100.mp3", 44100, 2, micro_mp3::MP3_MPEG1, 128, 30870, true, 3},
#ifdef MICRO_MP3_FREE_FORMAT
    // Free format (lame --freeformat): the bitrate comes from the frame length
    {"sine_stereo_44100_free.mp3", 44100, 2, micro_mp3::MP3_MPEG1, 150, 88200, true, 3},
    {"sine_mono_22050_free.mp3", 22050, 1, micro_mp3::MP3_MPEG2, 40, 0, false, 3},
    // Below the lowest bitrate in the MPEG1 Layer III table (32 kbps)
    {"sine_mono_44100_free16.mp3", 44100, 1, micro_mp3::MP3_MPEG1, 16, 0, false, 3},
    // The highest bitrate lame writes, in the longest frames (2880 bytes)
    {"sine_stereo_32000_free640.mp3", 32000, 2, micro_mp3::MP3_MPEG1, 640, 32000, true, 3},
#endif
#ifdef MICRO_MP3_LAYER12
    // Layer II: MPEG1 stereo, and MPEG2 LSF mono (ffmpeg writes no CRC)
    {"sine_stereo_44100_l2.mp2", 44100, 2, micro_mp3::MP3_MPEG1, 192, 0, false, 2},
    {"sine_mono_24000_l2.mp2", 24000, 1, micro_mp3::MP3_MPEG2, 48, 0, false, 2},
    // Layer II at 32 kbps per channel: allocation table B.2c (8 subbands)
    {"sine_stereo_44100_l2_64k.mp2", 44100, 2, micro_mp3::MP3_MPEG1, 64, 0, false, 2},
#endif
};

// ============================================================================
// Decode harness
// ============================================================================

struct DecodeOutput {
    std::vector<int16_t> pcm;  // Interleaved samples across all channels
    uint32_t sample_rate{0};
    uint8_t channels{0};
    Mp3Version version{micro_mp3::MP3_MPEG1};
    uint32_t bitrate{0};
    bool header_ready{false};
    bool errored{false};
    Mp3Result error{micro_mp3::MP3_OK};
    size_t info_ready_events{0};    // count of MP3_STREAM_INFO_READY returns
    size_t info_bytes_consumed{0};  // bytes_consumed reported on the info return
    size_t decode_errors{0};        // count of recoverable MP3_DECODE_ERROR returns
    size_t info_changed_events{0};  // MP3_STREAM_INFO_CHANGED returns (decode_with_empty_polls)
};

// Drive a decoder over `data`, offering at most `chunk` input bytes per call
// (simulating streamed input; the window grows if the decoder makes no progress
// on a partial frame, as a real ring buffer would accumulate). The output
// buffer is always the recommended size (MP3_MIN_OUTPUT_BUFFER_BYTES).
static DecodeOutput decode_stream(Mp3Decoder& dec, const uint8_t* data, size_t len,
                                  size_t chunk = SIZE_MAX) {
    DecodeOutput out;
    std::vector<int16_t> buf(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
    size_t off = 0;
    size_t window = chunk;

    // Generous safety bound: chunk=1 feeding needs at least one call per byte.
    const size_t max_calls = 64 * (len + 1024);
    for (size_t calls = 0; calls < max_calls; calls++) {
        size_t avail = std::min(window, len - off);
        size_t consumed = 0;
        size_t samples = 0;
        Mp3Result result = dec.decode(data + off, avail, reinterpret_cast<uint8_t*>(buf.data()),
                                      buf.size() * sizeof(int16_t), consumed, samples);
        off += consumed;

        if (result == micro_mp3::MP3_STREAM_INFO_READY) {
            out.header_ready = true;
            out.info_ready_events++;
            out.info_bytes_consumed = consumed;
            out.sample_rate = dec.get_sample_rate();
            out.channels = dec.get_channels();
            out.version = dec.get_version();
            out.bitrate = dec.get_bitrate();
            continue;
        }

        if (result == micro_mp3::MP3_DECODE_ERROR) {
            out.decode_errors++;  // Recoverable: the bad frame was already skipped
            continue;
        }

        if (result < 0) {
            out.errored = true;
            out.error = result;
            return out;
        }

        if (samples > 0 && out.channels > 0) {
            const size_t elems = samples * out.channels;
            out.pcm.insert(out.pcm.end(), buf.data(), buf.data() + elems);
        }

        if (consumed == 0 && samples == 0) {
            if (off >= len) {
                // Clean end of stream is signaled by MP3_OK on empty input.
                // Any other result here (notably MP3_NEED_MORE_DATA) means the
                // decoder still has a partial frame buffered that the exhausted
                // input can't complete, i.e. a truncated stream.
                if (result != micro_mp3::MP3_OK) {
                    out.errored = true;
                    out.error = result;
                }
                return out;
            }
            window += chunk;  // No progress on a partial window: offer more input
        } else {
            window = chunk;
        }
    }
    out.errored = true;  // Loop bound exhausted: decoder made no progress
    return out;
}

// Reference decode: whole buffer offered on every call, no chunking.
static DecodeOutput reference_decode(const std::string& name) {
    std::vector<uint8_t> data = read_file(name);
    if (data.empty()) {
        DecodeOutput out;
        out.errored = true;
        return out;
    }
    Mp3Decoder dec;
    return decode_stream(dec, data.data(), data.size());
}

// Like decode_stream, but after every chunk the caller also makes a call with
// no input, as a caller polling a buffer that has nothing new yet would. An
// empty call must not be taken for the end of the stream while a frame is
// still arriving. With `polls` false only the final drain is an empty call.
// MP3_STREAM_INFO_CHANGED is passed over (the tests using it keep the channel
// count).
static DecodeOutput decode_with_empty_polls(const std::vector<uint8_t>& data, size_t chunk,
                                            bool polls = true, uint8_t channels = 0) {
    DecodeOutput out;
    Mp3Decoder dec(channels);
    std::vector<int16_t> buf(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
    size_t off = 0;
    for (size_t calls = 0; calls < 64 * (data.size() + 1024); calls++) {
        const bool poll = polls ? (calls % 2) == 1 : off >= data.size();
        const size_t avail = poll ? 0 : std::min(chunk, data.size() - off);
        size_t consumed = 0;
        size_t samples = 0;
        Mp3Result r = dec.decode(avail > 0 ? data.data() + off : nullptr, avail,
                                 reinterpret_cast<uint8_t*>(buf.data()),
                                 buf.size() * sizeof(int16_t), consumed, samples);
        off += consumed;
        if (r == micro_mp3::MP3_STREAM_INFO_READY) {
            out.info_ready_events++;
            out.channels = dec.get_channels();
            out.sample_rate = dec.get_sample_rate();
            continue;
        }
        if (r == micro_mp3::MP3_DECODE_ERROR) {
            out.decode_errors++;
            continue;
        }
        if (r == micro_mp3::MP3_STREAM_INFO_CHANGED) {
            out.info_changed_events++;
            continue;
        }
        if (r < 0) {
            out.errored = true;
            return out;
        }
        out.pcm.insert(out.pcm.end(), buf.data(), buf.data() + samples * out.channels);
        if (off >= data.size() && consumed == 0 && samples == 0 && poll) {
            return out;  // input used up and an empty call made no progress
        }
    }
    out.errored = true;
    return out;
}

static bool outputs_equal(const DecodeOutput& a, const DecodeOutput& b) {
    return a.sample_rate == b.sample_rate && a.channels == b.channels && a.pcm == b.pcm;
}

// Goertzel power of a single tone, normalized by window length. `stride` and
// `offset` select one channel out of interleaved PCM.
static double goertzel_power(const int16_t* x, size_t n, size_t stride, size_t offset, double freq,
                             double sample_rate) {
    const double w = 2.0 * 3.14159265358979323846 * freq / sample_rate;
    const double coeff = 2.0 * std::cos(w);
    double s1 = 0.0;
    double s2 = 0.0;
    for (size_t i = 0; i < n; i++) {
        const double s0 = static_cast<double>(x[offset + i * stride]) + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    const double power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
    return power / static_cast<double>(n);
}

// ============================================================================
// Synthetic Layer I and II streams
//
// No common encoder writes Layer I, and ffmpeg's mp2 encoder writes neither
// CRC-protected nor joint stereo Layer II, so these tests build frames
// directly. A subband sample sequence +A, 0, -A, 0, ... (a quarter of the
// subband sample rate) comes out of the synthesis filterbank as a tone at the
// center of the subband, (sb + 0.5) * rate / 64 Hz. Each stream carries:
//
// Mono: a tone in subband 1.
// Stereo: joint stereo with bound 4. Left has a tone in subband 1, right in
// subband 2, both coded per channel. Subband 5 is above the bound, so its
// samples are shared, but each channel scales them by its own scalefactor:
// loud on the right, near silent on the left.
//
// Layer I: MPEG1 at 44.1 kHz, 128 kbps (136-byte frames), or MPEG2 LSF at
// 24 kHz, 64 kbps (128-byte frames). Layer II: MPEG1 at 48 kHz, 192 kbps
// (576-byte frames, allocation table B.2a). No padding; CRC optional.
// ============================================================================

struct SynthFormat {
    // Read only by the Layer I/II tests (built with MICRO_MP3_LAYER12)
    // cppcheck-suppress unusedStructMember
    uint32_t rate;
    size_t frame_bytes;
};
static constexpr SynthFormat L1_MPEG1 = {44100, 136};  // 12 * 128000 / 44100 = 34 slots of 4 bytes
static constexpr SynthFormat L1_LSF = {24000, 128};    // 12 * 64000 / 24000 = 32 slots
static constexpr SynthFormat L2_MPEG1 = {48000, 576};  // 144 * 192000 / 48000
#ifdef MICRO_MP3_LAYER12
static constexpr size_t L1_FRAME_BYTES = L1_MPEG1.frame_bytes;
#endif

#ifdef MICRO_MP3_LAYER12
static double subband_tone(int sb, uint32_t rate) {
    return (sb + 0.5) * rate / 64.0;
}
#endif

// Tone codes: 15 levels (4-bit samples), codes 14, 7, 0 are +14/15, 0, -14/15
static constexpr uint32_t TONE_PATTERN[4] = {14, 7, 0, 7};

// Per-channel scalefactor index of each coded subband (-1 = not coded), the
// layout described above
static void synth_scalefactors(int channels, int scf[2][32]) {
    for (int ch = 0; ch < 2; ch++) {
        for (int sb = 0; sb < 32; sb++) {
            scf[ch][sb] = -1;
        }
    }
    scf[0][1] = 9;  // 2^(1 - 9/3) = 0.25
    if (channels == 2) {
        scf[1][2] = 9;
        scf[0][5] = 30;  // 2^-9: near silent
        scf[1][5] = 9;
    }
}

class BitWriter {
public:
    explicit BitWriter(std::vector<uint8_t>& out) : out_(out) {}
    void put(uint32_t value, int bits) {
        for (int i = bits - 1; i >= 0; i--) {
            if (this->bit_ == 0) {
                this->out_.push_back(0);
            }
            if ((value >> i) & 1U) {
                this->out_.back() |= static_cast<uint8_t>(0x80U >> this->bit_);
            }
            this->bit_ = (this->bit_ + 1) & 7;
        }
    }

private:
    std::vector<uint8_t>& out_;
    int bit_{0};
};

// CRC-16 (x^16 + x^15 + x^2 + 1, initial 0xFFFF) over `bits` bits of `data`
// starting at bit `first`, continuing `crc`
static uint16_t mpeg_crc16(const std::vector<uint8_t>& data, size_t first, size_t bits,
                           uint16_t crc) {
    for (size_t i = first; i < first + bits; i++) {
        const unsigned bit = (data[i >> 3] >> (7 - (i & 7))) & 1U;
        const unsigned msb = (crc >> 15) & 1U;
        crc = static_cast<uint16_t>(crc << 1);
        if (msb ^ bit) {
            crc ^= 0x8005;
        }
    }
    return crc;
}

static std::vector<uint8_t> make_layer1_stream(int channels, size_t frames, bool crc = false,
                                               bool lsf = false) {
    // Allocation 3 = 4-bit samples (15 levels)
    const uint32_t alloc = 3;
    const int nb = 4;
    const int bound = (channels == 2) ? 4 : 32;
    const SynthFormat fmt = lsf ? L1_LSF : L1_MPEG1;
    int scf[2][32];
    synth_scalefactors(channels, scf);

    std::vector<uint8_t> out;
    for (size_t f = 0; f < frames; f++) {
        const size_t start = out.size();
        BitWriter bw(out);
        // Sync, version (11 MPEG1 / 10 MPEG2), Layer I (11), CRC or not;
        // bitrate index 4 (MPEG1 128 kbps / LSF 64 kbps), 44.1 or 24 kHz, no
        // padding; mode mono (11) or joint stereo (01) with mode_ext 0 (bound 4)
        bw.put(0x7FF, 11);
        bw.put(lsf ? 2 : 3, 2);
        bw.put(3, 2);
        bw.put(crc ? 0 : 1, 1);
        bw.put(4, 4);
        bw.put(lsf ? 1 : 0, 2);
        bw.put(0, 2);
        bw.put(channels == 1 ? 3 : 1, 2);
        bw.put(0, 6);
        if (crc) {
            bw.put(0, 16);  // patched below
        }
        const size_t alloc_start = (out.size() - start) * 8;

        for (int sb = 0; sb < 32; sb++) {
            if (sb < bound) {
                for (int ch = 0; ch < channels; ch++) {
                    bw.put(scf[ch][sb] >= 0 ? alloc : 0, 4);
                }
            } else {
                bw.put(scf[0][sb] >= 0 ? alloc : 0, 4);
            }
        }
        if (crc) {
            // Header bits 16-31, then the bit allocation
            const size_t alloc_bits = static_cast<size_t>(bound * channels + (32 - bound)) * 4;
            std::vector<uint8_t> frame(out.begin() + static_cast<std::ptrdiff_t>(start), out.end());
            uint16_t c = mpeg_crc16(frame, 16, 16, 0xFFFF);
            c = mpeg_crc16(frame, alloc_start, alloc_bits, c);
            out[start + 4] = static_cast<uint8_t>(c >> 8);
            out[start + 5] = static_cast<uint8_t>(c & 0xFF);
        }
        for (int sb = 0; sb < 32; sb++) {
            for (int ch = 0; ch < channels; ch++) {
                if (scf[(sb < bound) ? ch : 0][sb] >= 0) {
                    bw.put(static_cast<uint32_t>(scf[ch][sb]), 6);
                }
            }
        }
        for (int t = 0; t < 12; t++) {
            const uint32_t code = TONE_PATTERN[t & 3];
            for (int sb = 0; sb < 32; sb++) {
                const int coded = (sb < bound) ? channels : 1;
                for (int ch = 0; ch < coded; ch++) {
                    if (scf[ch][sb] >= 0) {
                        bw.put(code, nb);
                    }
                }
            }
        }
        out.resize(start + fmt.frame_bytes, 0);
    }
    return out;
}

// Layer II, MPEG1 48 kHz 192 kbps: allocation table B.2a (27 subbands; its
// per-channel rate is 96 kbps stereo, 192 mono). Each coded subband uses the
// 15-level class (4-bit samples, not grouped): allocation 3 in subbands 0-2
// (row 5), allocation 5 in subbands 3-10 (row 4). One scalefactor per subband
// (scfsi 2). At 44.1 kHz: table B.2b, which has 3 more subbands.
static std::vector<uint8_t> make_layer2_stream(int channels, size_t frames, bool crc = false,
                                               const SynthFormat& fmt = L2_MPEG1) {
    static const int NBAL[30] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 3, 3, 3, 3,
                                 3, 3, 3, 3, 3, 3, 3, 3, 2, 2, 2, 2, 2, 2, 2};
    const bool is_48k = fmt.rate == 48000;
    const int sblimit = is_48k ? 27 : 30;
    const int bound = (channels == 2) ? 4 : sblimit;
    int scf[2][32];
    synth_scalefactors(channels, scf);
    auto alloc_of = [](int sb) -> uint32_t { return sb < 3 ? 3 : 5; };

    std::vector<uint8_t> out;
    for (size_t f = 0; f < frames; f++) {
        const size_t start = out.size();
        BitWriter bw(out);
        // Sync, MPEG1, Layer II (10), CRC or not; 192 kbps (index 10), 48 or 44.1 kHz,
        // no padding; mono or joint stereo, mode_ext 0 (bound 4)
        bw.put(0x7FF, 11);
        bw.put(3, 2);
        bw.put(2, 2);
        bw.put(crc ? 0 : 1, 1);
        bw.put(10, 4);
        bw.put(is_48k ? 1 : 0, 2);
        bw.put(0, 2);
        bw.put(channels == 1 ? 3 : 1, 2);
        bw.put(0, 6);
        if (crc) {
            bw.put(0, 16);  // patched below
        }
        const size_t alloc_start = (out.size() - start) * 8;

        for (int sb = 0; sb < sblimit; sb++) {
            const int coded = (sb < bound) ? channels : 1;
            for (int ch = 0; ch < coded; ch++) {
                bw.put(scf[ch][sb] >= 0 ? alloc_of(sb) : 0, NBAL[sb]);
            }
        }
        // scfsi 2 (one scalefactor for the frame) for every allocated subband
        // and channel; above the bound both channels share the allocation
        for (int sb = 0; sb < sblimit; sb++) {
            for (int ch = 0; ch < channels; ch++) {
                if (scf[(sb < bound) ? ch : 0][sb] >= 0) {
                    bw.put(2, 2);
                }
            }
        }
        if (crc) {
            // Header bits 16-31, then the bit allocation and scfsi
            std::vector<uint8_t> frame(out.begin() + static_cast<std::ptrdiff_t>(start), out.end());
            size_t bits = 0;
            for (int sb = 0; sb < sblimit; sb++) {
                const int coded = (sb < bound) ? channels : 1;
                bits += static_cast<size_t>(coded * NBAL[sb]);
                for (int ch = 0; ch < channels; ch++) {
                    if (scf[(sb < bound) ? ch : 0][sb] >= 0) {
                        bits += 2;
                    }
                }
            }
            uint16_t c = mpeg_crc16(frame, 16, 16, 0xFFFF);
            c = mpeg_crc16(frame, alloc_start, bits, c);
            out[start + 4] = static_cast<uint8_t>(c >> 8);
            out[start + 5] = static_cast<uint8_t>(c & 0xFF);
        }
        for (int sb = 0; sb < sblimit; sb++) {
            for (int ch = 0; ch < channels; ch++) {
                if (scf[(sb < bound) ? ch : 0][sb] >= 0) {
                    bw.put(static_cast<uint32_t>(scf[ch][sb]), 6);
                }
            }
        }
        for (int gr = 0; gr < 12; gr++) {
            for (int sb = 0; sb < sblimit; sb++) {
                const int coded = (sb < bound) ? channels : 1;
                for (int ch = 0; ch < coded; ch++) {
                    if (scf[ch][sb] >= 0) {
                        for (int s = 0; s < 3; s++) {
                            bw.put(TONE_PATTERN[(3 * gr + s) & 3], 4);
                        }
                    }
                }
            }
        }
        out.resize(start + fmt.frame_bytes, 0);
    }
    return out;
}

#ifdef MICRO_MP3_LAYER12
// Layer II, MPEG1 mono 32 kHz 384 kbps (table B.2b, 30 subbands), every
// scalefactor 2.0, built to drive the synthesis filterbank as hard as the
// bitstream allows: subbands 0-2 use the 3-level class (allocation 1), 3-15
// the 9-level class (allocation 4), all positive, and 16-29 the 65535-level
// class at its most negative code. cw3 and cw9 are the grouped codewords of
// the 3- and 9-level subbands: 26 and 728 are the largest legal ones (codes
// 2, 2, 2 and 8, 8, 8); 31 and 1023 are above the n^3 - 1 a codeword can hold,
// and unclamped decode their third code to 4/3 and 16/9 of the scalefactor,
// which overflows int32 in the DCT.
static std::vector<uint8_t> make_layer2_extreme_stream(uint32_t cw3, uint32_t cw9, size_t frames) {
    static const int NBAL[30] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 3, 3, 3, 3,
                                 3, 3, 3, 3, 3, 3, 3, 3, 2, 2, 2, 2, 2, 2, 2};
    static const uint32_t ALLOC[30] = {1, 1, 1, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
                                       4, 7, 7, 7, 7, 7, 7, 7, 3, 3, 3, 3, 3, 3, 3};
    const size_t frame_bytes = 1728;  // 144 * 384000 / 32000
    std::vector<uint8_t> out;
    for (size_t f = 0; f < frames; f++) {
        const size_t start = out.size();
        BitWriter bw(out);
        bw.put(0x7FF, 11);
        bw.put(3, 2);
        bw.put(2, 2);
        bw.put(1, 1);
        bw.put(14, 4);  // 384 kbps
        bw.put(2, 2);   // 32 kHz
        bw.put(0, 2);
        bw.put(3, 2);  // mono
        bw.put(0, 6);
        for (int sb = 0; sb < 30; sb++) {
            bw.put(ALLOC[sb], NBAL[sb]);
        }
        for (int sb = 0; sb < 30; sb++) {
            bw.put(2, 2);
        }
        for (int sb = 0; sb < 30; sb++) {
            bw.put(0, 6);
        }
        for (int gr = 0; gr < 12; gr++) {
            for (int sb = 0; sb < 30; sb++) {
                if (sb < 3) {
                    bw.put(cw3, 5);
                } else if (sb < 16) {
                    bw.put(cw9, 10);
                } else {
                    bw.put(0, 16);
                    bw.put(0, 16);
                    bw.put(0, 16);
                }
            }
        }
        out.resize(start + frame_bytes, 0);
    }
    return out;
}
#endif

// ============================================================================
// Tests
// ============================================================================

static bool test_stream_info_contract() {
    for (const Fixture& fx : FIXTURES) {
        std::vector<uint8_t> data = read_file(fx.file);
        CHECK(!data.empty());

        Mp3Decoder dec;
        // Accessors report "unknown" before the first decode.
        CHECK(!dec.is_initialized());
        CHECK_EQ(dec.get_sample_rate(), 0);
        CHECK_EQ(dec.get_channels(), 0);
        CHECK_EQ(dec.get_samples_per_frame(), 0);
        CHECK_EQ(dec.get_layer(), 0);

        DecodeOutput out = decode_stream(dec, data.data(), data.size());
        if (out.errored) {
            std::printf("    %s: decode errored (%d)\n", fx.file, out.error);
            return false;
        }

        CHECK(out.header_ready);
        CHECK_EQ(out.info_ready_events, 1);    // Reported exactly once
        CHECK_EQ(out.info_bytes_consumed, 0);  // The probe call consumes nothing
        CHECK_EQ(out.sample_rate, fx.sample_rate);
        CHECK_EQ(out.channels, fx.channels);
        CHECK_EQ(out.version, fx.version);
        if (fx.bitrate != 0) {
            CHECK_EQ(out.bitrate, fx.bitrate);
        } else {
            CHECK(out.bitrate > 0);
        }

        // samples_per_frame follows the layer and MPEG version once probed.
        const size_t spf = (fx.layer == 2 || fx.version == micro_mp3::MP3_MPEG1) ? 1152 : 576;
        CHECK_EQ(dec.get_samples_per_frame(), spf);
        CHECK_EQ(dec.get_layer(), fx.layer);
        CHECK(dec.is_initialized());

        // Some audio actually came out.
        CHECK(out.pcm.size() > fx.channels * 1000U);
    }
    return true;
}

static bool test_chunked_invariance() {
    for (const Fixture& fx : FIXTURES) {
        DecodeOutput ref = reference_decode(fx.file);
        CHECK(!ref.errored);
        CHECK_EQ(ref.decode_errors, 0);
        CHECK(!ref.pcm.empty());

        std::vector<uint8_t> data = read_file(fx.file);
        CHECK(!data.empty());

        // chunk=1 is the most punishing path (one call per byte, exercising the
        // header slow-path and every partial-frame boundary). Restrict it to the
        // smallest fixture to keep the sanitized run quick.
        const bool tiny = (data.size() < 8000);
        const size_t chunks[] = {tiny ? 1U : 17U, 509U, 4096U};
        for (size_t chunk : chunks) {
            Mp3Decoder dec;
            DecodeOutput out = decode_stream(dec, data.data(), data.size(), chunk);
            if (out.errored || out.decode_errors != 0 || !outputs_equal(ref, out)) {
                std::printf("    mismatch: %s chunk=%zu (errored=%d derr=%zu, ref %zu vs %zu)\n",
                            fx.file, chunk, out.errored ? 1 : 0, out.decode_errors, ref.pcm.size(),
                            out.pcm.size());
                return false;
            }
        }

        // A caller that polls for output while its input arrives (a call with
        // no input between the pieces) gets the same output: an empty call
        // decides nothing a later piece could contradict
        for (size_t chunk : {static_cast<size_t>(1), static_cast<size_t>(97)}) {
            const DecodeOutput polled = decode_with_empty_polls(data, chunk);
            if (polled.errored || polled.info_ready_events != 1 || polled.pcm != ref.pcm) {
                std::printf("    polled mismatch: %s chunk=%zu (errored=%d ready=%zu, ref %zu vs "
                            "%zu)\n",
                            fx.file, chunk, polled.errored ? 1 : 0, polled.info_ready_events,
                            ref.pcm.size(), polled.pcm.size());
                return false;
            }
        }
    }
    return true;
}

static bool test_decode_accuracy() {
    // Verify the recovered tone sits at the encoded frequency in each channel,
    // dominates the other channel's tone (catching a channel swap) and a sweep
    // of decoy frequencies (catching a gross DSP regression), with a plausible
    // amplitude (catching silence or garbage).
    struct ToneCase {
        const char* file;
        uint32_t sample_rate;
        uint8_t channels;
        double tone[2];  // expected tone per channel
    };
    const ToneCase cases[] = {
        {"sine_stereo_44100.mp3", 44100, 2, {500.0, 1700.0}},
        {"sine_mono_44100.mp3", 44100, 1, {600.0, 0.0}},
        {"sine_stereo_22050.mp3", 22050, 2, {400.0, 1500.0}},
        {"sine_mono_24000_8kbps.mp3", 24000, 1, {440.0, 0.0}},
#ifdef MICRO_MP3_FREE_FORMAT
        {"sine_stereo_44100_free.mp3", 44100, 2, {500.0, 1700.0}},
        {"sine_mono_22050_free.mp3", 22050, 1, {440.0, 0.0}},
        {"sine_mono_44100_free16.mp3", 44100, 1, {600.0, 0.0}},
        {"sine_stereo_32000_free640.mp3", 32000, 2, {500.0, 1700.0}},
#endif
#ifdef MICRO_MP3_LAYER12
        {"sine_stereo_44100_l2.mp2", 44100, 2, {500.0, 1700.0}},
        {"sine_mono_24000_l2.mp2", 24000, 1, {440.0, 0.0}},
        {"sine_stereo_44100_l2_64k.mp2", 44100, 2, {500.0, 1700.0}},
#endif
    };
    const double decoys[] = {120.0, 250.0, 1000.0, 2500.0, 3500.0};

    for (const ToneCase& c : cases) {
        DecodeOutput out = reference_decode(c.file);
        CHECK(!out.errored);
        CHECK_EQ(out.channels, c.channels);

        const size_t frames = out.pcm.size() / c.channels;
        CHECK(frames > 24000);
        // Analyze a steady-state window away from the stream edges.
        const size_t start = 4096;
        const size_t n = 16384;
        CHECK(start + n <= frames);

        for (uint8_t ch = 0; ch < c.channels; ch++) {
            const int16_t* base = out.pcm.data() + start * c.channels;
            const double expected = c.tone[ch];
            const double p_expected =
                goertzel_power(base, n, c.channels, ch, expected, c.sample_rate);

            // RMS guards against silence or garbage. The ffmpeg sine source is
            // ~0.12 full-scale, so a clean tone decodes to ~2750 RMS; a floor of
            // 1000 clears that comfortably while still rejecting near-silence.
            double sumsq = 0.0;
            for (size_t i = 0; i < n; i++) {
                const double s = base[ch + i * c.channels];
                sumsq += s * s;
            }
            const double rms = std::sqrt(sumsq / static_cast<double>(n));
            if (rms < 1000.0 || rms > 32768.0) {
                std::printf("    %s ch%u: implausible RMS %.0f\n", c.file, ch, rms);
                return false;
            }

            // The expected tone must dominate every decoy by a wide margin.
            for (double f : decoys) {
                if (std::abs(f - expected) < 50.0) {
                    continue;  // skip decoys too close to the real tone
                }
                const double pf = goertzel_power(base, n, c.channels, ch, f, c.sample_rate);
                if (p_expected < 20.0 * pf) {
                    std::printf("    %s ch%u: tone %.0f power %.3g not >> decoy %.0f power %.3g\n",
                                c.file, ch, expected, p_expected, f, pf);
                    return false;
                }
            }

            // For stereo, the other channel's tone must be far weaker here.
            if (c.channels == 2) {
                const double other = c.tone[1 - ch];
                const double p_other =
                    goertzel_power(base, n, c.channels, ch, other, c.sample_rate);
                if (p_expected < 20.0 * p_other) {
                    std::printf("    %s ch%u: tone %.0f (%.3g) not >> other %.0f (%.3g) "
                                "-- channel swap?\n",
                                c.file, ch, expected, p_expected, other, p_other);
                    return false;
                }
            }
        }
    }
    return true;
}

static bool test_reset_reuse() {
    // Decode stream A, reset, decode a very different stream B (different rate,
    // channel count and MPEG version) on the same decoder; both must match a
    // fresh decode bit for bit. reset() keeps the decoder's memory and its
    // equalizer preset, then decodes as a new decoder with that preset would.
    DecodeOutput ref_a = reference_decode("sine_stereo_44100.mp3");
    DecodeOutput ref_b = reference_decode("sine_mono_8000.mp3");
    CHECK(!ref_a.errored);
    CHECK(!ref_b.errored);

    std::vector<uint8_t> data_a = read_file("sine_stereo_44100.mp3");
    std::vector<uint8_t> data_b = read_file("sine_mono_8000.mp3");
    CHECK(!data_a.empty());
    CHECK(!data_b.empty());

    Mp3Decoder dec;
    DecodeOutput a = decode_stream(dec, data_a.data(), data_a.size());
    CHECK(outputs_equal(ref_a, a));

    dec.reset();
    CHECK(dec.is_initialized());
    CHECK_EQ(dec.get_sample_rate(), 0);
    CHECK_EQ(dec.get_channels(), 0);
    CHECK_EQ(dec.get_samples_per_frame(), 0);
    CHECK_EQ(dec.get_layer(), 0);

    DecodeOutput b = decode_stream(dec, data_b.data(), data_b.size());
    CHECK(outputs_equal(ref_b, b));

    // The preset survives a reset; stream A again with it matches a new decoder
    // set to the same preset
    Mp3Decoder dec_eq;
    dec_eq.set_equalizer(micro_mp3::MP3_EQ_BASS_BOOST);
    DecodeOutput ref_a_eq = decode_stream(dec_eq, data_a.data(), data_a.size());
    CHECK(!ref_a_eq.errored);
    CHECK(!outputs_equal(ref_a, ref_a_eq));

    dec.set_equalizer(micro_mp3::MP3_EQ_BASS_BOOST);
    dec.reset();
    CHECK_EQ(dec.get_equalizer(), micro_mp3::MP3_EQ_BASS_BOOST);
    DecodeOutput a_eq = decode_stream(dec, data_a.data(), data_a.size());
    CHECK(outputs_equal(ref_a_eq, a_eq));
    return true;
}

static bool test_error_contract() {
    std::vector<uint8_t> data = read_file("sine_stereo_44100.mp3");
    CHECK(!data.empty());

    std::vector<int16_t> buf(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
    uint8_t* out_ptr = reinterpret_cast<uint8_t*>(buf.data());
    const size_t out_size = buf.size() * sizeof(int16_t);

    // Poison value pre-loaded into the out-params so we can prove the decoder
    // zeroed them even on the early-return error paths.
    const size_t kPoison = 123;

    // Null input with bytes and null output are rejected outright, with nothing
    // consumed.
    {
        Mp3Decoder dec;
        size_t consumed = kPoison;
        size_t samples = kPoison;
        Mp3Result r = dec.decode(nullptr, 16, out_ptr, out_size, consumed, samples);
        CHECK_EQ(r, micro_mp3::MP3_INPUT_INVALID);
        CHECK_EQ(consumed, 0);
        CHECK_EQ(samples, 0);
    }
    // A null input with no bytes is valid ("no new bytes"): before the probe it
    // simply needs more data.
    {
        Mp3Decoder dec;
        size_t consumed = kPoison;
        size_t samples = kPoison;
        Mp3Result r = dec.decode(nullptr, 0, out_ptr, out_size, consumed, samples);
        CHECK_EQ(r, micro_mp3::MP3_NEED_MORE_DATA);
        CHECK_EQ(consumed, 0);
        CHECK_EQ(samples, 0);
    }
    {
        Mp3Decoder dec;
        size_t consumed = kPoison;
        size_t samples = kPoison;
        Mp3Result r = dec.decode(data.data(), data.size(), nullptr, out_size, consumed, samples);
        CHECK_EQ(r, micro_mp3::MP3_INPUT_INVALID);
        CHECK_EQ(consumed, 0);
        CHECK_EQ(samples, 0);
    }

    // Drive one decoder past the header probe, then exercise the post-probe
    // contract: an undersized output buffer and an empty input.
    {
        Mp3Decoder dec;
        size_t off = 0;
        size_t consumed = 0;
        size_t samples = 0;
        Mp3Result r = micro_mp3::MP3_OK;
        bool probed = false;
        for (int i = 0; i < 1000 && !probed; i++) {
            r = dec.decode(data.data() + off, data.size() - off, out_ptr, out_size, consumed,
                           samples);
            off += consumed;
            CHECK(r >= 0);
            probed = (r == micro_mp3::MP3_STREAM_INFO_READY);
        }
        CHECK(probed);

        // Output buffer below the minimum (one stereo frame, 4 bytes) is
        // rejected, consuming nothing and zeroing both out-params.
        consumed = kPoison;
        samples = kPoison;
        r = dec.decode(data.data() + off, data.size() - off, out_ptr, (2 * 2) - 1, consumed,
                       samples);
        CHECK_EQ(r, micro_mp3::MP3_OUTPUT_BUFFER_TOO_SMALL);
        CHECK_EQ(consumed, 0);
        CHECK_EQ(samples, 0);

        // Empty input with nothing buffered is the EOS signal: MP3_OK, no output.
        consumed = kPoison;
        samples = kPoison;
        r = dec.decode(data.data() + off, 0, out_ptr, out_size, consumed, samples);
        CHECK_EQ(r, micro_mp3::MP3_OK);
        CHECK_EQ(consumed, 0);
        CHECK_EQ(samples, 0);

        // So is a null input with no bytes.
        consumed = kPoison;
        samples = kPoison;
        r = dec.decode(nullptr, 0, out_ptr, out_size, consumed, samples);
        CHECK_EQ(r, micro_mp3::MP3_OK);
        CHECK_EQ(consumed, 0);
        CHECK_EQ(samples, 0);
        CHECK_EQ(dec.get_pending_samples(), 0);
    }
    return true;
}

// Parse just enough of an MP3 frame header to return its total length, or 0 if
// `data` does not start at a valid Layer III frame. Mirrors the wrapper's own
// header parser; used by the corrupt-frame test to walk frame boundaries.
static size_t frame_length_at(const uint8_t* data, size_t len) {
    if (len < 4 || data[0] != 0xFF || (data[1] & 0xE0) != 0xE0) {
        return 0;
    }
    const uint8_t version_bits = (data[1] >> 3) & 0x03;
    const uint8_t layer_bits = (data[1] >> 1) & 0x03;
    if (version_bits == 0x01 || layer_bits != 0x01) {
        return 0;
    }
    const uint8_t bitrate_index = (data[2] >> 4) & 0x0F;
    const uint8_t samplerate_index = (data[2] >> 2) & 0x03;
    const uint8_t padding = (data[2] >> 1) & 0x01;
    if (bitrate_index == 0 || bitrate_index == 0x0F || samplerate_index == 0x03) {
        return 0;
    }
    static const uint16_t kBitMpeg1[15] = {0,   32,  40,  48,  56,  64,  80, 96,
                                           112, 128, 160, 192, 224, 256, 320};
    static const uint16_t kBitMpeg2[15] = {0,  8,  16, 24,  32,  40,  48, 56,
                                           64, 80, 96, 112, 128, 144, 160};
    static const uint16_t kRateMpeg1[3] = {44100, 48000, 32000};
    static const uint16_t kRateMpeg2[3] = {22050, 24000, 16000};
    static const uint16_t kRateMpeg25[3] = {11025, 12000, 8000};
    uint32_t bitrate = 0;
    uint32_t rate = 0;
    bool mpeg1 = false;
    if (version_bits == 0x03) {
        bitrate = kBitMpeg1[bitrate_index];
        rate = kRateMpeg1[samplerate_index];
        mpeg1 = true;
    } else if (version_bits == 0x02) {
        bitrate = kBitMpeg2[bitrate_index];
        rate = kRateMpeg2[samplerate_index];
    } else {
        bitrate = kBitMpeg2[bitrate_index];
        rate = kRateMpeg25[samplerate_index];
    }
    if (bitrate == 0 || rate == 0) {
        return 0;
    }
    const uint32_t coeff = mpeg1 ? 144 : 72;
    return (coeff * bitrate * 1000) / rate + padding;
}

// decode() accepts any output buffer that holds one frame (channels * 2 bytes)
// and rejects one byte below it. get_min_output_buffer_bytes() still reports
// the whole-frame worst case, which is the recommended size.
static bool test_per_stream_output_buffer() {
    struct Case {
        const char* file;
        size_t expected_min_bytes;  // channels * 2
    };
    const Case cases[] = {
        {"sine_stereo_44100.mp3", 2 * sizeof(int16_t)},  // MPEG1 stereo   = 4
        {"sine_mono_44100.mp3", 1 * sizeof(int16_t)},    // MPEG1 mono     = 2
        {"sine_mono_8000.mp3", 1 * sizeof(int16_t)},     // MPEG2.5 mono   = 2
        {"sine_stereo_22050.mp3", 2 * sizeof(int16_t)},  // MPEG2 stereo   = 4
    };

    for (const Case& c : cases) {
        std::vector<uint8_t> data = read_file(c.file);
        CHECK(!data.empty());

        Mp3Decoder dec;

        // The reported size is the recommended worst case, regardless of stream.
        CHECK_EQ(dec.get_min_output_buffer_bytes(), micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES);

        // Drive past the header probe with a worst-case buffer.
        std::vector<int16_t> probe_buf(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
        uint8_t* probe_ptr = reinterpret_cast<uint8_t*>(probe_buf.data());
        const size_t probe_size = probe_buf.size() * sizeof(int16_t);

        size_t off = 0;
        size_t consumed = 0;
        size_t samples = 0;
        Mp3Result r = micro_mp3::MP3_OK;
        bool probed = false;
        for (int i = 0; i < 1000 && !probed; i++) {
            r = dec.decode(data.data() + off, data.size() - off, probe_ptr, probe_size, consumed,
                           samples);
            off += consumed;
            CHECK(r >= 0);
            probed = (r == micro_mp3::MP3_STREAM_INFO_READY);
        }
        CHECK(probed);

        // The recommended size does not change after probing.
        CHECK_EQ(dec.get_min_output_buffer_bytes(), micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES);

        const size_t min_bytes = dec.get_channels() * sizeof(int16_t);
        CHECK_EQ(min_bytes, c.expected_min_bytes);

        // One byte below a frame is rejected, nothing consumed. Sized exactly,
        // so ASan traps any write past it.
        std::vector<int16_t> tight(min_bytes / sizeof(int16_t));
        uint8_t* tight_ptr = reinterpret_cast<uint8_t*>(tight.data());
        {
            size_t c2 = 123;
            size_t s2 = 123;
            r = dec.decode(data.data() + off, data.size() - off, tight_ptr, min_bytes - 1, c2, s2);
            CHECK_EQ(r, micro_mp3::MP3_OUTPUT_BUFFER_TOO_SMALL);
            CHECK_EQ(c2, 0);
            CHECK_EQ(s2, 0);
        }

        // A buffer of exactly one frame decodes the rest of the stream without
        // ever reporting TOO_SMALL, one frame at most per call, and yields real
        // PCM.
        size_t total_samples = 0;
        const size_t max_calls = 64 * (data.size() + 1024);
        for (size_t calls = 0; calls < max_calls; calls++) {
            const size_t avail = data.size() - off;
            r = dec.decode(avail > 0 ? data.data() + off : nullptr, avail, tight_ptr, min_bytes,
                           consumed, samples);
            CHECK(r != micro_mp3::MP3_OUTPUT_BUFFER_TOO_SMALL);
            CHECK(r >= 0 || r == micro_mp3::MP3_DECODE_ERROR);  // recoverable at worst
            CHECK(samples <= 1);
            off += consumed;
            total_samples += samples;
            if (consumed == 0 && samples == 0) {
                break;  // no forward progress: end of stream
            }
        }
        CHECK_EQ(off, data.size());
        CHECK_EQ(dec.get_pending_samples(), 0);
        CHECK(total_samples > 0);
    }
    return true;
}

// A mid-stream change in sample rate, channel count, or MPEG version is surfaced
// as MP3_STREAM_INFO_CHANGED (recoverable, no PCM, accessors updated) instead of
// feeding new-format audio into a pipeline set up for the old format.
// Concatenating a stereo MPEG1 stream and a mono MPEG2.5 stream changes all three
// at the seam. Both streams carry their own Info header, so the boundary exercises
// two things: clearing the first stream's gapless trim state (which would
// otherwise silence the second), and re-detecting the second stream's own Info
// header so its leading frame is skipped and its delay/padding trimmed. The
// decoder reports the change once; a re-call decodes the new-format frames, and
// the post-change PCM count matches a standalone gapless decode of stream 2.
static bool test_stream_info_change() {
    std::vector<uint8_t> first = read_file("sine_stereo_44100.mp3");  // MPEG1 stereo 44100, Info
    std::vector<uint8_t> second = read_file("sine_mono_8000.mp3");    // MPEG2.5 mono 8000, Info
    CHECK(!first.empty());
    CHECK(!second.empty());
    std::vector<uint8_t> combined = first;
    combined.insert(combined.end(), second.begin(), second.end());

    // Standalone gapless decode of the second stream recovers its exact tone
    // length; the post-change PCM below must match it.
    DecodeOutput ref_second = reference_decode("sine_mono_8000.mp3");
    CHECK(!ref_second.errored);
    const size_t ref_second_samples = ref_second.pcm.size();  // mono: one sample per channel

    Mp3Decoder dec;
    std::vector<int16_t> buf(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
    uint8_t* out = reinterpret_cast<uint8_t*>(buf.data());
    const size_t out_size = buf.size() * sizeof(int16_t);

    bool saw_probe = false;
    size_t change_events = 0;
    uint32_t rate_before = 0;
    uint32_t rate_after = 0;
    uint8_t ch_before = 0;
    uint8_t ch_after = 0;
    Mp3Version ver_before = micro_mp3::MP3_MPEG1;
    Mp3Version ver_after = micro_mp3::MP3_MPEG1;
    size_t before_samples = 0;
    size_t after_samples = 0;

    size_t off = 0;
    const size_t max_calls = 64 * (combined.size() + 1024);
    for (size_t calls = 0; calls < max_calls; calls++) {
        size_t consumed = 0;
        size_t samples = 0;
        Mp3Result r = dec.decode(combined.data() + off, combined.size() - off, out, out_size,
                                 consumed, samples);

        if (r == micro_mp3::MP3_STREAM_INFO_READY) {
            saw_probe = true;
            rate_before = dec.get_sample_rate();
            ch_before = dec.get_channels();
            ver_before = dec.get_version();
            off += consumed;
            continue;
        }
        if (r == micro_mp3::MP3_STREAM_INFO_CHANGED) {
            // Recoverable: no PCM emitted, accessors now hold the new format.
            CHECK_EQ(samples, 0);
            change_events++;
            rate_after = dec.get_sample_rate();
            ch_after = dec.get_channels();
            ver_after = dec.get_version();
            off += consumed;  // 0 on the direct path, or bytes buffered this call
            continue;         // re-call decodes the new-format frame
        }
        if (r == micro_mp3::MP3_DECODE_ERROR) {
            off += consumed;
            continue;
        }
        CHECK(r >= 0);
        off += consumed;
        if (samples > 0) {
            if (change_events == 0) {
                before_samples += samples;
            } else {
                after_samples += samples;
            }
        }
        if (consumed == 0 && samples == 0) {
            break;  // offered all remaining input with no progress: end of stream
        }
    }

    CHECK(saw_probe);
    CHECK_EQ(change_events, 1u);  // exactly one transition, at the seam
    CHECK_EQ(ch_before, 2);
    CHECK_EQ(ch_after, 1);
    CHECK_EQ(rate_before, 44100u);
    CHECK_EQ(rate_after, 8000u);
    CHECK_EQ(ver_before, micro_mp3::MP3_MPEG1);
    CHECK_EQ(ver_after, micro_mp3::MP3_MPEG2_5);
    CHECK(before_samples > 0);  // audio decoded before the change
    CHECK(after_samples > 0);   // audio resumed after recovering from the change
    // The second stream's own Info header was re-detected: its leading frame was
    // skipped and its gapless trim applied, recovering exactly the standalone count.
    CHECK_EQ(after_samples, ref_second_samples);
    return true;
}

static bool test_corrupt_frame_recovery() {
    DecodeOutput ref = reference_decode("sine_stereo_44100.mp3");
    CHECK(!ref.errored);
    CHECK_EQ(ref.decode_errors, 0);
    CHECK(!ref.pcm.empty());

    std::vector<uint8_t> data = read_file("sine_stereo_44100.mp3");
    CHECK(!data.empty());

    // Walk frame boundaries (no ID3 in the fixtures, so the first frame is at 0).
    std::vector<size_t> starts;
    for (size_t pos = 0; pos + 4 <= data.size();) {
        size_t flen = frame_length_at(data.data() + pos, data.size() - pos);
        if (flen < 4) {
            break;
        }
        starts.push_back(pos);
        pos += flen;
    }
    CHECK(starts.size() > 10);

    // Corrupt the side information of a frame ~60% through the stream (the bytes
    // just after the 4-byte header) while leaving its header and the next
    // frame's header intact. A garbled side-info field makes the OpenCore
    // decoder reject the frame, so the wrapper reports a recoverable
    // MP3_DECODE_ERROR, skips it, and resyncs on the next frame.
    const size_t k = starts.size() * 6 / 10;
    CHECK(k + 1 < starts.size());
    for (size_t i = starts[k] + 4; i < starts[k] + 14; i++) {
        data[i] ^= 0xFF;
    }

    Mp3Decoder dec;
    DecodeOutput out = decode_stream(dec, data.data(), data.size());

    // The stream survives: no fatal error, header parsed, and the corruption was
    // reported as recoverable, not fatal.
    CHECK(!out.errored);
    CHECK(out.header_ready);
    CHECK(out.decode_errors >= 1);
    CHECK_EQ(out.sample_rate, ref.sample_rate);
    CHECK_EQ(out.channels, ref.channels);

    // Most of the audio still decodes, and the prefix well before the damage is
    // bit-identical to the clean decode.
    CHECK(out.pcm.size() >= ref.pcm.size() * 8 / 10);
    const size_t prefix = ref.pcm.size() / 4;
    for (size_t i = 0; i < prefix; i++) {
        CHECK_EQ(out.pcm[i], ref.pcm[i]);
    }
    return true;
}

// An 8 kbps MPEG2 stereo frame at 24 kHz is 24 bytes: header (4), CRC (2), side
// info (17) and one byte of main data. getNbits()'s 4-byte prefetch reads 2
// bytes past it. Such frames are valid and must decode, without that read:
// here the last one ends the allocation and is decoded zero-copy by the direct
// path, so ASan reports it if pvmp3_framedecoder() stops padding the frame.
// Reproducer: tests/fuzz/crashes/sideinfo-overread-decode_direct.bin.
static bool test_sideinfo_overread_guard() {
    const std::vector<uint8_t> file = read_file("noise_stereo_24000_crc.mp3");
    const size_t tiny = 24;
    CHECK(file.size() > tiny);
    const size_t last = file.size() - tiny;
    CHECK_EQ(frame_length_at(file.data() + last, tiny), tiny);

    std::unique_ptr<uint8_t[]> exact(new uint8_t[file.size()]);
    std::memcpy(exact.get(), file.data(), file.size());
    Mp3Decoder whole_dec;
    const DecodeOutput whole = decode_stream(whole_dec, exact.get(), file.size());
    CHECK(!whole.errored);
    CHECK_EQ(whole.decode_errors, 0);
    CHECK_EQ(whole.pcm.size(), 2 * 2400);

    // Fed in pieces, the frame is decoded from the internal buffer
    for (size_t chunk : {static_cast<size_t>(1), static_cast<size_t>(20)}) {
        Mp3Decoder dec;
        const DecodeOutput chunked = decode_stream(dec, file.data(), file.size(), chunk);
        CHECK_EQ(chunked.decode_errors, 0);
        CHECK(outputs_equal(whole, chunked));
    }

    // The same frame without its CRC, and two more bytes at the end instead,
    // leaves room for the prefetch. It must decode to the same samples.
    std::vector<uint8_t> no_crc = file;
    no_crc[last + 1] |= 0x01;
    no_crc.erase(no_crc.begin() + static_cast<std::ptrdiff_t>(last) + 4,
                 no_crc.begin() + static_cast<std::ptrdiff_t>(last) + 6);
    no_crc.insert(no_crc.end(), 2, 0);
    Mp3Decoder no_crc_dec;
    const DecodeOutput plain = decode_stream(no_crc_dec, no_crc.data(), no_crc.size());
    CHECK_EQ(plain.decode_errors, 0);
    CHECK(plain.pcm == whole.pcm);
    return true;
}

static bool test_leading_garbage_resync() {
    DecodeOutput ref = reference_decode("sine_stereo_44100.mp3");
    CHECK(!ref.errored);

    std::vector<uint8_t> file = read_file("sine_stereo_44100.mp3");
    CHECK(!file.empty());

    // Each prefix is non-decodable junk the decoder must skip before resyncing
    // on the real first frame. The 0xFF run is the adversarial case: every byte
    // pair passes the 11-bit sync test but fails full header validation (the
    // path hardened against an out-of-bounds read found by ASan fuzzing).
    std::vector<std::vector<uint8_t>> prefixes = {
        std::vector<uint8_t>(30, 0x00),
        std::vector<uint8_t>(31, 0xFF),
        {0x00, 0x01, 0x02, 'j', 'u', 'n', 'k', 0xFF, 0x00, 0xFF, 0x10, 0x55, 0xAA, 0x7F},
    };

    for (const auto& prefix : prefixes) {
        std::vector<uint8_t> data = prefix;
        data.insert(data.end(), file.begin(), file.end());

        Mp3Decoder dec;
        DecodeOutput out = decode_stream(dec, data.data(), data.size());
        if (out.errored || !outputs_equal(ref, out)) {
            std::printf("    resync failed for prefix size %zu (errored=%d, %zu vs %zu samples)\n",
                        prefix.size(), out.errored ? 1 : 0, out.pcm.size(), ref.pcm.size());
            return false;
        }
    }
    return true;
}

// Stream format events seen while decoding: what a caller that cannot change
// format once audio starts needs to know
struct FormatEvents {
    size_t ready_events{0};    // MP3_STREAM_INFO_READY returns
    size_t changed_events{0};  // MP3_STREAM_INFO_CHANGED returns
    uint32_t sample_rate{0};   // format reported with the first MP3_STREAM_INFO_READY
    uint8_t channels{0};
    Mp3Version version{micro_mp3::MP3_MPEG1};
    uint8_t layer{0};
    size_t samples{0};  // per channel, all output
    bool errored{false};
};

// Decode `data` in `chunk`-byte pieces, then drain with no input
static FormatEvents decode_format_events(const uint8_t* data, size_t len, size_t chunk) {
    FormatEvents ev;
    Mp3Decoder dec;
    std::vector<int16_t> buf(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
    size_t off = 0;
    for (size_t calls = 0; calls < 64 * (len + 1024); calls++) {
        const size_t avail = std::min(chunk, len - off);
        size_t consumed = 0;
        size_t samples = 0;
        Mp3Result r = dec.decode(avail > 0 ? data + off : nullptr, avail,
                                 reinterpret_cast<uint8_t*>(buf.data()),
                                 buf.size() * sizeof(int16_t), consumed, samples);
        off += consumed;
        if (r == micro_mp3::MP3_STREAM_INFO_READY) {
            if (ev.ready_events++ == 0) {
                ev.sample_rate = dec.get_sample_rate();
                ev.channels = dec.get_channels();
                ev.version = dec.get_version();
                ev.layer = dec.get_layer();
            }
            continue;
        }
        if (r == micro_mp3::MP3_STREAM_INFO_CHANGED) {
            ev.changed_events++;
            continue;
        }
        if (r == micro_mp3::MP3_DECODE_ERROR) {
            continue;  // A frame cut at the start lacks its bit reservoir
        }
        if (r < 0) {
            ev.errored = true;
            return ev;
        }
        ev.samples += samples;
        if (avail == 0 && consumed == 0 && samples == 0) {
            return ev;
        }
    }
    ev.errored = true;
    return ev;
}

// Junk that looks like a frame header must not start the stream or change its
// format unless the header after its frame confirms it. A fake MPEG-2 Layer
// III 22.05 kHz mono header with a silent body, before a 44.1 kHz stereo
// stream cut mid-frame, would otherwise be reported as the stream's format and
// decoded into a frame of audio, followed by a format change. A frame in a new
// format that ends the input has nothing to confirm it and is not taken.
static bool test_format_confirmation() {
    std::vector<uint8_t> file = read_file("sine_stereo_44100_noxing.mp3");
    CHECK(!file.empty());

    // Cut halfway into the 11th frame
    size_t cut = 0;
    for (int i = 0; i < 10; i++) {
        const size_t len = frame_length_at(file.data() + cut, file.size() - cut);
        CHECK(len > 0);
        cut += len;
    }
    cut += frame_length_at(file.data() + cut, file.size() - cut) / 2;
    const std::vector<uint8_t> tail(file.begin() + static_cast<std::ptrdiff_t>(cut), file.end());
    Mp3Decoder ref_dec;
    DecodeOutput ref = decode_stream(ref_dec, tail.data(), tail.size());
    CHECK(!ref.errored);
    CHECK(!ref.pcm.empty());

    // MPEG-2 Layer III, 64 kbps, 22.05 kHz, mono: a 208-byte frame
    std::vector<uint8_t> data = {0xFF, 0xF3, 0x80, 0xC0};
    CHECK_EQ(frame_length_at(data.data(), data.size()), 208);
    data.resize(208, 0x00);
    data.insert(data.end(), tail.begin(), tail.end());

    for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97), static_cast<size_t>(4096)}) {
        const FormatEvents ev = decode_format_events(data.data(), data.size(), chunk);
        CHECK(!ev.errored);
        CHECK_EQ(ev.ready_events, 1);
        CHECK_EQ(ev.changed_events, 0);
        CHECK_EQ(ev.sample_rate, 44100);
        CHECK_EQ(ev.channels, 2);

        Mp3Decoder dec;
        DecodeOutput out = decode_stream(dec, data.data(), data.size(), chunk);
        CHECK(!out.errored);
        CHECK(outputs_equal(out, ref));
    }

    // One frame of a new format at the end of the input: no format change, and
    // the first stream decodes as it does alone
    std::vector<uint8_t> mono = read_file("sine_mono_8000.mp3");
    CHECK(!mono.empty());
    const size_t info_len = frame_length_at(mono.data(), mono.size());
    const size_t audio_len = frame_length_at(mono.data() + info_len, mono.size() - info_len);
    CHECK(info_len > 0 && audio_len > 0);
    std::vector<uint8_t> combined = file;
    combined.insert(combined.end(), mono.begin() + static_cast<std::ptrdiff_t>(info_len),
                    mono.begin() + static_cast<std::ptrdiff_t>(info_len + audio_len));
    DecodeOutput whole = reference_decode("sine_stereo_44100_noxing.mp3");
    CHECK(!whole.errored);
    for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
        const FormatEvents ev = decode_format_events(combined.data(), combined.size(), chunk);
        CHECK(!ev.errored);
        CHECK_EQ(ev.changed_events, 0);

        Mp3Decoder dec;
        DecodeOutput out = decode_stream(dec, combined.data(), combined.size(), chunk);
        CHECK(!out.errored);
        CHECK(outputs_equal(out, whole));
    }

    // The same frame with only 2 of the 4 bytes after it: the decoder waits for
    // the others, and reads nothing past the input
    {
        const auto mono_at = [&](size_t pos) {
            return mono.begin() + static_cast<std::ptrdiff_t>(pos);
        };
        const size_t piece_len = audio_len + 2;
        const std::vector<uint8_t> piece(mono_at(info_len), mono_at(info_len + piece_len));
        const std::vector<uint8_t> rest(mono_at(info_len + piece_len), mono.end());
        std::vector<int16_t> buf(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
        Mp3Decoder dec;
        CHECK(!decode_stream(dec, file.data(), file.size()).errored);
        size_t consumed = 0;
        size_t samples = 0;
        const auto decode = [&](const std::vector<uint8_t>& in, size_t pos) {
            return dec.decode(in.data() + pos, in.size() - pos,
                              reinterpret_cast<uint8_t*>(buf.data()), buf.size() * sizeof(int16_t),
                              consumed, samples);
        };
        CHECK_EQ(decode(piece, 0), micro_mp3::MP3_NEED_MORE_DATA);
        CHECK_EQ(consumed, piece.size());
        CHECK_EQ(decode(rest, 0), micro_mp3::MP3_STREAM_INFO_CHANGED);
        CHECK_EQ(consumed, 2);
        CHECK_EQ(decode(rest, 2), micro_mp3::MP3_OK);
        CHECK(samples > 0);
    }

    // The fake header, then an ID3v2 tag holding two stereo frames, then a mono
    // stream. With small chunks the fake frame is buffered with the tag's start;
    // once the fake header is rejected the tag must still be skipped, not
    // searched for frames, so only the mono stream comes out, as with whole input.
    {
        const size_t first_len = frame_length_at(file.data(), file.size());
        const size_t two_len =
            first_len + frame_length_at(file.data() + first_len, file.size() - first_len);
        std::vector<uint8_t> tagged = {0xFF, 0xF3, 0x80, 0xC0, 'I', 'D', '3', 4, 0, 0};
        for (int shift = 21; shift >= 0; shift -= 7) {
            tagged.push_back(static_cast<uint8_t>((two_len >> shift) & 0x7F));  // syncsafe size
        }
        tagged.insert(tagged.end(), file.begin(),
                      file.begin() + static_cast<std::ptrdiff_t>(two_len));
        const std::vector<uint8_t> mono44 = read_file("sine_mono_44100.mp3");
        CHECK(!mono44.empty());
        tagged.insert(tagged.end(), mono44.begin(), mono44.end());
        const DecodeOutput mono_ref = reference_decode("sine_mono_44100.mp3");
        CHECK(!mono_ref.errored);
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(17)}) {
            const FormatEvents ev = decode_format_events(tagged.data(), tagged.size(), chunk);
            CHECK(!ev.errored);
            CHECK_EQ(ev.ready_events, 1);
            CHECK_EQ(ev.changed_events, 0);
            CHECK_EQ(ev.channels, 1);

            Mp3Decoder dec;
            DecodeOutput out = decode_stream(dec, tagged.data(), tagged.size(), chunk);
            CHECK(!out.errored);
            CHECK(outputs_equal(out, mono_ref));
        }
    }
    return true;
}

// A copy of a Layer III stream with every frame header's bitrate index set to 0
// (free format). The frames keep their lengths, so the decoder must measure
// them from the headers after them and decode the copy exactly as the original.
static std::vector<uint8_t> make_free_format_copy(const std::vector<uint8_t>& mp3) {
    std::vector<uint8_t> out = mp3;
    size_t pos = 0;
    while (pos < out.size()) {
        const size_t len = frame_length_at(out.data() + pos, out.size() - pos);
        if (len == 0 || pos + len > out.size()) {
            break;
        }
        out[pos + 2] &= 0x0F;
        pos += len;
    }
    return out;
}

// Start offsets of the frames of a Layer III stream with fixed-length
// frames (CBR, or free format once the first gap is known), from its headers
static std::vector<size_t> frame_starts(const std::vector<uint8_t>& mp3) {
    std::vector<size_t> starts;
    size_t pos = 0;
    while (pos + 4 <= mp3.size()) {
        const size_t len = frame_length_at(mp3.data() + pos, mp3.size() - pos);
        if (len == 0) {
            break;
        }
        starts.push_back(pos);
        pos += len;
    }
    return starts;
}

// Write a free-format header-like pattern (MPEG1 Layer III, 44.1 kHz)
static void put_free_pattern(std::vector<uint8_t>& data, size_t pos, uint8_t mode = 0x44) {
    data[pos] = 0xFF;
    data[pos + 1] = 0xFB;
    data[pos + 2] = 0x00;
    data[pos + 3] = mode;
}

#ifdef MICRO_MP3_FREE_FORMAT
// Decode `data`, a stereo stream, offered in pieces that end at the offsets in
// `ends` and at its end, with no empty calls until then
static std::vector<int16_t> feed_pieces(Mp3Decoder& dec, const std::vector<uint8_t>& data,
                                        std::vector<size_t> ends) {
    ends.push_back(data.size());
    ends.push_back(data.size());  // Then drain
    std::vector<int16_t> buf(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
    std::vector<int16_t> pcm;
    size_t pos = 0;
    for (size_t i = 0; i < ends.size(); i++) {
        const bool drain = i + 1 == ends.size();
        while (pos < ends[i] || drain) {
            size_t consumed = 0;
            size_t samples = 0;
            const Mp3Result result = dec.decode(drain ? nullptr : data.data() + pos, ends[i] - pos,
                                                reinterpret_cast<uint8_t*>(buf.data()),
                                                buf.size() * sizeof(int16_t), consumed, samples);
            pos += consumed;
            pcm.insert(pcm.end(), buf.data(), buf.data() + samples * 2);
            if (consumed == 0 && samples == 0 && result != micro_mp3::MP3_STREAM_INFO_READY) {
                break;
            }
        }
    }
    return pcm;
}

// Samples per channel that come out for one more piece of input, as far as the
// decoder gets without an empty call
static size_t samples_for_piece(Mp3Decoder& dec, const std::vector<uint8_t>& piece) {
    std::vector<int16_t> buf(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
    size_t total = 0;
    size_t pos = 0;
    while (pos < piece.size()) {
        size_t consumed = 0;
        size_t samples = 0;
        const Mp3Result result = dec.decode(piece.data() + pos, piece.size() - pos,
                                            reinterpret_cast<uint8_t*>(buf.data()),
                                            buf.size() * sizeof(int16_t), consumed, samples);
        pos += consumed;
        total += samples;
        if (consumed == 0 && samples == 0 && result != micro_mp3::MP3_STREAM_INFO_READY) {
            break;
        }
    }
    return total;
}

// Free-format streams (bitrate index 0): each frame's length is measured from
// the next header, once per stream, and the stream decodes like any other
static bool test_free_format() {
    const std::vector<uint8_t> noxing = read_file("sine_stereo_44100_noxing.mp3");
    CHECK(!noxing.empty());
    const std::vector<uint8_t> free_copy = make_free_format_copy(noxing);  // 417/418 bytes
    const std::vector<size_t> starts = frame_starts(noxing);
    CHECK(starts.size() > 20);
    const DecodeOutput noxing_ref = reference_decode("sine_stereo_44100_noxing.mp3");
    CHECK(!noxing_ref.errored);

    // A free-format copy of a standard stream decodes exactly as the original,
    // with the bitrate measured from the frame length, however the input
    // comes, empty calls between the pieces included
    {
        CHECK(free_copy != noxing);
        CHECK_EQ(free_copy[2] >> 4, 0);
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(1), static_cast<size_t>(97),
                             static_cast<size_t>(4096)}) {
            Mp3Decoder dec;
            DecodeOutput out = decode_stream(dec, free_copy.data(), free_copy.size(), chunk);
            if (out.errored || out.decode_errors != 0 || !outputs_equal(out, noxing_ref)) {
                std::printf("    free copy chunk=%zu: errored=%d derr=%zu, %zu vs %zu samples\n",
                            chunk, out.errored ? 1 : 0, out.decode_errors, out.pcm.size(),
                            noxing_ref.pcm.size());
                return false;
            }
            CHECK_EQ(out.bitrate, 128);
            CHECK_EQ(dec.get_bitrate(), 128);
            CHECK_EQ(out.info_bytes_consumed, 0);
        }
        for (size_t chunk : {static_cast<size_t>(1), static_cast<size_t>(97)}) {
            const DecodeOutput polled = decode_with_empty_polls(free_copy, chunk);
            CHECK(!polled.errored);
            CHECK_EQ(polled.info_ready_events, 1);
            CHECK(polled.pcm == noxing_ref.pcm);
        }
    }

    // Short free-format inputs: one frame has no next header to measure by,
    // and two show the length only once, which proves too little (a caller
    // polling between small pieces finds many a junk pair of header-like
    // patterns ending at the buffered end). Three frames and more decode whole.
    for (size_t frames = 1; frames <= 3; frames++) {
        const std::vector<uint8_t> part(
            free_copy.begin(), free_copy.begin() + static_cast<std::ptrdiff_t>(starts[frames]));
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
            const FormatEvents ev = decode_format_events(part.data(), part.size(), chunk);
            CHECK(!ev.errored);
            CHECK_EQ(ev.ready_events, frames > 2 ? 1 : 0);
            CHECK_EQ(ev.samples, frames > 2 ? frames * 1152 : 0);
        }
    }

    // Junk before a free-format stream's last two frames. The frame before the
    // junk ends on no header, but the two after it show that the stream goes on
    // at its known length, so nothing is lost.
    {
        std::vector<uint8_t> damaged = free_copy;
        const std::vector<uint8_t> junk = {0x11, 0x22, 0x33, 0x44, 0x55};
        damaged.insert(damaged.begin() + static_cast<std::ptrdiff_t>(starts[starts.size() - 2]),
                       junk.begin(), junk.end());
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(1), static_cast<size_t>(97)}) {
            Mp3Decoder dec;
            const DecodeOutput out = decode_stream(dec, damaged.data(), damaged.size(), chunk);
            CHECK(!out.errored);
            CHECK(outputs_equal(out, noxing_ref));
        }
    }

    // Damage costs a free-format stream what it costs a standard one: a header
    // destroyed in the middle, right after the start (the length is then
    // measured from later frames), or bytes missing from a frame
    for (size_t frame : {static_cast<size_t>(1), static_cast<size_t>(2), static_cast<size_t>(20)}) {
        for (bool cut : {false, true}) {
            const auto damage = [&](std::vector<uint8_t> data) {
                const auto at = data.begin() + static_cast<std::ptrdiff_t>(starts[frame]);
                if (cut) {
                    data.erase(at + 100, at + 137);
                } else {
                    *at = 0x00;
                }
                return data;
            };
            const std::vector<uint8_t> standard = damage(noxing);
            const std::vector<uint8_t> free = damage(free_copy);
            for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
                Mp3Decoder standard_dec;
                Mp3Decoder free_dec;
                const DecodeOutput want =
                    decode_stream(standard_dec, standard.data(), standard.size(), chunk);
                const DecodeOutput out = decode_stream(free_dec, free.data(), free.size(), chunk);
                CHECK(!want.errored);
                CHECK(!out.errored);
                // From the start on, the standard stream may begin a frame
                // earlier: its first frame needs only one good header after it
                const size_t slack = (frame < 3) ? 2 * 1152 * 2 : 0;
                if (out.pcm.size() + slack < want.pcm.size() || out.pcm.size() > want.pcm.size() ||
                    !std::equal(out.pcm.rbegin(), out.pcm.rbegin() + 20 * 1152 * 2,
                                want.pcm.rbegin())) {
                    std::printf("    damage at frame %zu cut=%d chunk=%zu: %zu vs %zu samples\n",
                                frame, cut ? 1 : 0, chunk, out.pcm.size(), want.pcm.size());
                    return false;
                }
            }
        }
    }

    // Audio is not held back longer than the input makes necessary. A frame
    // with bytes missing decodes at once if the two frames after it show that
    // the stream goes on at its length.
    {
        std::vector<uint8_t> data(free_copy.begin(),
                                  free_copy.begin() + static_cast<std::ptrdiff_t>(starts[13] + 4));
        const auto at = data.begin() + static_cast<std::ptrdiff_t>(starts[10]);
        data.erase(at + 100, at + 137);
        Mp3Decoder dec;
        CHECK(samples_for_piece(dec, data) >= 12 * 1152);
    }
    // And the first frames of a stream with longer ones decode in the call whose
    // input is enough to measure them
    {
        std::vector<uint8_t> second = read_file("sine_stereo_44100_free.mp3");  // 489/490
        CHECK(second.size() > 4000);
        second.erase(second.begin(), second.begin() + 489);  // Its Info frame gives no audio
        std::vector<uint8_t> data(free_copy.begin(),
                                  free_copy.begin() + static_cast<std::ptrdiff_t>(starts[10]));
        data.insert(data.end(), second.begin(), second.begin() + 100);
        const std::vector<uint8_t> rest(second.begin() + 100, second.begin() + 2700);
        Mp3Decoder dec;
        CHECK(samples_for_piece(dec, data) >= 9 * 1152);
        CHECK(samples_for_piece(dec, rest) > 0);
    }

    // The same for callers that poll between small pieces: junk before a frame
    // costs nothing, whatever part of the next frame a poll finds
    {
        std::vector<uint8_t> standard = noxing;
        std::vector<uint8_t> free = free_copy;
        for (std::vector<uint8_t>* data : {&standard, &free}) {
            data->insert(data->begin() + static_cast<std::ptrdiff_t>(starts[20]), 37, 0x5A);
        }
        for (size_t chunk = 1; chunk <= 16; chunk++) {
            const DecodeOutput out = decode_with_empty_polls(free, chunk);
            CHECK(!out.errored);
            CHECK(out.pcm == decode_with_empty_polls(standard, chunk).pcm);
        }
    }

    // Junk that looks like a free-format header of another format, before the
    // last frame: the end of the input decides
    {
        std::vector<uint8_t> data = free_copy;
        data.insert(data.begin() + static_cast<std::ptrdiff_t>(starts.back()), 44, 0x00);
        put_free_pattern(data, starts.back(), 0xC4);
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
            const FormatEvents ev = decode_format_events(data.data(), data.size(), chunk);
            CHECK(!ev.errored);
            CHECK_EQ(ev.changed_events, 0);
            CHECK_EQ(ev.samples, starts.size() * 1152);
        }
    }

    // Junk that looks like a standard frame of the stream's format is not
    // taken for one unless the header after it confirms it: here it would
    // swallow the real frame behind it
    {
        std::vector<uint8_t> data = free_copy;
        std::vector<uint8_t> junk(24, 0x11);
        std::copy_n(noxing.begin(), 4, junk.begin());
        data.insert(data.begin() + static_cast<std::ptrdiff_t>(starts[20]), junk.begin(),
                    junk.end());
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
            Mp3Decoder dec;
            const DecodeOutput out = decode_stream(dec, data.data(), data.size(), chunk);
            CHECK(!out.errored);
            CHECK(outputs_equal(out, noxing_ref));
        }
    }

    // Frames twice as long (padded with zeros), then the stream itself: two of
    // its frames end where one of the longer ones would, on a header
    {
        std::vector<uint8_t> longer;
        for (size_t i = 0; i + 1 < starts.size(); i++) {
            longer.insert(longer.end(), free_copy.begin() + static_cast<std::ptrdiff_t>(starts[i]),
                          free_copy.begin() + static_cast<std::ptrdiff_t>(starts[i + 1]));
            longer.resize(longer.size() + 418, 0x00);
        }
        std::vector<uint8_t> both = longer;
        both.insert(both.end(), free_copy.begin(), free_copy.end());
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
            const FormatEvents alone = decode_format_events(longer.data(), longer.size(), chunk);
            const FormatEvents out = decode_format_events(both.data(), both.size(), chunk);
            CHECK(alone.samples > 60 * 1152);
            CHECK_EQ(out.samples, alone.samples + starts.size() * 1152);
        }
    }

    // The length measured for one stream is not used for a later one of the
    // same format when a stream of another format came between
    {
        const std::vector<uint8_t> mono = read_file("sine_mono_44100_crc.mp3");
        const std::vector<uint8_t> second = read_file("sine_stereo_44100_free.mp3");  // 489/490
        CHECK(!mono.empty() && !second.empty());
        std::vector<uint8_t> data = free_copy;
        data.insert(data.end(), mono.begin(), mono.end());
        data.insert(data.end(), second.begin(), second.end());
        const FormatEvents whole = decode_format_events(data.data(), data.size(), SIZE_MAX);
        // A format change starts gapless trimming anew: the last stream's Info
        // frame trims it to the 88200 samples of its source
        CHECK_EQ(whole.samples,
                 (starts.size() * 1152) + 88200 +
                     decode_format_events(mono.data(), mono.size(), SIZE_MAX).samples);
        for (size_t chunk : {static_cast<size_t>(97), static_cast<size_t>(500)}) {
            const FormatEvents ev = decode_format_events(data.data(), data.size(), chunk);
            CHECK(!ev.errored);
            CHECK_EQ(ev.changed_events, 2);
            CHECK_EQ(ev.samples, whole.samples);
        }
    }

    // CRC-protected free format: a valid CRC decodes as the standard stream, a
    // wrong one (left over from the standard header) marks junk
    {
        const std::vector<uint8_t> file = read_file("sine_mono_44100_crc.mp3");
        CHECK(!file.empty());
        CHECK_EQ(file[1] & 0x01, 0);
        const std::vector<uint8_t> stale = make_free_format_copy(file);
        std::vector<uint8_t> valid = stale;
        const std::vector<size_t> crc_starts = frame_starts(file);
        CHECK(crc_starts.size() > 20);
        for (size_t start : crc_starts) {
            uint16_t crc = mpeg_crc16(valid, (start + 2) * 8, 16, 0xFFFF);
            crc = mpeg_crc16(valid, (start + 6) * 8, 17 * 8, crc);  // Mono side information
            valid[start + 4] = static_cast<uint8_t>(crc >> 8);
            valid[start + 5] = static_cast<uint8_t>(crc);
        }
        const DecodeOutput ref = reference_decode("sine_mono_44100_crc.mp3");
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
            Mp3Decoder dec;
            const DecodeOutput out = decode_stream(dec, valid.data(), valid.size(), chunk);
            CHECK(!out.errored);
            CHECK(outputs_equal(out, ref));
            CHECK_EQ(decode_format_events(stale.data(), stale.size(), chunk).ready_events, 0);
        }
    }

    // Evenly spaced patterns are junk if their side information is not valid,
    // and three with valid side information (silent frames) are if a header
    // that nothing confirms follows
    {
        std::vector<uint8_t> invalid(6000, 0xEE);
        for (size_t i = 0; i < 12; i++) {
            put_free_pattern(invalid, i * 200);
        }
        std::vector<uint8_t> broken(6000, 0x00);
        for (size_t i = 0; i < 3; i++) {
            put_free_pattern(broken, i * 100);
        }
        broken[300] = 0xFF;  // MPEG2 Layer III, 22.05 kHz
        broken[301] = 0xF3;
        broken[302] = 0x80;
        broken[303] = 0xC4;
        for (const std::vector<uint8_t>& junk : {invalid, broken}) {
            for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
                const FormatEvents ev = decode_format_events(junk.data(), junk.size(), chunk);
                CHECK(!ev.errored);
                CHECK_EQ(ev.ready_events, 0);
                CHECK_EQ(ev.samples, 0);
            }
        }
    }

    // Two whole frames are enough when the input buffer has no room for a third
    // header: from 2917 bytes together, here silent frames of 1458 bytes,
    // the first, the second or both with a padding byte
    for (int padded = 0; padded < 4; padded++) {
        std::vector<uint8_t> two;
        for (int frame : {1, 2}) {
            const bool pad = (padded & frame) != 0;
            const size_t start = two.size();
            two.resize(start + 1458 + (pad ? 1 : 0), 0x00);
            put_free_pattern(two, start);
            two[start + 2] = pad ? 0x02 : 0x00;
        }
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97), static_cast<size_t>(1)}) {
            const FormatEvents ev = decode_format_events(two.data(), two.size(), chunk);
            CHECK(!ev.errored);
            CHECK_EQ(ev.samples, (padded == 0) ? 0 : 2 * 1152);
        }
        // Bytes after them that are no tag cost the last frame, not both
        if (padded > 0) {
            two.push_back(0x00);
            CHECK_EQ(decode_format_events(two.data(), two.size(), SIZE_MAX).samples, 1152);
        }
    }

    // A header-like pattern in the second frame, past the input buffer's length:
    // seen only by a caller that offers more, it must not change the result
    {
        std::vector<uint8_t> data = read_file("sine_stereo_32000_free640.mp3");
        CHECK(data.size() > 8 * 2880);
        std::copy_n(data.begin(), 4, data.begin() + 2980);
        CHECK(2980 > micro_mp3::MP3_INPUT_BUFFER_SIZE);
        Mp3Decoder whole_dec;
        const DecodeOutput whole = decode_stream(whole_dec, data.data(), data.size());
        CHECK(!whole.errored);
        CHECK_EQ(whole.pcm.size(), 32000U * 2);
        Mp3Decoder dec;
        CHECK(outputs_equal(decode_stream(dec, data.data(), data.size(), 1000), whole));
    }

    // After a change to a standard stream of another format, its Info frame is
    // skipped and its only audio frame decodes like alone
    {
        const std::vector<uint8_t> file = read_file("sine_mono_44100.mp3");
        const std::vector<size_t> mono_starts = frame_starts(file);
        CHECK(mono_starts.size() > 2);
        const std::vector<uint8_t> mono(file.begin(),
                                        file.begin() + static_cast<std::ptrdiff_t>(mono_starts[2]));
        std::vector<uint8_t> both = free_copy;
        both.insert(both.end(), mono.begin(), mono.end());
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
            const size_t alone = decode_format_events(mono.data(), mono.size(), chunk).samples;
            CHECK(alone > 0);
            const FormatEvents ev = decode_format_events(both.data(), both.size(), chunk);
            CHECK(!ev.errored);
            CHECK_EQ(ev.changed_events, 1);
            CHECK_EQ(ev.samples, (starts.size() * 1152) + alone);
        }
    }

    // Two header-like patterns too far apart for a third in the input buffer:
    // only side information that fits together makes them a stream (as in
    // sine_stereo_32000_free640.mp3). Here the second frame's is junk.
    {
        std::vector<uint8_t> pair(6000, 0x00);
        for (size_t at : {static_cast<size_t>(0), static_cast<size_t>(2000)}) {
            pair[at] = 0xFF;
            pair[at + 1] = 0xFB;
            pair[at + 2] = 0x00;
            pair[at + 3] = 0x44;
        }
        std::fill(pair.begin() + 2004, pair.begin() + 2036, static_cast<uint8_t>(0xEE));
        const FormatEvents ev = decode_format_events(pair.data(), pair.size(), 509);
        CHECK(!ev.errored);
        CHECK_EQ(ev.ready_events, 0);
        CHECK_EQ(ev.samples, 0);
    }

    // A short input whose first header is free-format junk, before a
    // standard stream too short to fill the search: once the input ends, the
    // junk is dropped for the whole confirmed frame behind it
    {
        const std::vector<uint8_t> three(noxing.begin(),
                                         noxing.begin() + static_cast<std::ptrdiff_t>(starts[3]));
        Mp3Decoder ref_dec;
        const DecodeOutput ref = decode_stream(ref_dec, three.data(), three.size());
        CHECK(!ref.errored);
        CHECK_EQ(ref.pcm.size(), 3U * 1152 * 2);
        std::vector<uint8_t> data = {0x12, 0xFF, 0xFB, 0x00, 0x44, 0x55, 0x66};
        data.insert(data.end(), three.begin(), three.end());
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
            Mp3Decoder dec;
            const DecodeOutput out = decode_stream(dec, data.data(), data.size(), chunk);
            CHECK(!out.errored);
            CHECK(outputs_equal(out, ref));
        }
    }

    // A free-format stream, then one of another format: the change is
    // reported once and both streams decode whole, the second measured anew
    {
        const std::vector<uint8_t> stereo = read_file("sine_stereo_44100_free.mp3");
        const std::vector<uint8_t> mono = read_file("sine_mono_22050_free.mp3");
        CHECK(!stereo.empty() && !mono.empty());
        const DecodeOutput stereo_ref = reference_decode("sine_stereo_44100_free.mp3");
        const DecodeOutput mono_ref = reference_decode("sine_mono_22050_free.mp3");
        CHECK(!stereo_ref.errored && !mono_ref.errored);
        std::vector<uint8_t> both = stereo;
        both.insert(both.end(), mono.begin(), mono.end());
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97), static_cast<size_t>(4096)}) {
            const FormatEvents ev = decode_format_events(both.data(), both.size(), chunk);
            CHECK(!ev.errored);
            CHECK_EQ(ev.ready_events, 1);
            CHECK_EQ(ev.changed_events, 1);
            CHECK_EQ(ev.samples, stereo_ref.pcm.size() / 2 + mono_ref.pcm.size());
        }
    }

    // Two free-format streams of the same format but different frame lengths:
    // no format change. The second stream's first header gets the first's
    // length, which does not end on a frame, so it is measured again: every
    // frame of both streams decodes, and the second's audio comes out as when
    // it is decoded alone, trimmed by its Info frame
    {
        const std::vector<uint8_t> second = read_file("sine_stereo_44100_free.mp3");  // 489/490
        CHECK(!second.empty());
        std::vector<uint8_t> both = free_copy;
        both.insert(both.end(), second.begin(), second.end());
        const DecodeOutput second_ref = reference_decode("sine_stereo_44100_free.mp3");
        CHECK(!second_ref.errored);
        // The second stream without its Info frame
        const size_t info_len = 489 + ((second[2] >> 1) & 0x01);
        CHECK(second[info_len] == 0xFF);
        const std::vector<uint8_t> audio(second.begin() + static_cast<std::ptrdiff_t>(info_len),
                                         second.end());
        const size_t audio_frames = second_ref.pcm.size() / (1152 * 2);
        CHECK(audio_frames > 70);
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(1), static_cast<size_t>(97)}) {
            Mp3Decoder dec;
            const DecodeOutput out = decode_stream(dec, both.data(), both.size(), chunk);
            CHECK(!out.errored);
            CHECK_EQ(out.decode_errors, 0);
            CHECK_EQ(out.info_ready_events, 1);
            CHECK_EQ(out.pcm.size(), noxing_ref.pcm.size() + second_ref.pcm.size());
            CHECK(std::equal(second_ref.pcm.begin(), second_ref.pcm.end(),
                             out.pcm.begin() + static_cast<std::ptrdiff_t>(noxing_ref.pcm.size())));
        }
        const DecodeOutput whole = [&both] {
            Mp3Decoder dec;
            return decode_stream(dec, both.data(), both.size());
        }();
        // Polled between 97-byte pieces: the same output. In smaller pieces a
        // poll can find the first stream's length ending inside the second's
        // first frame with nothing after it yet. Frames that got longer cannot
        // be told from the end of the input then, and that frame is decoded
        // wrongly, but only once: the bytes after it show the length stale.
        CHECK(decode_with_empty_polls(both, 97).pcm == whole.pcm);
        for (size_t chunk = 1; chunk <= 8; chunk++) {
            const DecodeOutput polled = decode_with_empty_polls(both, chunk);
            CHECK(!polled.errored);
            const size_t tail = (audio_frames - 4) * 1152 * 2;
            CHECK(polled.pcm.size() > tail);
            CHECK(std::equal(polled.pcm.end() - static_cast<std::ptrdiff_t>(tail), polled.pcm.end(),
                             whole.pcm.end() - static_cast<std::ptrdiff_t>(tail)));
        }
        // Without polls, the second stream's first frame arriving in a piece
        // that ends exactly at the first stream's length: nothing is decoded
        // until the bytes after it show that length stale
        {
            std::vector<uint8_t> joined = free_copy;
            joined.insert(joined.end(), audio.begin(), audio.end());
            Mp3Decoder whole_dec;
            const DecodeOutput want = decode_stream(whole_dec, joined.data(), joined.size());
            Mp3Decoder dec;
            const size_t old_length = 417 + ((audio[2] >> 1) & 0x01);
            const std::vector<int16_t> pcm =
                feed_pieces(dec, joined, {free_copy.size(), free_copy.size() + old_length});
            CHECK(pcm == want.pcm);
        }

        // The other way round the frames get shorter: a call with no input
        // finds the next header inside the frame the old length spans, so even
        // polled between 1-byte pieces nothing is decoded with a stale length
        std::vector<uint8_t> shorter = second;
        shorter.insert(shorter.end(), free_copy.begin(), free_copy.end());
        Mp3Decoder shorter_dec;
        const DecodeOutput shorter_whole =
            decode_stream(shorter_dec, shorter.data(), shorter.size());
        CHECK(!shorter_whole.errored);
        CHECK_EQ(shorter_whole.decode_errors, 0);
        for (size_t chunk : {static_cast<size_t>(1), static_cast<size_t>(97)}) {
            const DecodeOutput polled = decode_with_empty_polls(shorter, chunk);
            CHECK(!polled.errored);
            CHECK(polled.pcm == shorter_whole.pcm);
        }
    }

    // A standard stream with a free-format header pattern (here mono, with a
    // CRC) at the same offset in every frame, its padding bit following the
    // frame's: the patterns are spaced like a free-format stream's frames.
    // Joined just before one, the probe must find the real header inside the
    // pattern's would-be frame, confirmed by the header after it, and take
    // the standard stream. (Some ISO vectors carry such patterns in their
    // ancillary data.)
    {
        const std::vector<uint8_t> file = read_file("sine_stereo_44100_noxing.mp3");
        CHECK(!file.empty());
        std::vector<uint8_t> patterned = file;
        const std::vector<size_t> std_starts = frame_starts(file);
        CHECK(std_starts.size() > 20);
        for (size_t i = 0; i + 1 < std_starts.size(); i++) {
            uint8_t* p = patterned.data() + std_starts[i] + 100;
            p[0] = 0xFF;
            p[1] = 0xFA;
            p[2] = file[std_starts[i] + 2] & 0x02;  // Free format, 44.1 kHz, the frame's padding
            p[3] = 0xC0;                            // Mono
        }
        for (size_t join : {std_starts[5] + 50, std_starts[9] + 7}) {
            for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
                const std::vector<uint8_t> tail(
                    patterned.begin() + static_cast<std::ptrdiff_t>(join), patterned.end());
                Mp3Decoder dec;
                const DecodeOutput out = decode_stream(dec, tail.data(), tail.size(), chunk);
                CHECK(!out.errored);
                CHECK_EQ(out.info_ready_events, 1);
                CHECK_EQ(out.channels, 2);
                CHECK(!out.pcm.empty());
            }
        }
    }

    // Bytes after a free-format stream's last frame (zero padding, junk) start
    // no frame, so the stream's length looks stale there and is measured
    // again. A short run of them does not fill the search, and a call with no
    // input decides nothing, so the last frame is lost. A run that fills the
    // search shows no other length fits, and the last frame decodes with the
    // stream's length.
    {
        const std::vector<uint8_t> file = read_file("sine_stereo_44100_free.mp3");
        CHECK(!file.empty());
        const DecodeOutput ref = reference_decode("sine_stereo_44100_free.mp3");
        CHECK(!ref.errored);
        CHECK_EQ(ref.pcm.size(), 88200U * 2);
        const std::vector<size_t> free_starts = [&file] {
            std::vector<size_t> v;
            for (size_t pos = 0; pos + 4 <= file.size();) {
                v.push_back(pos);
                pos += 489 + ((file[pos + 2] >> 1) & 0x01);
            }
            return v;
        }();
        CHECK(free_starts.size() > 70);
        // Samples before the last frame (the Info frame gives none, and the
        // start trim and end trim are applied to the rest)
        Mp3Decoder cut_dec;
        const std::vector<uint8_t> all_but_last(
            file.begin(), file.begin() + static_cast<std::ptrdiff_t>(free_starts.back()));
        const DecodeOutput cut = decode_stream(cut_dec, all_but_last.data(), all_but_last.size());
        CHECK(!cut.errored);
        CHECK(cut.pcm.size() < ref.pcm.size());
        // 120 bytes: the 97-byte chunks leave no last piece shorter than a
        // header, which any stream reports as a cut frame at the end
        for (size_t trailing : {static_cast<size_t>(120), static_cast<size_t>(4096)}) {
            for (uint8_t fill : {static_cast<uint8_t>(0x00), static_cast<uint8_t>(0x5A)}) {
                std::vector<uint8_t> padded = file;
                padded.insert(padded.end(), trailing, fill);
                for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
                    Mp3Decoder dec;
                    const DecodeOutput out =
                        decode_stream(dec, padded.data(), padded.size(), chunk);
                    const DecodeOutput& want =
                        (trailing < micro_mp3::MP3_INPUT_BUFFER_SIZE) ? cut : ref;
                    if (out.errored || !outputs_equal(out, want)) {
                        std::printf("    trailing %zu x 0x%02X chunk=%zu: errored=%d, %zu vs %zu "
                                    "samples\n",
                                    trailing, fill, chunk, out.errored ? 1 : 0, out.pcm.size(),
                                    want.pcm.size());
                        return false;
                    }
                }
            }
        }
    }

    // Noise dense with free-format header patterns at random spacings (20 to
    // 79 bytes): equal spacings line up by chance now and then, but never for
    // a whole run of frames, so nothing is taken for a stream, whatever the
    // noise. (A caller polling between 1-byte pieces gets junk from such
    // noise, as from random bytes: a call with no input takes three frames
    // ending at the buffered end, as it takes a lone standard frame.)
    for (uint32_t seed : {0x9E3779B9u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u}) {
        std::vector<uint8_t> noise(256 * 1024);
        uint32_t rng = seed;
        for (uint8_t& b : noise) {
            rng = (rng * 1664525u) + 1013904223u;
            b = static_cast<uint8_t>(rng >> 24);
        }
        size_t pos = 16;
        while (pos + 4 <= noise.size()) {
            // MPEG1 Layer III, free format, 44.1 kHz, stereo
            noise[pos] = 0xFF;
            noise[pos + 1] = 0xFB;
            noise[pos + 2] = 0x00;
            noise[pos + 3] = 0x44;
            rng = (rng * 1664525u) + 1013904223u;
            pos += 20 + ((rng >> 8) % 60);
        }
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(509)}) {
            const FormatEvents ev = decode_format_events(noise.data(), noise.size(), chunk);
            CHECK(!ev.errored);
            CHECK_EQ(ev.ready_events, 0);
            CHECK_EQ(ev.samples, 0);
        }
    }
    return true;
}

#else

// Without MICRO_MP3_FREE_FORMAT, free-format frames are not recognized: such a
// stream decodes to nothing (no stream is found), and header-like patterns of
// it after a standard stream change nothing.
static bool test_free_format_disabled() {
    for (const char* name : {"sine_stereo_44100_free.mp3", "sine_mono_22050_free.mp3",
                             "sine_mono_44100_free16.mp3", "sine_stereo_32000_free640.mp3"}) {
        const std::vector<uint8_t> file = read_file(name);
        CHECK(!file.empty());
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
            const FormatEvents ev = decode_format_events(file.data(), file.size(), chunk);
            CHECK(!ev.errored);
            CHECK_EQ(ev.ready_events, 0);
            CHECK_EQ(ev.samples, 0);
        }
    }

    const std::vector<uint8_t> noxing = read_file("sine_stereo_44100_noxing.mp3");
    CHECK(!noxing.empty());
    const DecodeOutput ref = reference_decode("sine_stereo_44100_noxing.mp3");
    CHECK(!ref.errored);
    const std::vector<uint8_t> free_copy = make_free_format_copy(noxing);

    // A standard stream, then a free-format one of the same format
    std::vector<uint8_t> joined = noxing;
    joined.insert(joined.end(), free_copy.begin(), free_copy.end());
    for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
        Mp3Decoder dec;
        const DecodeOutput out = decode_stream(dec, joined.data(), joined.size(), chunk);
        CHECK(!out.errored);
        CHECK(outputs_equal(out, ref));
    }

    return true;
}
#endif

// Samples decoded after each `chunk` bytes of input, and after a final drain
static std::vector<size_t> samples_by_chunk(Mp3Decoder& dec, const std::vector<uint8_t>& data,
                                            size_t chunk) {
    std::vector<uint8_t> pcm(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES);
    std::vector<size_t> out;
    size_t total = 0;
    size_t pos = 0;
    size_t available = 0;
    size_t idle = 0;  // Empty calls that only changed what is buffered (a resync)
    for (bool drained = false; !drained;) {
        drained = available == data.size();
        available = std::min(available + chunk, data.size());
        while (pos < available || drained) {
            size_t consumed = 0;
            size_t samples = 0;
            const Mp3Result result =
                dec.decode(pos < available ? data.data() + pos : nullptr, available - pos,
                           pcm.data(), pcm.size(), consumed, samples);
            pos += consumed;
            total += samples;
            if (consumed == 0 && samples == 0 && result != micro_mp3::MP3_STREAM_INFO_READY &&
                (!drained || result == micro_mp3::MP3_OK || ++idle > 1)) {
                break;
            }
        }
        out.push_back(total);
    }
    return out;
}

static std::vector<size_t> samples_by_chunk(const std::vector<uint8_t>& data, size_t chunk) {
    Mp3Decoder dec;
    return samples_by_chunk(dec, data, chunk);
}

// Header-like free-format patterns in the junk before a standard stream, or
// where one lost bytes, change nothing, with or without MICRO_MP3_FREE_FORMAT:
// every frame comes out at the same input byte as with zeros in their place
static bool test_free_format_patterns() {
    const std::vector<uint8_t> noxing = read_file("sine_stereo_44100_noxing.mp3");
    CHECK(!noxing.empty());
    const std::vector<size_t> starts = frame_starts(noxing);
    CHECK(starts.size() > 16);
    const std::vector<uint8_t> stream(noxing.begin(),
                                      noxing.begin() + static_cast<std::ptrdiff_t>(starts[16]));
    for (size_t frame : {static_cast<size_t>(0), static_cast<size_t>(8)}) {
        // One pattern in 80 bytes of zeros (valid side information), two, or
        // one right before a frame
        for (const std::vector<size_t>& at :
             {std::vector<size_t>{10}, std::vector<size_t>{0, 40}, std::vector<size_t>{76}}) {
            std::vector<uint8_t> zeros(80, 0x00);
            std::vector<uint8_t> patterns = zeros;
            for (size_t pos : at) {
                put_free_pattern(patterns, pos);
            }
            const auto with = [&](const std::vector<uint8_t>& junk) {
                // Mid-stream, the junk replaces the end of the frame before
                std::vector<uint8_t> data = stream;
                const auto end = data.begin() + static_cast<std::ptrdiff_t>(starts[frame]);
                const auto from = (frame > 0) ? end - 200 : end;
                data.insert(data.erase(from, end), junk.begin(), junk.end());
                return data;
            };
            for (size_t chunk :
                 {static_cast<size_t>(1), static_cast<size_t>(700), static_cast<size_t>(1000)}) {
                const std::vector<size_t> want = samples_by_chunk(with(zeros), chunk);
                CHECK(want.back() >= 14 * 1152);
                if (samples_by_chunk(with(patterns), chunk) != want) {
                    std::printf(
                        "    pattern at %zu before frame %zu changes the output, chunk=%zu\n",
                        at[0], frame, chunk);
                    return false;
                }
            }
#ifdef MICRO_MP3_FREE_FORMAT
            // Nothing of a free-format stream decoded before a reset() remains
            Mp3Decoder dec;
            const std::vector<uint8_t> free_copy = make_free_format_copy(noxing);
            CHECK(samples_by_chunk(dec, free_copy, 4096).back() > 0);
            dec.reset();
            CHECK(samples_by_chunk(dec, with(patterns), 1) == samples_by_chunk(with(zeros), 1));
#endif
        }
    }

    // One at the end of a piece, which the next piece decides: every frame
    // that piece completes comes out without waiting for a third
    {
        std::vector<uint8_t> zeros(1000, 0x00);
        zeros.insert(zeros.end(), stream.begin(), stream.end());
        std::vector<uint8_t> pattern = zeros;
        put_free_pattern(pattern, 950);
        CHECK(samples_by_chunk(pattern, 1000) == samples_by_chunk(zeros, 1000));
    }

    // One before the last frame: the end of the input decides
    {
        std::vector<uint8_t> zeros = stream;
        zeros.insert(zeros.begin() + static_cast<std::ptrdiff_t>(starts[15]), 40, 0x00);
        std::vector<uint8_t> pattern = zeros;
        put_free_pattern(pattern, starts[15]);
        for (size_t chunk : {static_cast<size_t>(1), static_cast<size_t>(700)}) {
            const std::vector<size_t> want = samples_by_chunk(zeros, chunk);
            CHECK_EQ(want.back(), 16 * 1152);
            CHECK_EQ(samples_by_chunk(pattern, chunk).back(), want.back());
        }
    }

    // One before a frame of the stream that bytes other than a header follow:
    // the frame needs no confirmation, mid-stream or at the end
    for (size_t frame : {static_cast<size_t>(8), static_cast<size_t>(15)}) {
        for (size_t trailing :
             {static_cast<size_t>(1), static_cast<size_t>(5), static_cast<size_t>(40)}) {
            std::vector<uint8_t> zeros = stream;
            zeros.insert(zeros.begin() + static_cast<std::ptrdiff_t>(starts[frame + 1]), trailing,
                         0x00);
            zeros.insert(zeros.begin() + static_cast<std::ptrdiff_t>(starts[frame]), 44, 0x00);
            std::vector<uint8_t> pattern = zeros;
            put_free_pattern(pattern, starts[frame]);
            for (size_t chunk : {SIZE_MAX / 2, static_cast<size_t>(97), static_cast<size_t>(1)}) {
                CHECK_EQ(samples_by_chunk(zeros, chunk).back(), 16 * 1152);
                CHECK_EQ(samples_by_chunk(pattern, chunk).back(), 16 * 1152);
            }
        }
    }

    // One before the only frame there is, as when joining a stream near its
    // end: found once the input ends
    {
        std::vector<uint8_t> zeros(60, 0x00);
        zeros.insert(zeros.end(), stream.begin(),
                     stream.begin() + static_cast<std::ptrdiff_t>(starts[1]));
        std::vector<uint8_t> pattern = zeros;
        put_free_pattern(pattern, 10);
        for (size_t chunk : {SIZE_MAX / 2, static_cast<size_t>(97)}) {
            CHECK_EQ(samples_by_chunk(zeros, chunk).back(), 1152);
            CHECK_EQ(samples_by_chunk(pattern, chunk).back(), 1152);
        }
    }

    // One does not confirm a standard header in front of it: 104 bytes of junk
    // that start like a mono frame of that length
    {
        std::vector<uint8_t> junk(104, 0x00);
        junk[0] = 0xFF;
        junk[1] = 0xFB;
        junk[2] = 0x10;
        junk[3] = 0xC4;
        std::vector<uint8_t> data = junk;
        data.resize(junk.size() + 40, 0x00);
        put_free_pattern(data, junk.size(), 0xC4);
        data.insert(data.end(), stream.begin(), stream.end());
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
            const FormatEvents ev = decode_format_events(data.data(), data.size(), chunk);
            CHECK(!ev.errored);
            CHECK_EQ(ev.ready_events, 1);
            CHECK_EQ(ev.changed_events, 0);
            CHECK_EQ(ev.channels, 2);
            CHECK_EQ(ev.samples, 16 * 1152);
        }
    }

    // One at the same offset in every frame, with valid side information and
    // the frame's padding: spaced like the frames of a free-format stream.
    // The standard stream is found when joining right at one.
    {
        std::vector<uint8_t> zeros = noxing;
        for (size_t start : starts) {
            std::fill_n(zeros.begin() + static_cast<std::ptrdiff_t>(start) + 100, 40,
                        static_cast<uint8_t>(0x00));
        }
        std::vector<uint8_t> patterns = zeros;
        for (size_t start : starts) {
            put_free_pattern(patterns, start + 100, 0xC0);
            patterns[start + 102] = noxing[start + 2] & 0x02;
        }
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
            const size_t join = starts[5] + 100;
            const FormatEvents want =
                decode_format_events(zeros.data() + join, zeros.size() - join, chunk);
            const FormatEvents ev =
                decode_format_events(patterns.data() + join, patterns.size() - join, chunk);
            CHECK(!ev.errored);
            CHECK_EQ(ev.ready_events, 1);
            CHECK_EQ(ev.changed_events, 0);
            CHECK_EQ(ev.channels, 2);
            CHECK(want.samples > 0);
            CHECK_EQ(ev.samples, want.samples);
        }
    }

    // Many, irregularly spaced in zeros, before the stream
    {
        std::vector<uint8_t> data(20000, 0x00);
        uint32_t rng = 7;
        for (size_t pos = 0; pos + 40 < data.size();) {
            put_free_pattern(data, pos, 0xC0);
            rng = (rng * 1664525u) + 1013904223u;
            pos += 21 + ((rng >> 8) % 48);
        }
        data.insert(data.end(), stream.begin(), stream.end());
        const FormatEvents ev = decode_format_events(data.data(), data.size(), 1000);
        CHECK(!ev.errored);
        CHECK_EQ(ev.ready_events, 1);
        CHECK_EQ(ev.changed_events, 0);
        CHECK_EQ(ev.channels, 2);
        CHECK_EQ(ev.samples, 16 * 1152);
    }
    return true;
}

// Starting to decode at any point of a stream, as when joining a radio stream,
// must report the stream's real format and never change it, before or after
// the first audio
static bool test_random_cut_points() {
    uint32_t rng = 0x2545F491u;
    for (const Fixture& fx : FIXTURES) {
        const std::vector<uint8_t> data = read_file(fx.file);
        CHECK(!data.empty());
        for (int i = 0; i < 100; i++) {
            rng = (rng * 1664525u) + 1013904223u;
            const size_t cut = (rng >> 8) % (data.size() / 2);
            const size_t chunk = (i % 2 == 0) ? 4096 : 509;
            const FormatEvents ev =
                decode_format_events(data.data() + cut, data.size() - cut, chunk);
            if (ev.errored || ev.ready_events != 1 || ev.changed_events != 0 ||
                ev.sample_rate != fx.sample_rate || ev.channels != fx.channels ||
                ev.version != fx.version || ev.layer != fx.layer || ev.samples == 0) {
                std::printf("    %s cut at %zu (chunk %zu): ready=%zu (%u Hz, %u ch) changed=%zu "
                            "samples=%zu errored=%d\n",
                            fx.file, cut, chunk, ev.ready_events, ev.sample_rate, ev.channels,
                            ev.changed_events, ev.samples, ev.errored ? 1 : 0);
                return false;
            }
        }
    }
    return true;
}

static bool test_id3v2_skip() {
    DecodeOutput ref = reference_decode("sine_stereo_44100.mp3");
    CHECK(!ref.errored);

    std::vector<uint8_t> file = read_file("sine_stereo_44100.mp3");
    CHECK(!file.empty());

    // Build a syntactically valid ID3v2 tag of `body` bytes (zero-filled), with
    // an optional 10-byte footer. The size is a syncsafe integer (7 bits/byte),
    // so body > 127 exercises multi-byte decoding.
    auto make_id3 = [](size_t body, bool footer) {
        std::vector<uint8_t> tag;
        tag.push_back('I');
        tag.push_back('D');
        tag.push_back('3');
        tag.push_back(0x04);                  // major version
        tag.push_back(0x00);                  // revision
        tag.push_back(footer ? 0x10 : 0x00);  // flags (bit 4 = footer present)
        tag.push_back(static_cast<uint8_t>((body >> 21) & 0x7F));
        tag.push_back(static_cast<uint8_t>((body >> 14) & 0x7F));
        tag.push_back(static_cast<uint8_t>((body >> 7) & 0x7F));
        tag.push_back(static_cast<uint8_t>(body & 0x7F));
        tag.insert(tag.end(), body, 0x00);
        if (footer) {
            tag.insert(tag.end(), 10, 0x00);
        }
        return tag;
    };

    struct Case {
        size_t body;
        bool footer;
        size_t chunk;  // SIZE_MAX = whole buffer; small values straddle the tag header
    };
    const Case cases[] = {
        {200, false, SIZE_MAX},  // multi-byte syncsafe size, single shot
        {200, false, 7},         // 10-byte header split across 7-byte chunks
        {64, true, SIZE_MAX},    // footer accounting
        {300, false, 4},         // tag header and body straddle many tiny chunks
    };

    for (const Case& c : cases) {
        std::vector<uint8_t> tag = make_id3(c.body, c.footer);
        std::vector<uint8_t> data = tag;
        data.insert(data.end(), file.begin(), file.end());

        Mp3Decoder dec;
        DecodeOutput out = decode_stream(dec, data.data(), data.size(), c.chunk);
        if (out.errored || !outputs_equal(ref, out)) {
            std::printf("    id3 skip failed (body=%zu footer=%d chunk=%zu): "
                        "errored=%d, %zu vs %zu samples\n",
                        c.body, c.footer ? 1 : 0, c.chunk, out.errored ? 1 : 0, out.pcm.size(),
                        ref.pcm.size());
            return false;
        }
    }

    // Mid-stream tags: chained streams carry each track's leading tag at the
    // join point. Use the no-Xing fixture so no gapless end trim is armed
    // (spent trim state would clamp the second stream's samples to zero).
    // Every frame of both halves must come out: the concatenated decode emits
    // exactly twice the single-file sample count, at every chunk size.
    DecodeOutput plain_ref = reference_decode("sine_stereo_44100_noxing.mp3");
    CHECK(!plain_ref.errored);
    std::vector<uint8_t> plain = read_file("sine_stereo_44100_noxing.mp3");
    CHECK(!plain.empty());

    for (size_t chunk :
         {static_cast<size_t>(SIZE_MAX), static_cast<size_t>(509), static_cast<size_t>(1)}) {
        std::vector<uint8_t> tag = make_id3(200, false);
        std::vector<uint8_t> data = plain;
        data.insert(data.end(), tag.begin(), tag.end());
        data.insert(data.end(), plain.begin(), plain.end());

        Mp3Decoder dec;
        DecodeOutput out = decode_stream(dec, data.data(), data.size(), chunk);
        CHECK(!out.errored);
        CHECK_EQ(out.pcm.size(), 2 * plain_ref.pcm.size());
    }

    // A mid-stream "ID3" match claiming an outsized tag must not swallow the
    // audio that follows. Insert a syntactically valid 10-byte ID3v2 header
    // claiming ~200 MB between the two halves: the size cap rejects it, the
    // resync path chews through the 10 bytes, and the second half still
    // decodes in full. chunk=1 additionally drives the header through the
    // fragment-classification path a byte at a time.
    for (size_t chunk : {static_cast<size_t>(SIZE_MAX), static_cast<size_t>(1)}) {
        std::vector<uint8_t> fake;
        fake.push_back('I');
        fake.push_back('D');
        fake.push_back('3');
        fake.push_back(0x04);  // major version
        fake.push_back(0x00);  // revision
        fake.push_back(0x00);  // flags
        fake.push_back(0x60);  // syncsafe size ~201 MB
        fake.push_back(0x00);
        fake.push_back(0x00);
        fake.push_back(0x00);

        std::vector<uint8_t> data = plain;
        data.insert(data.end(), fake.begin(), fake.end());
        data.insert(data.end(), plain.begin(), plain.end());

        Mp3Decoder dec;
        DecodeOutput out = decode_stream(dec, data.data(), data.size(), chunk);
        CHECK(!out.errored);
        CHECK_EQ(out.pcm.size(), 2 * plain_ref.pcm.size());
    }
    return true;
}

static bool test_gapless_trim() {
    // The leading Xing/Info header frame must never be emitted as audio, and the
    // encoder delay/padding must be trimmed. Because each fixture is an exact
    // whole-duration tone, a sample-accurate gapless decode lands on precisely
    // the original per-channel sample count.
    size_t xing_emitted = 0;
    for (const Fixture& fx : FIXTURES) {
        if (!fx.has_xing) {
            continue;
        }
        DecodeOutput out = reference_decode(fx.file);
        CHECK(!out.errored);
        const size_t emitted = out.pcm.size() / fx.channels;
        if (emitted != fx.orig_samples) {
            std::printf("    %s: emitted %zu per-channel samples, expected %zu\n", fx.file, emitted,
                        fx.orig_samples);
            return false;
        }
        if (std::strcmp(fx.file, "sine_stereo_44100.mp3") == 0) {
            xing_emitted = emitted;  // for the no-Xing contrast below
        }
    }
    CHECK(xing_emitted == 88200);

    // Same source audio without a Xing/Info header: no metadata to trim from, so
    // the decoder emits whole frames only (encoder delay, padding and the would-
    // be header frame are all retained), strictly more than the trimmed version.
    DecodeOutput noxing = reference_decode("sine_stereo_44100_noxing.mp3");
    CHECK(!noxing.errored);
    const size_t emitted = noxing.pcm.size() / 2;
    CHECK_EQ(emitted % 1152, 0);    // whole MPEG1 frames, no sample-level trim
    CHECK(emitted > xing_emitted);  // gapless genuinely removed samples
    return true;
}

static bool test_trailing_tags() {
    // Trailing metadata tags: ID3v1 (fixed 128-byte "TAG" trailer) and APE
    // ("APETAGEX" header/footer blocks) sit after the audio. The decoder must
    // skip them without emitting spurious decode errors, at any chunk size.
    // The no-Xing fixture keeps gapless trim out of the picture so the
    // concatenation cases below can assert exact sample counts.
    DecodeOutput ref = reference_decode("sine_stereo_44100_noxing.mp3");
    CHECK(!ref.errored);
    std::vector<uint8_t> file = read_file("sine_stereo_44100_noxing.mp3");
    CHECK(!file.empty());

    // ID3v1: "TAG" + 125 bytes of fields. Plant sync-looking bytes inside the
    // comment field to prove the content is skipped wholesale, not scanned.
    auto make_id3v1 = []() {
        std::vector<uint8_t> tag = {'T', 'A', 'G'};
        tag.resize(128, 0x20);
        tag[100] = 0xFF;  // would be a false frame sync if the tag were scanned
        tag[101] = 0xFB;
        return tag;
    };

    // APEv2 tag: 32-byte header, one item, 32-byte footer. All sizes little-
    // endian; the declared size covers items + footer but not the header.
    auto make_ape = [](bool with_header) {
        auto push32le = [](std::vector<uint8_t>& v, uint32_t x) {
            v.push_back(static_cast<uint8_t>(x & 0xFF));
            v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
            v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
            v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
        };
        const char* key = "REPLAYGAIN_TRACK_GAIN";
        const char* value = "-6.5 dB";
        std::vector<uint8_t> item;
        push32le(item, 7);  // value length
        push32le(item, 0);  // item flags
        item.insert(item.end(), key, key + 21);
        item.push_back(0);
        item.insert(item.end(), value, value + 7);

        const uint32_t size = static_cast<uint32_t>(item.size()) + 32;  // items + footer
        auto make_block = [&](bool is_header) {
            std::vector<uint8_t> b = {'A', 'P', 'E', 'T', 'A', 'G', 'E', 'X'};
            push32le(b, 2000);  // version
            push32le(b, size);
            push32le(b, 1);  // item count
            uint32_t flags = with_header ? 0x80000000U : 0;
            if (is_header) {
                flags |= 0x20000000U;
            }
            push32le(b, flags);
            b.resize(32, 0);  // reserved
            return b;
        };

        std::vector<uint8_t> tag;
        if (with_header) {
            std::vector<uint8_t> h = make_block(true);
            tag.insert(tag.end(), h.begin(), h.end());
        }
        tag.insert(tag.end(), item.begin(), item.end());
        std::vector<uint8_t> f = make_block(false);
        tag.insert(tag.end(), f.begin(), f.end());
        return tag;
    };

    struct Case {
        const char* name{nullptr};
        std::vector<uint8_t> tail;
        bool tiny_chunks{false};  // also drive at chunk=1
    };
    std::vector<uint8_t> id3v1 = make_id3v1();
    std::vector<uint8_t> ape = make_ape(true);
    std::vector<uint8_t> ape_headerless = make_ape(false);
    std::vector<uint8_t> ape_then_id3v1 = ape;  // mp3gain layout: APE, then ID3v1 last
    ape_then_id3v1.insert(ape_then_id3v1.end(), id3v1.begin(), id3v1.end());

    const Case cases[] = {
        {"id3v1", id3v1, true},
        {"ape", ape, true},
        // Headerless APE: the items precede the only magic (the footer), so
        // they are consumed as garbage by resync. Whole-buffer feeding only:
        // at tiny chunk sizes the resync grouping can misalign past the
        // footer magic and leave a sub-4-byte zero tail buffered at EOF,
        // which decode_stream (correctly) reports as a truncated stream.
        {"ape headerless", ape_headerless, false},
        {"ape + id3v1", ape_then_id3v1, true},
    };

    for (const Case& c : cases) {
        std::vector<uint8_t> data = file;
        data.insert(data.end(), c.tail.begin(), c.tail.end());
        for (size_t chunk : {static_cast<size_t>(SIZE_MAX), static_cast<size_t>(1)}) {
            if (chunk == 1 && !c.tiny_chunks) {
                continue;
            }
            Mp3Decoder dec;
            DecodeOutput out = decode_stream(dec, data.data(), data.size(), chunk);
            if (out.errored || out.decode_errors != 0 || !outputs_equal(ref, out)) {
                std::printf("    trailing tag '%s' (chunk=%zu): errored=%d decode_errors=%zu "
                            "%zu vs %zu samples\n",
                            c.name, chunk, out.errored ? 1 : 0, out.decode_errors, out.pcm.size(),
                            ref.pcm.size());
                return false;
            }
        }
    }

    // Chained tracks where the first kept its ID3v1 trailer: both halves must
    // decode in full with the 128 tag bytes skipped in between.
    for (size_t chunk : {static_cast<size_t>(SIZE_MAX), static_cast<size_t>(1)}) {
        std::vector<uint8_t> data = file;
        data.insert(data.end(), id3v1.begin(), id3v1.end());
        data.insert(data.end(), file.begin(), file.end());

        Mp3Decoder dec;
        DecodeOutput out = decode_stream(dec, data.data(), data.size(), chunk);
        CHECK(!out.errored);
        CHECK_EQ(out.decode_errors, 0);
        CHECK_EQ(out.pcm.size(), 2 * ref.pcm.size());
    }
    return true;
}

// Bytes that look like a tag but are none must not swallow audio, and what
// counts as a tag depends on whether the stream has started.
static bool test_tag_lookalikes() {
    const DecodeOutput ref = reference_decode("sine_stereo_44100_noxing.mp3");
    CHECK(!ref.errored);
    const std::vector<uint8_t> file = read_file("sine_stereo_44100_noxing.mp3");
    const std::vector<size_t> starts = frame_starts(file);
    CHECK(starts.size() > 6);

    auto insert_at = [&](size_t pos, const std::vector<uint8_t>& bytes) {
        std::vector<uint8_t> data = file;
        data.insert(data.begin() + static_cast<std::ptrdiff_t>(pos), bytes.begin(), bytes.end());
        return data;
    };

    // An APE header block that declares 1000 bytes
    std::vector<uint8_t> ape = {'A',  'P',  'E', 'T', 'A', 'G', 'E', 'X', 0xD0, 0x07, 0, 0,
                                0xE8, 0x03, 0,   0,   1,   0,   0,   0,   0,    0,    0, 0xA0};
    ape.resize(32, 0);

    struct Case {
        const char* name{nullptr};
        std::vector<uint8_t> data;
    };
    const Case cases[] = {
        // ID3v1 and APE tags follow a stream. Before one they are junk, and
        // the frames right behind them are not part of a tag.
        {"leading TAG", insert_at(0, {'T', 'A', 'G'})},
        {"leading APE header", insert_at(0, ape)},
        // Starts like a tag, but the rest of the magic does not follow
        {"T between frames", insert_at(starts[5], {'T', 0, 0})},
        {"AP between frames", insert_at(starts[5], {'A', 'P', 0, 0})},
        {"ID between frames", insert_at(starts[5], {'I', 'D', 0, 0})},
    };
    for (const Case& c : cases) {
        for (const size_t chunk : {static_cast<size_t>(1), static_cast<size_t>(7), SIZE_MAX}) {
            Mp3Decoder dec;
            const DecodeOutput got = decode_stream(dec, c.data.data(), c.data.size(), chunk);
            if (got.errored || got.pcm != ref.pcm) {
                std::printf("%s, chunk %zu: %zu samples, expected %zu\n", c.name, chunk,
                            got.pcm.size(), ref.pcm.size());
                return false;
            }
        }
    }

    // An ID3v2 tag of 17 MB (syncsafe size) is a tag before the stream and
    // damaged audio within it: the audio behind it plays only in the second case
    const std::vector<uint8_t> id3 = {'I', 'D', '3', 4, 0, 0, 0x08, 0x40, 0, 0};
    for (const size_t chunk : {static_cast<size_t>(3), static_cast<size_t>(4096)}) {
        const std::vector<uint8_t> leading = insert_at(0, id3);
        Mp3Decoder before;
        const DecodeOutput skipped = decode_stream(before, leading.data(), leading.size(), chunk);
        CHECK(!skipped.header_ready);
        CHECK(skipped.pcm.empty());

        const std::vector<uint8_t> inside = insert_at(starts[5], id3);
        Mp3Decoder within;
        const DecodeOutput played = decode_stream(within, inside.data(), inside.size(), chunk);
        CHECK(!played.errored);
        CHECK(played.pcm == ref.pcm);
    }

    // The start of any tag is taken even when the output buffer is too small
    // for one sample, and nothing is lost once the rest of the tag follows
    std::vector<uint8_t> id3v2 = {'I', 'D', '3', 4, 0, 0, 0, 0, 0, 20};
    id3v2.resize(30, 0);
    std::vector<uint8_t> id3v1 = {'T', 'A', 'G'};
    id3v1.resize(128, 0);
    std::vector<uint8_t> whole_ape = ape;
    whole_ape.resize(32 + 1000, 0);
    struct Start {
        const std::vector<uint8_t>& tag;
        size_t len;  // Bytes of it that come first
    };
    const Start tag_starts[] = {{id3v2, 1}, {id3v2, 2}, {id3v1, 1}, {id3v1, 2}, {whole_ape, 2}};
    for (const Start& start : tag_starts) {
        Mp3Decoder dec;
        const DecodeOutput head = decode_stream(dec, file.data(), starts[5]);
        CHECK(!head.errored);
        CHECK_EQ(dec.get_pending_samples(), 0);

        uint8_t small[3];  // One stereo sample takes 4 bytes
        size_t consumed = 0;
        size_t samples = 0;
        CHECK_EQ(dec.decode(start.tag.data(), start.len, small, sizeof(small), consumed, samples),
                 micro_mp3::MP3_NEED_MORE_DATA);
        CHECK_EQ(consumed, start.len);
        CHECK_EQ(samples, 0);

        std::vector<uint8_t> rest(start.tag.begin() + static_cast<std::ptrdiff_t>(start.len),
                                  start.tag.end());
        rest.insert(rest.end(), file.begin() + static_cast<std::ptrdiff_t>(starts[5]), file.end());
        size_t pos = 0;
        std::vector<int16_t> pcm = head.pcm;
        std::vector<int16_t> buf(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
        do {
            const Mp3Result result = dec.decode(rest.data() + pos, rest.size() - pos,
                                                reinterpret_cast<uint8_t*>(buf.data()),
                                                buf.size() * sizeof(int16_t), consumed, samples);
            CHECK(result >= 0);
            pos += consumed;
            pcm.insert(pcm.end(), buf.data(), buf.data() + samples * 2);
        } while (consumed > 0 || samples > 0);
        CHECK_EQ(pos, rest.size());
        CHECK(pcm == ref.pcm);
    }
    return true;
}

// Longest run of consecutive near-silent samples (|x| <= 16) in interleaved
// PCM. A pure sine fixture never sustains one; a muted frame yields >= 1152.
static size_t longest_quiet_run(const std::vector<int16_t>& pcm) {
    size_t best = 0;
    size_t run = 0;
    for (int16_t s : pcm) {
        if (s >= -16 && s <= 16) {
            run++;
            best = std::max(best, run);
        } else {
            run = 0;
        }
    }
    return best;
}

static bool test_crc_validation() {
    // Protected fixture: every frame header has the protection bit set and
    // carries a CRC-16 over the header and side info (encoded with lame -p).
    std::vector<uint8_t> data = read_file("sine_mono_44100_crc.mp3");
    CHECK(!data.empty());
    CHECK_EQ(data[0], 0xFF);
    CHECK((data[1] & 0x01) == 0);  // protection bit: 0 = CRC present

    // A valid protected stream decodes cleanly: CRC verification is always on
    // but every frame's CRC matches, so nothing is muted.
    Mp3Decoder dec;
    DecodeOutput ref = decode_stream(dec, data.data(), data.size());
    CHECK(!ref.errored);
    CHECK(ref.pcm.size() > 1000U);
    // The reference tone is a continuous sine with no quiet stretch.
    CHECK(longest_quiet_run(ref.pcm) < 256);

    // Corrupt one side-info byte of a mid-stream frame, past the 4-byte header
    // and 2-byte CRC so the frame still syncs and the CRC no longer matches.
    // Walk headers to the frame start (MPEG1 CBR: 144 * bitrate / rate + pad).
    std::vector<uint8_t> corrupt = data;
    size_t off = 0;
    for (int frame = 0; frame < 20; frame++) {
        CHECK(off + 4 <= corrupt.size());
        CHECK_EQ(corrupt[off], 0xFF);
        // Index 0 is free-format and index 15 is reserved; both map to 0 so the
        // CHECK below rejects them instead of reading past the table.
        static const uint32_t BITRATES[] = {0,   32,  40,  48,  56,  64,  80,  96,
                                            112, 128, 160, 192, 224, 256, 320, 0};
        const uint32_t bitrate = BITRATES[corrupt[off + 2] >> 4];
        const uint32_t padding = (corrupt[off + 2] >> 1) & 1;
        CHECK(bitrate > 0);
        off += (144 * bitrate * 1000) / 44100 + padding;
    }
    CHECK(off + 8 < corrupt.size());
    corrupt[off + 8] ^= 0x55;

    // The bad frame fails its CRC and is muted, not decoded: no error is
    // reported, the sample count is preserved, and a frame of silence appears
    // where the corrupt audio would have been.
    Mp3Decoder dec_mute;
    DecodeOutput muted = decode_stream(dec_mute, corrupt.data(), corrupt.size());
    CHECK(!muted.errored);
    CHECK_EQ(muted.decode_errors, 0);
    CHECK_EQ(muted.pcm.size(), ref.pcm.size());
    CHECK(longest_quiet_run(muted.pcm) >= 1000);

#ifdef MICRO_MP3_LAYER12
    // Layer II: the CRC covers the header, bit allocation and scfsi. A
    // protected stream decodes exactly like the unprotected one, and a frame
    // whose scfsi no longer matches the CRC is muted, both of its blocks
    std::vector<uint8_t> l2 = make_layer2_stream(2, 20, true);
    CHECK((l2[1] & 0x01) == 0);
    std::vector<uint8_t> l2_plain = make_layer2_stream(2, 20);
    Mp3Decoder dec_l2;
    DecodeOutput ref_l2 = decode_stream(dec_l2, l2.data(), l2.size());
    Mp3Decoder dec_l2_plain;
    DecodeOutput plain_l2 = decode_stream(dec_l2_plain, l2_plain.data(), l2_plain.size());
    CHECK(!ref_l2.errored);
    CHECK_EQ(ref_l2.decode_errors, 0);
    CHECK(outputs_equal(ref_l2, plain_l2));
    CHECK(longest_quiet_run(ref_l2.pcm) < 256);
    // Stereo, bound 4: allocations take 4 * 2 * 4 + 7 * 4 + 12 * 3 + 4 * 2 =
    // 104 bits after the 48-bit header and CRC, so the scfsi starts at bit 152,
    // in byte 19. Flipping a bit there changes an scfsi value (and so what
    // follows), and the CRC no longer matches.
    l2[10 * L2_MPEG1.frame_bytes + 19] ^= 0x80;
    Mp3Decoder dec_l2_mute;
    DecodeOutput muted_l2 = decode_stream(dec_l2_mute, l2.data(), l2.size());
    CHECK(!muted_l2.errored);
    CHECK_EQ(muted_l2.decode_errors, 0);
    CHECK_EQ(muted_l2.pcm.size(), ref_l2.pcm.size());
    CHECK(longest_quiet_run(muted_l2.pcm) >= 2 * 1152);

    // Layer I: the CRC covers the header and the bit allocation
    std::vector<uint8_t> l1 = make_layer1_stream(2, 40, true);
    CHECK((l1[1] & 0x01) == 0);
    Mp3Decoder dec_l1;
    DecodeOutput ref_l1 = decode_stream(dec_l1, l1.data(), l1.size());
    CHECK(!ref_l1.errored);
    CHECK_EQ(ref_l1.decode_errors, 0);
    CHECK(longest_quiet_run(ref_l1.pcm) < 256);
    // The protected stream decodes exactly like the unprotected one
    std::vector<uint8_t> l1_plain = make_layer1_stream(2, 40);
    Mp3Decoder dec_l1_plain;
    DecodeOutput plain_l1 = decode_stream(dec_l1_plain, l1_plain.data(), l1_plain.size());
    CHECK(outputs_equal(ref_l1, plain_l1));

    l1[20 * L1_FRAME_BYTES + 7] ^= 0x01;  // a bit allocation bit in frame 20
    Mp3Decoder dec_l1_mute;
    DecodeOutput muted_l1 = decode_stream(dec_l1_mute, l1.data(), l1.size());
    CHECK(!muted_l1.errored);
    CHECK_EQ(muted_l1.decode_errors, 0);
    CHECK_EQ(muted_l1.pcm.size(), ref_l1.pcm.size());
    CHECK(longest_quiet_run(muted_l1.pcm) >= 2 * 384);
#endif
    return true;
}

#ifdef MICRO_MP3_LAYER12
// Check a decoded synthetic stream (see make_layer1_stream): the format, the
// length, and that each subband's tone comes out in the right channel,
// including the joint stereo (intensity) subband, scaled by each channel's own
// scalefactor.
static bool check_synthetic(const Mp3Decoder& dec, const DecodeOutput& out, uint32_t rate,
                            int channels, Mp3Version version, uint32_t bitrate, uint8_t layer,
                            size_t frames) {
    const size_t spf = (layer == 1) ? 384 : 1152;
    CHECK(!out.errored);
    CHECK_EQ(out.decode_errors, 0);
    CHECK_EQ(out.sample_rate, rate);
    CHECK_EQ(out.channels, channels);
    CHECK_EQ(out.version, version);
    CHECK_EQ(out.bitrate, bitrate);
    CHECK_EQ(dec.get_layer(), layer);
    CHECK_EQ(dec.get_samples_per_frame(), spf);
    CHECK_EQ(out.pcm.size(), frames * spf * static_cast<size_t>(channels));

    const size_t start = 4096;
    const size_t n = 16384;
    CHECK(out.pcm.size() >= (start + n) * static_cast<size_t>(channels));
    const int16_t* base = out.pcm.data() + start * static_cast<size_t>(channels);
    const size_t stride = static_cast<size_t>(channels);
    // Decoys away from every tone, as fractions of the sample rate
    const double decoys[] = {0.005, 0.06, 0.07, 0.11};
    for (int ch = 0; ch < channels; ch++) {
        const double tone = subband_tone(ch == 0 ? 1 : 2, rate);
        const double p = goertzel_power(base, n, stride, static_cast<size_t>(ch), tone, rate);
        // A clearly audible tone, not near silence
        CHECK(p > 1e6);
        for (double d : decoys) {
            const double pf =
                goertzel_power(base, n, stride, static_cast<size_t>(ch), d * rate, rate);
            if (p < 100.0 * pf) {
                std::printf("    Layer %u ch%d: tone %.1f (%.3g) not >> decoy %.0f (%.3g)\n", layer,
                            ch, tone, p, d * rate, pf);
                return false;
            }
        }
        if (channels == 2) {
            const double other = subband_tone(ch == 0 ? 2 : 1, rate);
            const double po = goertzel_power(base, n, stride, static_cast<size_t>(ch), other, rate);
            CHECK(p > 100.0 * po);
        }
    }
    if (channels == 2) {
        // Intensity subband: loud right, near silent left
        const double f = subband_tone(5, rate);
        const double left = goertzel_power(base, n, 2, 0, f, rate);
        const double right = goertzel_power(base, n, 2, 1, f, rate);
        CHECK(right > 1000.0 * left);
        CHECK(right > 1e6);
    }
    return true;
}

// Layer I has no fixture (see make_layer1_stream): decode synthetic MPEG1 and
// MPEG2 LSF frames, mono and joint stereo, whole and in chunks.
static bool test_layer1_synthetic() {
    const size_t frames = 120;
    for (int lsf = 0; lsf <= 1; lsf++) {
        const SynthFormat fmt = lsf ? L1_LSF : L1_MPEG1;
        for (int channels = 1; channels <= 2; channels++) {
            std::vector<uint8_t> data = make_layer1_stream(channels, frames, false, lsf != 0);
            Mp3Decoder dec;
            DecodeOutput out = decode_stream(dec, data.data(), data.size());
            if (!check_synthetic(dec, out, fmt.rate, channels,
                                 lsf ? micro_mp3::MP3_MPEG2 : micro_mp3::MP3_MPEG1, lsf ? 64 : 128,
                                 1, frames)) {
                std::printf("    Layer I %s %s\n", lsf ? "LSF" : "MPEG1",
                            channels == 1 ? "mono" : "stereo");
                return false;
            }
            // Chunked input decodes identically
            Mp3Decoder dec_chunked;
            DecodeOutput chunked = decode_stream(dec_chunked, data.data(), data.size(), 29);
            CHECK(outputs_equal(out, chunked));
        }
    }

    // A forbidden bit allocation (15) makes the frame corrupt: it is dropped
    // as a recoverable decode error, and the frames around it still decode
    std::vector<uint8_t> data = make_layer1_stream(1, 10);
    data[5 * L1_FRAME_BYTES + 4] |= 0xF0;  // subband 0's allocation in frame 5
    Mp3Decoder dec;
    DecodeOutput out = decode_stream(dec, data.data(), data.size());
    CHECK(!out.errored);
    CHECK_EQ(out.decode_errors, 1);
    CHECK_EQ(out.pcm.size(), 9 * 384U);
    return true;
}

// Joint stereo Layer II (ffmpeg's encoder writes none): per-channel tones and
// the shared intensity subband scaled per channel. Then an over-allocated
// frame (its last subband's samples run past the frame) is dropped.
static bool test_layer2_synthetic() {
    const size_t frames = 40;
    for (int channels = 1; channels <= 2; channels++) {
        std::vector<uint8_t> data = make_layer2_stream(channels, frames);
        Mp3Decoder dec;
        DecodeOutput out = decode_stream(dec, data.data(), data.size());
        if (!check_synthetic(dec, out, L2_MPEG1.rate, channels, micro_mp3::MP3_MPEG1, 192, 2,
                             frames)) {
            std::printf("    Layer II %s\n", channels == 1 ? "mono" : "stereo");
            return false;
        }
        Mp3Decoder dec_chunked;
        DecodeOutput chunked = decode_stream(dec_chunked, data.data(), data.size(), 61);
        CHECK(outputs_equal(out, chunked));
    }

    // Over-allocation: give every subband of frame 3 the 65535-level class
    // (allocation 15 in the 4-bit fields of subbands 0-10 alone needs 11 * 36
    // * 16 bits, more than the 576-byte frame), keeping the rest of the
    // frame's bits as they are
    std::vector<uint8_t> data = make_layer2_stream(1, 6);
    const size_t f3 = 3 * L2_MPEG1.frame_bytes;
    for (size_t b = 4; b < 4 + 5; b++) {
        data[f3 + b] = 0xFF;  // allocations of subbands 0-9: all 15
    }
    Mp3Decoder dec;
    DecodeOutput out = decode_stream(dec, data.data(), data.size());
    CHECK(!out.errored);
    CHECK_EQ(out.decode_errors, 1);
    CHECK_EQ(out.pcm.size(), 5 * 1152U);
    return true;
}

#ifdef MICRO_MP3_FREE_FORMAT
// Length of the Layer II frame at `data` (MPEG1 or MPEG2), or 0 if it is not one
static size_t layer2_frame_length_at(const uint8_t* data, size_t len) {
    if (len < 4 || data[0] != 0xFF || (data[1] & 0xF6) != 0xF4) {
        return 0;  // Not MPEG1/MPEG2 Layer II (version 11/10, layer 10)
    }
    const bool mpeg1 = (data[1] & 0x08) != 0;
    static const uint16_t kBitMpeg1[15] = {0,   32,  48,  56,  64,  80,  96, 112,
                                           128, 160, 192, 224, 256, 320, 384};
    static const uint16_t kBitMpeg2[15] = {0,  8,  16, 24,  32,  40,  48, 56,
                                           64, 80, 96, 112, 128, 144, 160};
    static const uint16_t kRateMpeg1[3] = {44100, 48000, 32000};
    static const uint16_t kRateMpeg2[3] = {22050, 24000, 16000};
    const uint8_t bitrate_index = data[2] >> 4;
    const uint8_t rate_index = (data[2] >> 2) & 0x03;
    if (bitrate_index == 0 || bitrate_index == 0x0F || rate_index == 0x03) {
        return 0;
    }
    const uint32_t bitrate = mpeg1 ? kBitMpeg1[bitrate_index] : kBitMpeg2[bitrate_index];
    const uint32_t rate = mpeg1 ? kRateMpeg1[rate_index] : kRateMpeg2[rate_index];
    return (144 * bitrate * 1000) / rate + ((data[2] >> 1) & 0x01);
}

// Free-format Layer I and II (bitrate index 0): a free-format copy of a stream
// (every header's bitrate index set to 0, frames unchanged) decodes exactly as
// the original. The bitrate is measured from the frame length, but the MPEG1
// Layer II allocation table does not follow it: it is the high-rate one (B.2a
// at 48 kHz, B.2b otherwise). The synthetic streams carry joint stereo and, for
// Layer I, MPEG2 LSF.
static bool test_layer12_free_format() {
    struct Case {
        std::string name;
        std::vector<uint8_t> data;
        size_t frame_bytes{0};  // 0: walk Layer II headers
        uint32_t bitrate{0};
        size_t free_bytes{0};  // nonzero: cut each frame to this length (its tail is zeros)
    };
    static constexpr SynthFormat L2_MPEG1_44100 = {44100, 626};  // 144 * 192000 / 44100
    std::vector<Case> cases;
    cases.push_back({"sine_stereo_44100_l2.mp2", read_file("sine_stereo_44100_l2.mp2"), 0, 192});
    // The high-rate table at any frame length: 192 kbps frames cut to 288 bytes
    // (up to 48 kbps per channel, where a standard header would select B.2c)
    // decode the same
    cases.push_back({"synthetic Layer II joint stereo, 96 kbps free format",
                     make_layer2_stream(2, 30), L2_MPEG1.frame_bytes, 96, 288});
    cases.push_back({"synthetic Layer II joint stereo, 88 kbps free format, 44.1 kHz",
                     make_layer2_stream(2, 30, false, L2_MPEG1_44100), L2_MPEG1_44100.frame_bytes,
                     88, 288});
    cases.push_back({"sine_mono_24000_l2.mp2", read_file("sine_mono_24000_l2.mp2"), 0, 48});
    cases.push_back(
        {"synthetic Layer II joint stereo", make_layer2_stream(2, 30), L2_MPEG1.frame_bytes, 192});
    // 136 bytes at 44.1 kHz is 124.95 kbps: the 128 kbps header's frame is
    // whole slots, and a free-format frame's bitrate is the one its length gives
    cases.push_back(
        {"synthetic Layer I joint stereo", make_layer1_stream(2, 60), L1_MPEG1.frame_bytes, 125});
    cases.push_back({"synthetic Layer I LSF mono", make_layer1_stream(1, 60, false, true),
                     L1_LSF.frame_bytes, 64});
    for (const Case& c : cases) {
        CHECK(!c.data.empty());
        std::vector<uint8_t> free_copy;
        size_t pos = 0;
        size_t frames = 0;
        while (pos + 4 <= c.data.size()) {
            const size_t len = (c.frame_bytes > 0) ? c.frame_bytes
                                                   : layer2_frame_length_at(c.data.data() + pos,
                                                                            c.data.size() - pos);
            CHECK(len > 0);
            const size_t keep = (c.free_bytes > 0) ? c.free_bytes : len;
            for (size_t i = keep; i < len; i++) {
                CHECK_EQ(c.data[pos + i], 0);
            }
            const size_t first = free_copy.size();
            free_copy.insert(free_copy.end(), c.data.begin() + static_cast<std::ptrdiff_t>(pos),
                             c.data.begin() + static_cast<std::ptrdiff_t>(pos + keep));
            free_copy[first + 2] &= 0x0F;
            pos += len;
            frames++;
        }
        CHECK(frames > 10);

        Mp3Decoder ref_dec;
        const DecodeOutput ref = decode_stream(ref_dec, c.data.data(), c.data.size());
        CHECK(!ref.errored);
        CHECK(!ref.pcm.empty());
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(61)}) {
            Mp3Decoder dec;
            const DecodeOutput out = decode_stream(dec, free_copy.data(), free_copy.size(), chunk);
            if (out.errored || out.decode_errors != 0 || !outputs_equal(out, ref) ||
                out.bitrate != c.bitrate) {
                std::printf(
                    "    %s chunk=%zu: errored=%d derr=%zu bitrate=%u, %zu vs %zu samples\n",
                    c.name.c_str(), chunk, out.errored ? 1 : 0, out.decode_errors, out.bitrate,
                    out.pcm.size(), ref.pcm.size());
                return false;
            }
        }
    }

    // Noise dense with Layer II free-format header patterns, which have no side
    // information to check, at random spacings: a few equal ones in a row line
    // up by chance, which is not taken for a stream
    for (uint32_t seed = 1; seed <= 12; seed++) {
        std::vector<uint8_t> noise(256 * 1024);
        uint32_t rng = seed;
        for (uint8_t& b : noise) {
            rng = (rng * 1664525u) + 1013904223u;
            b = static_cast<uint8_t>(rng >> 24);
        }
        for (size_t pos = 16; pos + 4 <= noise.size();) {
            noise[pos] = 0xFF;
            noise[pos + 1] = 0xFD;
            noise[pos + 2] = 0x00;
            noise[pos + 3] = 0x44;
            rng = (rng * 1664525u) + 1013904223u;
            pos += 20 + ((rng >> 8) % 60);
        }
        const FormatEvents ev = decode_format_events(noise.data(), noise.size(), SIZE_MAX);
        CHECK(!ev.errored);
        CHECK_EQ(ev.ready_events, 0);
    }
    return true;
}
#endif

// Illegal grouped codewords (above n^3 - 1) have their out-of-range third code
// clamped to the quantizer's top level, so even a stream built to drive the
// filterbank as hard as the bitstream allows stays within int32. Unclamped,
// the illegal stream overflowed in the DCT, which the sanitized build reports.
// The legal maximum decodes cleanly too, and the illegal stream decodes like
// the legal one its clamped codes spell: 31 is codes 1, 1, 3 -> 1, 1, 2
// (codeword 22), and 1023 is 6, 5, 12 -> 6, 5, 8 (codeword 699).
static bool test_layer2_extreme_codes() {
    std::vector<uint8_t> maximum = make_layer2_extreme_stream(26, 728, 8);
    Mp3Decoder dec_max;
    DecodeOutput out_max = decode_stream(dec_max, maximum.data(), maximum.size());
    CHECK(!out_max.errored);
    CHECK_EQ(out_max.pcm.size(), 8 * 1152U);

    std::vector<uint8_t> legal = make_layer2_extreme_stream(22, 699, 8);
    std::vector<uint8_t> illegal = make_layer2_extreme_stream(31, 1023, 8);
    Mp3Decoder dec_legal;
    DecodeOutput out_legal = decode_stream(dec_legal, legal.data(), legal.size());
    Mp3Decoder dec_illegal;
    DecodeOutput out_illegal = decode_stream(dec_illegal, illegal.data(), illegal.size());
    CHECK(!out_legal.errored);
    CHECK(!out_illegal.errored);
    CHECK_EQ(out_legal.decode_errors, 0);
    CHECK_EQ(out_illegal.decode_errors, 0);
    CHECK_EQ(out_legal.pcm.size(), 8 * 1152U);
    CHECK(out_illegal.pcm == out_legal.pcm);
    return true;
}

// Junk that happens to form a Layer I/II header must not be taken for a frame
// unless the next header confirms it: a Layer III stream behind such junk
// probes as Layer III and decodes exactly as without it. A Layer I/II frame
// at the very end of the input is accepted unconfirmed, so a one-frame file
// still decodes, whole or in chunks; one followed by junk is not a frame.
static bool test_layer12_confirmation() {
    std::vector<uint8_t> mp3 = read_file("sine_stereo_44100_noxing.mp3");
    CHECK(!mp3.empty());
    DecodeOutput ref = reference_decode("sine_stereo_44100_noxing.mp3");
    CHECK(!ref.errored);

    // A Layer I header (MPEG1, 288 kbps, 44.1 kHz: a 312-byte frame) and a
    // Layer II header (MPEG1, 192 kbps, 44.1 kHz: 626 bytes) over filler that
    // holds no sync word, then the stream
    for (int layer = 1; layer <= 2; layer++) {
        std::vector<uint8_t> junk = {0xFF, static_cast<uint8_t>(layer == 1 ? 0xFF : 0xFD),
                                     static_cast<uint8_t>(layer == 1 ? 0x90 : 0xA0), 0x00};
        junk.resize(700, 0x55);
        std::vector<uint8_t> data = junk;
        data.insert(data.end(), mp3.begin(), mp3.end());
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
            Mp3Decoder dec;
            DecodeOutput out = decode_stream(dec, data.data(), data.size(), chunk);
            CHECK(!out.errored);  // no MP3_STREAM_INFO_CHANGED either
            CHECK_EQ(out.info_ready_events, 1);
            CHECK_EQ(dec.get_layer(), 3);
            CHECK(outputs_equal(out, ref));
        }
    }

    // One Layer II frame alone: decoded at the end of the input
    std::vector<uint8_t> mp2 = read_file("sine_stereo_44100_l2.mp2");
    CHECK(mp2.size() > 700);
    const size_t len = (144 * 192 * 1000) / 44100 + ((mp2[2] >> 1) & 1);
    std::vector<uint8_t> one(mp2.begin(), mp2.begin() + static_cast<std::ptrdiff_t>(len));
    for (size_t chunk : {SIZE_MAX, static_cast<size_t>(1), static_cast<size_t>(100)}) {
        Mp3Decoder dec;
        DecodeOutput out = decode_stream(dec, one.data(), one.size(), chunk);
        CHECK(!out.errored);
        CHECK_EQ(dec.get_layer(), 2);
        CHECK_EQ(out.pcm.size(), 1152U * 2);
    }
    // ... and followed by an ID3v1 tag, which confirms it
    std::vector<uint8_t> tagged = one;
    std::vector<uint8_t> id3v1 = {'T', 'A', 'G'};
    id3v1.resize(128, 0x20);
    tagged.insert(tagged.end(), id3v1.begin(), id3v1.end());
    {
        Mp3Decoder dec;
        DecodeOutput out = decode_stream(dec, tagged.data(), tagged.size());
        CHECK(!out.errored);
        CHECK_EQ(out.pcm.size(), 1152U * 2);
    }
    // ... but followed by junk it is not a frame
    std::vector<uint8_t> junked = one;
    junked.resize(junked.size() + 64, 0x55);
    {
        Mp3Decoder dec;
        DecodeOutput out = decode_stream(dec, junked.data(), junked.size());
        CHECK(!out.header_ready);  // never probed: no frame in the input
        CHECK(out.pcm.empty());
    }
    return true;
}

// Regressions for the end of the input, empty calls, and decode errors on the
// buffered path, with Layer I/II headers that need confirmation in play.
static bool test_layer12_input_edges() {
    std::vector<uint8_t> mp3 = read_file("sine_stereo_44100_noxing.mp3");
    CHECK(!mp3.empty());
    DecodeOutput ref = reference_decode("sine_stereo_44100_noxing.mp3");
    CHECK(!ref.errored);

    // Offset of the stream's last frame
    size_t last = 0;
    for (size_t off = 0; off < mp3.size();) {
        const size_t len = frame_length_at(mp3.data() + off, mp3.size() - off);
        CHECK(len > 0);
        last = off;
        off += len;
    }

    // A Layer II header (626-byte frame) right before the last frame: the
    // input ends before it could be confirmed, so it is junk, and the real
    // last frame behind it still decodes
    const std::vector<uint8_t> fake = {0xFF, 0xFD, 0xA0, 0x04};
    std::vector<uint8_t> before_last(mp3.begin(), mp3.begin() + static_cast<std::ptrdiff_t>(last));
    before_last.insert(before_last.end(), fake.begin(), fake.end());
    before_last.insert(before_last.end(), mp3.begin() + static_cast<std::ptrdiff_t>(last),
                       mp3.end());
    // The same header with a whole frame's worth of junk after it, at the end
    std::vector<uint8_t> trailing = mp3;
    trailing.insert(trailing.end(), fake.begin(), fake.end());
    trailing.resize(trailing.size() + 622, 0x55);
    for (const std::vector<uint8_t>* data : {&before_last, &trailing}) {
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
            Mp3Decoder dec;
            DecodeOutput out = decode_stream(dec, data->data(), data->size(), chunk);
            CHECK(!out.errored);  // no MP3_STREAM_INFO_CHANGED
            CHECK_EQ(out.decode_errors, 0);
            CHECK_EQ(dec.get_layer(), 3);
            CHECK(outputs_equal(out, ref));
        }
    }

    // Empty calls between chunks change nothing, for Layer II streams whose
    // first frame needs confirmation
    for (const char* name : {"sine_mono_24000_l2.mp2", "sine_stereo_44100_l2.mp2"}) {
        DecodeOutput whole = reference_decode(name);
        CHECK(!whole.errored);
        for (size_t chunk : {static_cast<size_t>(7), static_cast<size_t>(100)}) {
            DecodeOutput polled = decode_with_empty_polls(read_file(name), chunk);
            CHECK(!polled.errored);
            CHECK_EQ(polled.info_ready_events, 1);
            if (!outputs_equal(whole, polled)) {
                std::printf("    %s chunk=%zu with empty calls: %zu samples vs %zu\n", name, chunk,
                            polled.pcm.size(), whole.pcm.size());
                return false;
            }
        }
    }

    // A Layer III stream switching to Layer II, polled with empty calls: the
    // unconfirmed switch is kept while its frame is still arriving
    {
        std::vector<uint8_t> combined = mp3;
        std::vector<uint8_t> second = read_file("sine_stereo_44100_l2.mp2");
        CHECK(!second.empty());
        combined.insert(combined.end(), second.begin(), second.end());
        DecodeOutput plain = decode_with_empty_polls(combined, SIZE_MAX, false);
        CHECK(!plain.errored);
        DecodeOutput ref_second = reference_decode("sine_stereo_44100_l2.mp2");
        CHECK(plain.pcm.size() == ref.pcm.size() + ref_second.pcm.size());
        for (size_t chunk : {static_cast<size_t>(7), static_cast<size_t>(100)}) {
            DecodeOutput polled = decode_with_empty_polls(combined, chunk);
            CHECK(!polled.errored);
            if (!outputs_equal(plain, polled)) {
                std::printf("    layer switch chunk=%zu with empty calls: %zu samples vs %zu\n",
                            chunk, polled.pcm.size(), plain.pcm.size());
                return false;
            }
        }
    }

    // A tag confirming a one-frame Layer II stream's first frame stays a tag
    // once the frame is decoded, even when its first bytes were buffered with
    // the frame: a frame header inside it is skipped, not decoded
    {
        std::vector<uint8_t> l2 = read_file("sine_stereo_44100_l2.mp2");
        CHECK(l2.size() > 700);
        const size_t len = (144 * 192 * 1000) / 44100 + ((l2[2] >> 1) & 1);
        const std::vector<uint8_t> one(l2.begin(), l2.begin() + static_cast<std::ptrdiff_t>(len));
        std::vector<uint8_t> two = one;
        two.insert(two.end(), one.begin(), one.end());
        Mp3Decoder dec_two;
        DecodeOutput expected = decode_stream(dec_two, two.data(), two.size());
        CHECK(!expected.errored);
        CHECK_EQ(expected.pcm.size(), 2 * 1152U * 2);

        std::vector<uint8_t> id3v1 = {'T', 'A', 'G'};
        id3v1.resize(128, 0x20);
        std::vector<uint8_t> id3v2 = {'I', 'D', '3', 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 32};
        id3v2.resize(10 + 32, 0x20);
        for (size_t i = 0; i < fake.size(); i++) {
            id3v1[8 + i] = fake[i];
            id3v2[10 + i] = fake[i];
        }
        for (const std::vector<uint8_t>* tag : {&id3v1, &id3v2}) {
            std::vector<uint8_t> data = one;
            data.insert(data.end(), tag->begin(), tag->end());
            data.insert(data.end(), one.begin(), one.end());
            for (size_t chunk : {SIZE_MAX, static_cast<size_t>(1), static_cast<size_t>(7),
                                 static_cast<size_t>(100)}) {
                Mp3Decoder dec;
                DecodeOutput out = decode_stream(dec, data.data(), data.size(), chunk);
                CHECK(!out.errored);
                CHECK_EQ(out.decode_errors, 0);
                if (!outputs_equal(out, expected)) {
                    std::printf("    %s tag chunk=%zu: %zu samples vs %zu\n",
                                tag == &id3v1 ? "ID3v1" : "ID3v2", chunk, out.pcm.size(),
                                expected.pcm.size());
                    return false;
                }
            }
        }
    }

    // A resync inside a long unconfirmed candidate can leave more than a tag's
    // start behind a decoded frame: here a whole tag and the next frame's
    // start. The tag goes and the audio after it stays. The candidate is a
    // Layer II header (626-byte frame) before a frame; the next 4 bytes after
    // its frame do not confirm it
    {
        std::vector<size_t> starts;
        for (size_t off = 0; off < mp3.size();) {
            const size_t len = frame_length_at(mp3.data() + off, mp3.size() - off);
            CHECK(len > 0);
            starts.push_back(off);
            off += len;
        }
        CHECK(starts.size() > 8);
        const size_t k = starts.size() / 2;
        const size_t len_k = starts[k + 1] - starts[k];
        CHECK(fake.size() + len_k + 128 + 16 < 626);  // tag and more audio inside

        std::vector<uint8_t> id3v1 = {'T', 'A', 'G'};
        id3v1.resize(128, 0x20);
        std::vector<uint8_t> id3v2 = {'I', 'D', '3', 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 32};
        id3v2.resize(10 + 32, 0x20);
        for (const std::vector<uint8_t>* tag : {&id3v1, &id3v2}) {
            std::vector<uint8_t> data(mp3.begin(),
                                      mp3.begin() + static_cast<std::ptrdiff_t>(starts[k]));
            data.insert(data.end(), fake.begin(), fake.end());
            data.insert(data.end(), mp3.begin() + static_cast<std::ptrdiff_t>(starts[k]),
                        mp3.begin() + static_cast<std::ptrdiff_t>(starts[k + 1]));
            data.insert(data.end(), tag->begin(), tag->end());
            data.insert(data.end(), mp3.begin() + static_cast<std::ptrdiff_t>(starts[k + 1]),
                        mp3.end());
            for (size_t chunk : {SIZE_MAX, static_cast<size_t>(97)}) {
                Mp3Decoder dec;
                DecodeOutput out = decode_stream(dec, data.data(), data.size(), chunk);
                CHECK(!out.errored);
                CHECK_EQ(out.decode_errors, 0);
                if (!outputs_equal(out, ref)) {
                    std::printf("    %s tag after resync chunk=%zu: %zu samples vs %zu\n",
                                tag == &id3v1 ? "ID3v1" : "ID3v2", chunk, out.pcm.size(),
                                ref.pcm.size());
                    return false;
                }
            }
        }
    }

    // A Layer II to Layer III switch whose first frame is a Xing/Info frame,
    // confirmed by a tag: the tag is skipped once the Info frame is, so a
    // frame header inside it is not decoded
    {
        std::vector<uint8_t> l2 = read_file("sine_stereo_44100_l2.mp2");
        std::vector<uint8_t> xing = read_file("sine_stereo_44100.mp3");
        CHECK(l2.size() > 700);
        CHECK(!xing.empty());
        const size_t info_len = frame_length_at(xing.data(), xing.size());
        CHECK(info_len > 0);
        CHECK(info_len + 4 < xing.size());
        std::vector<uint8_t> plain = l2;
        plain.insert(plain.end(), xing.begin(), xing.end());
        DecodeOutput expected = decode_with_empty_polls(plain, SIZE_MAX, false);
        CHECK(!expected.errored);

        // The tag holds the stream's second frame header
        std::vector<uint8_t> id3v1 = {'T', 'A', 'G'};
        id3v1.resize(128, 0x20);
        for (size_t i = 0; i < 4; i++) {
            id3v1[8 + i] = xing[info_len + i];
        }
        std::vector<uint8_t> data = l2;
        data.insert(data.end(), xing.begin(), xing.begin() + static_cast<std::ptrdiff_t>(info_len));
        data.insert(data.end(), id3v1.begin(), id3v1.end());
        data.insert(data.end(), xing.begin() + static_cast<std::ptrdiff_t>(info_len), xing.end());
        for (size_t chunk : {static_cast<size_t>(7), static_cast<size_t>(100)}) {
            DecodeOutput out = decode_with_empty_polls(data, chunk, false);
            CHECK(!out.errored);
            CHECK_EQ(out.decode_errors, 0);
            CHECK_EQ(out.info_changed_events, 1);
            if (!outputs_equal(out, expected)) {
                std::printf("    Info frame then tag chunk=%zu: %zu samples vs %zu\n", chunk,
                            out.pcm.size(), expected.pcm.size());
                return false;
            }
        }
    }

    // A corrupt first frame (every allocation 15: over-allocated) is dropped
    // alone, whether the input comes whole or in chunks: the next frame's
    // header, already buffered to confirm the first, is kept
    std::vector<uint8_t> mp2 = read_file("sine_stereo_44100_l2.mp2");
    CHECK(mp2.size() > 16);
    for (size_t b = 4; b < 12; b++) {
        mp2[b] = 0xFF;
    }
    Mp3Decoder dec_whole;
    DecodeOutput whole = decode_stream(dec_whole, mp2.data(), mp2.size());
    CHECK(!whole.errored);
    CHECK_EQ(whole.decode_errors, 1);
    for (size_t chunk : {static_cast<size_t>(7), static_cast<size_t>(100)}) {
        Mp3Decoder dec;
        DecodeOutput out = decode_stream(dec, mp2.data(), mp2.size(), chunk);
        CHECK(!out.errored);
        CHECK_EQ(out.decode_errors, 1);
        CHECK(outputs_equal(out, whole));
    }
    return true;
}

// A Layer III stream followed by a Layer II stream with the same sample rate,
// channel count and MPEG version: the layer change alone is a format change
// (samples per frame and the decode path differ), reported once at the seam,
// and the Layer II stream then decodes exactly as it does standalone.
static bool test_layer_change() {
    std::vector<uint8_t> combined = read_file("sine_stereo_44100_noxing.mp3");
    std::vector<uint8_t> second = read_file("sine_stereo_44100_l2.mp2");
    CHECK(!combined.empty());
    CHECK(!second.empty());
    combined.insert(combined.end(), second.begin(), second.end());

    DecodeOutput ref_second = reference_decode("sine_stereo_44100_l2.mp2");
    CHECK(!ref_second.errored);

    Mp3Decoder dec;
    std::vector<int16_t> buf(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
    uint8_t* out = reinterpret_cast<uint8_t*>(buf.data());
    const size_t out_size = buf.size() * sizeof(int16_t);

    size_t changes = 0;
    uint8_t layer_before = 0;
    std::vector<int16_t> after;
    size_t off = 0;
    const size_t max_calls = 64 * (combined.size() + 1024);
    for (size_t calls = 0; calls < max_calls; calls++) {
        size_t consumed = 0;
        size_t samples = 0;
        Mp3Result r = dec.decode(combined.data() + off, combined.size() - off, out, out_size,
                                 consumed, samples);
        off += consumed;
        if (r == micro_mp3::MP3_STREAM_INFO_READY) {
            layer_before = dec.get_layer();
            continue;
        }
        if (r == micro_mp3::MP3_STREAM_INFO_CHANGED) {
            changes++;
            CHECK_EQ(dec.get_layer(), 2);
            CHECK_EQ(dec.get_sample_rate(), 44100u);
            CHECK_EQ(dec.get_channels(), 2);
            CHECK_EQ(dec.get_version(), micro_mp3::MP3_MPEG1);
            CHECK_EQ(dec.get_samples_per_frame(), 1152);
            continue;
        }
        CHECK(r >= 0);
        if (changes > 0) {
            after.insert(after.end(), buf.data(), buf.data() + samples * 2);
        }
        if (consumed == 0 && samples == 0) {
            break;
        }
    }
    CHECK_EQ(layer_before, 3);
    CHECK_EQ(changes, 1u);
    CHECK(after == ref_second.pcm);
    return true;
}

// Layer I and II frames inserted between two frames of a Layer III stream: the
// stream goes on as if nothing had happened, although its next frames refer to
// main data from before the switch and Layer I/II frames are unpacked into the
// bit reservoir that holds it. Only the synthesis filterbank's history (480
// samples) differs after the seam. Covers dropped (over-allocated) frames too.
static bool test_layer3_resumes() {
    struct Case {
        const char* layer3;
        const char* layer2;
        int channels;
        bool lsf;
        size_t step;  // frames between the places tried
    };
    // The VBR stream refers back furthest, so it is tried most densely
    static const Case CASES[] = {
        {"sine_stereo_44100_vbr.mp3", "sine_stereo_44100_l2.mp2", 2, false, 2},
        {"sine_stereo_44100_noxing.mp3", "sine_stereo_44100_l2.mp2", 2, false, 7},
        {"sine_mono_24000_8kbps.mp3", "sine_mono_24000_l2.mp2", 1, true, 7},
    };
    for (const Case& c : CASES) {
        std::vector<uint8_t> mp3 = read_file(c.layer3);
        const std::vector<uint8_t> layer2 = read_file(c.layer2);
        CHECK(!mp3.empty());
        CHECK(layer2.size() > 1000);
        // Drop the first frame: a Xing/Info header would bring gapless trimming
        mp3.erase(mp3.begin(), mp3.begin() + static_cast<std::ptrdiff_t>(
                                                 frame_length_at(mp3.data(), mp3.size())));
        const DecodeOutput ref = decode_with_empty_polls(mp3, SIZE_MAX, false);
        CHECK(!ref.errored);

        // The second Layer II frame with every allocation set to its maximum
        std::vector<uint8_t> dropped = layer2;
        size_t second = 4;
        while (dropped[second] != layer2[0] || dropped[second + 1] != layer2[1]) {
            second++;
            CHECK(second + 20 < dropped.size());
        }
        for (size_t i = second + 4; i < second + 20; i++) {
            dropped[i] = 0xFF;
        }
        const std::vector<uint8_t> inserts[] = {layer2, dropped,
                                                make_layer1_stream(c.channels, 10, false, c.lsf)};

        std::vector<size_t> starts;
        for (size_t pos = 0; pos + 4 <= mp3.size();) {
            const size_t len = frame_length_at(mp3.data() + pos, mp3.size() - pos);
            if (len < 4) {
                break;
            }
            starts.push_back(pos);
            pos += len;
        }
        CHECK(starts.size() > 12);
        const size_t frame_samples = static_cast<size_t>(c.lsf ? 576 : 1152);

        for (size_t which = 0; which < 3; which++) {
            for (size_t cut = 3; cut + 3 < starts.size(); cut += c.step) {
                const std::ptrdiff_t at = static_cast<std::ptrdiff_t>(starts[cut]);
                std::vector<uint8_t> data(mp3.begin(), mp3.begin() + at);
                data.insert(data.end(), inserts[which].begin(), inserts[which].end());
                data.insert(data.end(), mp3.begin() + at, mp3.end());
                const DecodeOutput out = decode_with_empty_polls(data, SIZE_MAX, false);
                CHECK(!out.errored);
                CHECK_EQ(out.info_changed_events, 2);
                CHECK_EQ(out.decode_errors, ref.decode_errors + (which == 1 ? 1 : 0));

                const size_t tail =
                    ((starts.size() - cut) * frame_samples - 480) * static_cast<size_t>(c.channels);
                CHECK(tail < ref.pcm.size() && tail < out.pcm.size());
                if (!std::equal(ref.pcm.end() - static_cast<std::ptrdiff_t>(tail), ref.pcm.end(),
                                out.pcm.end() - static_cast<std::ptrdiff_t>(tail))) {
                    std::printf("    %s: insert %zu at frame %zu changes the audio after it\n",
                                c.layer3, which, cut);
                    return false;
                }
            }
        }
    }
    return true;
}

#else

// Without MICRO_MP3_LAYER12, Layer I and II frames are not recognized: a
// Layer I or II stream decodes to nothing (no stream is found), and one that
// follows a Layer III stream is skipped like junk, with no format change, so
// the Layer III audio comes out exactly as it does alone.
static bool test_layer12_disabled() {
#ifdef MICRO_MP3_FREE_FORMAT
    CHECK_EQ(micro_mp3::MP3_INPUT_BUFFER_SIZE, 2920U);
#else
    CHECK_EQ(micro_mp3::MP3_INPUT_BUFFER_SIZE, 1536U);
#endif
    const std::vector<uint8_t> streams[] = {read_file("sine_stereo_44100_l2.mp2"),
                                            make_layer1_stream(2, 40), make_layer2_stream(2, 20)};
    for (const std::vector<uint8_t>& stream : streams) {
        CHECK(!stream.empty());
        Mp3Decoder dec;
        DecodeOutput out = decode_stream(dec, stream.data(), stream.size());
        CHECK(!out.header_ready);
        CHECK(out.pcm.empty());
    }

    std::vector<uint8_t> combined = read_file("sine_stereo_44100_noxing.mp3");
    std::vector<uint8_t> second = read_file("sine_stereo_44100_l2.mp2");
    CHECK(!combined.empty());
    combined.insert(combined.end(), second.begin(), second.end());
    DecodeOutput ref = reference_decode("sine_stereo_44100_noxing.mp3");
    CHECK(!ref.errored);
    Mp3Decoder dec;
    DecodeOutput out = decode_stream(dec, combined.data(), combined.size());
    CHECK(!out.errored);  // no MP3_STREAM_INFO_CHANGED
    CHECK_EQ(dec.get_layer(), 3);
    CHECK(outputs_equal(out, ref));
    return true;
}
#endif

// Equalizer accessor contract and decode-under-EQ coverage: the default is
// flat, set_equalizer()/get_equalizer() round-trip every preset, and a
// non-flat preset still decodes the full stream (same PCM length, different
// samples). Also pins the format constants (bit depth, bytes per sample,
// recommended output buffer size).
static bool test_equalizer_presets() {
    Mp3Decoder dec;
    CHECK_EQ(dec.get_equalizer(), micro_mp3::MP3_EQ_FLAT);
    CHECK_EQ(dec.get_bit_depth(), 16);
    CHECK_EQ(dec.get_bytes_per_sample(), 2);
    CHECK_EQ(dec.get_min_output_buffer_bytes(), micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES);

    for (uint8_t eq = micro_mp3::MP3_EQ_FLAT; eq <= micro_mp3::MP3_EQ_TALK; eq++) {
        dec.set_equalizer(static_cast<micro_mp3::Mp3Equalizer>(eq));
        CHECK_EQ(dec.get_equalizer(), eq);
    }

    std::vector<uint8_t> data = read_file(FIXTURES[0].file);
    CHECK(!data.empty());

    Mp3Decoder dec_flat;
    DecodeOutput ref = decode_stream(dec_flat, data.data(), data.size());
    CHECK(!ref.errored);
    CHECK(!ref.pcm.empty());

    Mp3Decoder dec_bass;
    dec_bass.set_equalizer(micro_mp3::MP3_EQ_BASS_BOOST);
    DecodeOutput boosted = decode_stream(dec_bass, data.data(), data.size());
    CHECK(!boosted.errored);
    CHECK_EQ(boosted.pcm.size(), ref.pcm.size());
    CHECK(boosted.pcm != ref.pcm);

#ifdef MICRO_MP3_LAYER12
    // Layers I and II go through the same equalizer: every non-flat preset
    // changes their output and keeps its length
    const std::vector<uint8_t> streams[] = {make_layer1_stream(2, 40),
                                            read_file("sine_stereo_44100_l2.mp2")};
    for (const std::vector<uint8_t>& stream : streams) {
        CHECK(!stream.empty());
        Mp3Decoder flat;
        DecodeOutput flat_out = decode_stream(flat, stream.data(), stream.size());
        CHECK(!flat_out.errored);
        for (uint8_t eq = micro_mp3::MP3_EQ_BASS_BOOST; eq <= micro_mp3::MP3_EQ_TALK; eq++) {
            Mp3Decoder dec_eq;
            dec_eq.set_equalizer(static_cast<micro_mp3::Mp3Equalizer>(eq));
            DecodeOutput eq_out = decode_stream(dec_eq, stream.data(), stream.size());
            CHECK(!eq_out.errored);
            CHECK_EQ(eq_out.pcm.size(), flat_out.pcm.size());
            CHECK(eq_out.pcm != flat_out.pcm);
        }
    }
#endif
    return true;
}

// ============================================================================
// Runner
// ============================================================================

// ============================================================================
// Partial output (output buffers smaller than an MP3 frame)
// ============================================================================

struct PartialStats {
    size_t pending_at_input_end{0};  // samples pending when the input ran out
    size_t after_input_end{0};       // samples output by calls with a null input
    size_t held_frames_decoded{0};   // frames decoded by a null-input call (a one-frame
                                     // stream, confirmed only once the input ran out)
    size_t format_changes{0};        // MP3_STREAM_INFO_CHANGED returns
};

// Output size for decode_partial() that changes on every call: 1 to 1153 frames,
// from a fixed pseudo-random sequence
static constexpr size_t kVaryingFrames = SIZE_MAX;

// Decode `data` with an output buffer of `output_frames` frames (0 = the
// recommended MP3_MIN_OUTPUT_BUFFER_BYTES, kVaryingFrames = a new size on every
// call), offering at most `chunk` input bytes per call, and check the
// partial-output contract on every call:
//   - no call outputs more than the buffer holds
//   - a call that outputs samples fills the buffer, or leaves nothing pending
//   - a call made while samples are pending consumes nothing, returns MP3_OK
//     and fills the buffer with them (or outputs all of them, if fewer), and
//     get_pending_samples() drops by that much
//   - MP3_NEED_MORE_DATA and MP3_STREAM_INFO_CHANGED come only when nothing is
//     pending, and the stream ends (MP3_OK, nothing consumed or output, no
//     input left) only when nothing is pending
// After the last input the loop drains with a null input. Format changes are
// followed (the output buffer is resized for the new channel count).
static bool decode_partial(const std::vector<uint8_t>& data, size_t output_frames, size_t chunk,
                           micro_mp3::Mp3Equalizer eq, std::vector<int16_t>& pcm,
                           PartialStats& stats) {
    Mp3Decoder dec;
    dec.set_equalizer(eq);
    pcm.clear();

    // Allocated at exactly the size passed to decode(), so ASan traps any
    // write past it.
    std::unique_ptr<int16_t[]> buf;
    size_t buf_bytes = 0;
    uint8_t channels = 0;
    uint32_t rng = 0x12345678u;
    auto size_output = [&]() {
        size_t frames = output_frames;
        if (output_frames == kVaryingFrames) {
            rng = (rng * 1664525u) + 1013904223u;
            frames = 1 + ((rng >> 8) % (micro_mp3::MP3_MAX_SAMPLES_PER_FRAME + 1));
        }
        const size_t bytes = (frames == 0) ? micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES
                                           : frames * (channels ? channels : 2) * sizeof(int16_t);
        buf.reset(new int16_t[bytes / sizeof(int16_t)]);
        buf_bytes = bytes;
    };
    size_output();

    size_t off = 0;
    size_t window = chunk;
    bool input_ended = false;
    const size_t max_calls = 64 * (data.size() + 1024);
    for (size_t calls = 0; calls < max_calls; calls++) {
        if (output_frames == kVaryingFrames) {
            size_output();
        }
        const size_t avail = std::min(window, data.size() - off);
        const size_t pending_before = dec.get_pending_samples();
        if (avail == 0 && !input_ended) {
            input_ended = true;
            stats.pending_at_input_end = pending_before;
        }
        size_t consumed = 0;
        size_t samples = 0;
        Mp3Result r =
            dec.decode(avail > 0 ? data.data() + off : nullptr, avail,
                       reinterpret_cast<uint8_t*>(buf.get()), buf_bytes, consumed, samples);
        off += consumed;
        const size_t capacity = buf_bytes / ((channels ? channels : 2) * sizeof(int16_t));
        CHECK(samples <= capacity);
        if (r == micro_mp3::MP3_OK && samples > 0) {
            CHECK(samples == capacity || dec.get_pending_samples() == 0);
        }

        if (pending_before > 0) {
            // Pending output goes out first, before any input is read
            CHECK_EQ(r, micro_mp3::MP3_OK);
            CHECK_EQ(consumed, 0);
            CHECK_EQ(samples, std::min(pending_before, capacity));
            CHECK_EQ(dec.get_pending_samples(), pending_before - samples);
        }

        if (avail == 0) {
            stats.after_input_end += samples;
            if (pending_before == 0 && samples > 0) {
                stats.held_frames_decoded++;
            }
        }

        if (r == micro_mp3::MP3_STREAM_INFO_READY || r == micro_mp3::MP3_STREAM_INFO_CHANGED) {
            CHECK_EQ(samples, 0);
            if (r == micro_mp3::MP3_STREAM_INFO_CHANGED) {
                stats.format_changes++;
            }
            channels = dec.get_channels();
            size_output();
            continue;
        }
        if (r == micro_mp3::MP3_NEED_MORE_DATA) {
            CHECK_EQ(dec.get_pending_samples(), 0);
        }
        if (r < 0) {
            std::printf("    decode returned %d (frames=%zu chunk=%zu)\n", r, output_frames, chunk);
            return false;
        }

        pcm.insert(pcm.end(), buf.get(), buf.get() + (samples * channels));

        if (consumed == 0 && samples == 0) {
            if (off >= data.size()) {
                // End of stream: reported only once nothing is pending
                CHECK_EQ(r, micro_mp3::MP3_OK);
                CHECK_EQ(dec.get_pending_samples(), 0);
                return true;
            }
            window += chunk;  // No progress on a partial window: offer more input
        } else {
            window = chunk;
        }
    }
    std::printf("    no progress (frames=%zu chunk=%zu)\n", output_frames, chunk);
    return false;
}

// Output buffers of 1 frame (the minimum), sizes that split a 32-frame
// synthesis time step (7, 31, 33, 100, 441: 10 ms at 44.1 kHz, and 1 short of
// an MP3 frame), whole steps (32, and 32 short of an MP3 frame), plus small
// input chunks, must produce output byte-identical to the full-buffer decode,
// filling the buffer on every call that outputs pending samples. So must a
// buffer whose size changes on every call (1 to 1153 frames). Gapless start
// and end trims included, for mono and stereo, MPEG-1, MPEG-2 and MPEG-2.5, a non-flat
// equalizer, a mid-stream format change, and metadata tags around the audio.
static bool test_partial_output() {
    struct Case {
        std::string name;
        std::vector<uint8_t> data;
        micro_mp3::Mp3Equalizer eq{micro_mp3::MP3_EQ_FLAT};
    };
    std::vector<Case> cases;
    for (const Fixture& fx : FIXTURES) {
        cases.push_back({fx.file, read_file(fx.file), micro_mp3::MP3_EQ_FLAT});
    }
    cases.push_back(
        {"sine_mono_44100_crc.mp3", read_file("sine_mono_44100_crc.mp3"), micro_mp3::MP3_EQ_FLAT});
    // Granule 1's equalizer runs in a later call than granule 0's; both must use
    // the preset the frame was decoded with
    cases.push_back({"sine_stereo_44100.mp3 (rock EQ)", read_file("sine_stereo_44100.mp3"),
                     micro_mp3::MP3_EQ_ROCK});
    cases.push_back({"sine_stereo_22050.mp3 (talk EQ)", read_file("sine_stereo_22050.mp3"),
                     micro_mp3::MP3_EQ_TALK});
#ifdef MICRO_MP3_LAYER12
    // Layer II's second block is equalized in a later call too
    cases.push_back({"sine_stereo_44100_l2.mp2 (jazz EQ)", read_file("sine_stereo_44100_l2.mp2"),
                     micro_mp3::MP3_EQ_JAZZ});
    cases.push_back(
        {"synthetic Layer II joint stereo", make_layer2_stream(2, 30), micro_mp3::MP3_EQ_FLAT});
    // Layer I: one 12-step block per frame
    cases.push_back({"synthetic Layer I mono", make_layer1_stream(1, 120), micro_mp3::MP3_EQ_FLAT});
    cases.push_back({"synthetic Layer I joint stereo (pop EQ)", make_layer1_stream(2, 120),
                     micro_mp3::MP3_EQ_POP});
#endif
    {
        // MPEG-1 stereo then MPEG-2.5 mono: the change is reported only after
        // the first stream's last frame has been output
        std::vector<uint8_t> combined = read_file("sine_stereo_44100.mp3");
        std::vector<uint8_t> second = read_file("sine_mono_8000.mp3");
        combined.insert(combined.end(), second.begin(), second.end());
        cases.push_back({"stereo 44100 + mono 8000", combined, micro_mp3::MP3_EQ_FLAT});
    }
    {
        // A one-frame stream. Nothing after the frame confirms its header, so
        // the decoder takes the whole input and waits; the first call with no
        // input reports MP3_STREAM_INFO_READY and holds the frame back
        // undecoded, and the drain loop must call again to get it.
        std::vector<uint8_t> second = read_file("sine_mono_8000.mp3");
        const size_t info_len = frame_length_at(second.data(), second.size());
        CHECK(info_len > 0);
        const size_t audio_len =
            frame_length_at(second.data() + info_len, second.size() - info_len);
        CHECK(audio_len > 0);
        std::vector<uint8_t> one(
            second.begin() + static_cast<std::ptrdiff_t>(info_len),
            second.begin() + static_cast<std::ptrdiff_t>(info_len + audio_len));
        cases.push_back({"one mono 8000 frame", one, micro_mp3::MP3_EQ_FLAT});
    }
    {
        // ID3v2 before the audio, ID3v1 after it: the last frame's pending
        // output goes out before the trailing tag is read
        std::vector<uint8_t> tagged = {'I', 'D', '3', 4, 0, 0, 0, 0, 1, 0};  // 128-byte body
        tagged.resize(tagged.size() + 128, 0);
        std::vector<uint8_t> audio = read_file("sine_stereo_44100.mp3");
        tagged.insert(tagged.end(), audio.begin(), audio.end());
        std::vector<uint8_t> id3v1 = {'T', 'A', 'G'};
        id3v1.resize(128, 0x20);
        tagged.insert(tagged.end(), id3v1.begin(), id3v1.end());
        cases.push_back({"ID3v2 + stereo 44100 + ID3v1", tagged, micro_mp3::MP3_EQ_FLAT});
    }

    size_t compared = 0;
    size_t runs_per_case = 0;
    size_t null_drain_runs = 0;
    size_t held_frame_runs = 0;
    for (const Case& c : cases) {
        CHECK(!c.data.empty());

        std::vector<int16_t> ref;
        PartialStats ref_stats;
        if (!decode_partial(c.data, 0, SIZE_MAX, c.eq, ref, ref_stats)) {
            std::printf("    %s: reference decode failed\n", c.name.c_str());
            return false;
        }
        CHECK(!ref.empty());

        // Frames per MP3 frame, from the stream's first frame header
        Mp3Decoder probe;
        std::vector<int16_t> scratch(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
        size_t consumed = 0;
        size_t samples = 0;
        size_t off = 0;
        for (int i = 0; i < 100 && probe.get_samples_per_frame() == 0; i++) {
            Mp3Result r = probe.decode(c.data.data() + off, c.data.size() - off,
                                       reinterpret_cast<uint8_t*>(scratch.data()),
                                       scratch.size() * sizeof(int16_t), consumed, samples);
            CHECK(r >= 0);
            off += consumed;
        }
        const size_t spf = probe.get_samples_per_frame();
        CHECK(spf > 0);

        struct Run {
            size_t frames;
            size_t chunk;
        };
        const Run runs[] = {
            {1, SIZE_MAX},        {7, SIZE_MAX},   {31, SIZE_MAX},  {32, SIZE_MAX},
            {33, SIZE_MAX},       {100, SIZE_MAX}, {441, SIZE_MAX}, {spf - 1, SIZE_MAX},
            {spf - 32, SIZE_MAX}, {33, 37},        {7, 37},         {kVaryingFrames, SIZE_MAX},
            {kVaryingFrames, 37}};
        runs_per_case = sizeof(runs) / sizeof(runs[0]);
        for (const Run& run : runs) {
            std::vector<int16_t> pcm;
            PartialStats stats;
            if (!decode_partial(c.data, run.frames, run.chunk, c.eq, pcm, stats)) {
                std::printf("    %s: frames=%zu chunk=%zu failed\n", c.name.c_str(), run.frames,
                            run.chunk);
                return false;
            }
            if (pcm != ref) {
                size_t first = 0;
                while (first < pcm.size() && first < ref.size() && pcm[first] == ref[first]) {
                    first++;
                }
                std::printf("    %s: frames=%zu chunk=%zu: %zu samples vs %zu, first "
                            "difference at %zu\n",
                            c.name.c_str(), run.frames, run.chunk, pcm.size(), ref.size(), first);
                return false;
            }
            CHECK_EQ(stats.format_changes, ref_stats.format_changes);
            // After the input ran out, the null-input calls output exactly what
            // was pending then. A one-frame stream's frame, held back until a
            // call with no input confirms its header, is the one exception:
            // nothing was pending, and its samples come out after the input ran
            // out.
            if (stats.held_frames_decoded == 0) {
                CHECK_EQ(stats.after_input_end, stats.pending_at_input_end);
                if (stats.after_input_end > 0) {
                    null_drain_runs++;
                }
            } else {
                CHECK_EQ(stats.held_frames_decoded, 1);
                CHECK_EQ(stats.pending_at_input_end, 0);
                CHECK(stats.after_input_end > 0);
                held_frame_runs++;
            }
            compared++;
        }
    }
    // Guard against a vacuous pass, and make sure the null-input drain ran and a
    // frame held back at the end of the input was decoded
    CHECK_EQ(compared, cases.size() * runs_per_case);
    CHECK(null_drain_runs > 0);
    CHECK(held_frame_runs > 0);

    // reset() while part of a split time step waits in the step buffer: the
    // next stream decodes as if the decoder were new
    {
        const std::vector<uint8_t> data = read_file("sine_stereo_44100.mp3");
        std::vector<int16_t> ref;
        PartialStats ref_stats;
        CHECK(decode_partial(data, 0, SIZE_MAX, micro_mp3::MP3_EQ_FLAT, ref, ref_stats));

        Mp3Decoder dec;
        int16_t small[7 * 2];
        size_t off = 0;
        size_t consumed = 0;
        size_t samples = 0;
        // With a 7-frame buffer every step is copied out through the step
        // buffer. The third call's 7 frames end partway through a step (after
        // the start trim, the kept frames begin at frame 1105 % 32 = 17 of a
        // step, so they end at 17 + 21 = 38, 6 frames into the next one)
        size_t calls_with_output = 0;
        for (int i = 0; i < 1000 && calls_with_output < 3; i++) {
            Mp3Result r =
                dec.decode(data.data() + off, data.size() - off, reinterpret_cast<uint8_t*>(small),
                           sizeof(small), consumed, samples);
            CHECK(r >= 0);
            off += consumed;
            if (samples > 0) {
                CHECK_EQ(samples, 7);
                calls_with_output++;
            }
        }
        CHECK_EQ(calls_with_output, 3);
        CHECK(dec.get_pending_samples() > 0);
        dec.reset();
        CHECK_EQ(dec.get_pending_samples(), 0);

        std::vector<int16_t> out(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
        std::vector<int16_t> pcm;
        off = 0;
        for (size_t calls = 0; calls < 100000; calls++) {
            const size_t avail = data.size() - off;
            Mp3Result r = dec.decode(avail > 0 ? data.data() + off : nullptr, avail,
                                     reinterpret_cast<uint8_t*>(out.data()),
                                     out.size() * sizeof(int16_t), consumed, samples);
            CHECK(r >= 0);
            off += consumed;
            pcm.insert(pcm.end(), out.begin(),
                       out.begin() + static_cast<std::ptrdiff_t>(samples * dec.get_channels()));
            if (r == micro_mp3::MP3_OK && consumed == 0 && samples == 0) {
                break;
            }
        }
        CHECK(pcm == ref);
    }
    return true;
}

// A call that consumes and outputs nothing (MP3_OK or MP3_NEED_MORE_DATA) must
// mean the decoder can go no further without more input: callers stop or refill
// on it. Feed each stream in fixed chunks, the way a caller that refills by
// replacing its buffer would, and fail if a call returns that while input is
// still offered. Then drain with null input until a call makes no progress.
// The output must match the whole-input decode. The streams make the decoder
// resync inside its internal buffer (garbage between frames, an APE-looking
// fragment that is not a tag) and hold a frame back across a format change.
static bool decode_strict(const std::vector<uint8_t>& data, size_t chunk, size_t output_frames,
                          std::vector<int16_t>& pcm) {
    Mp3Decoder dec;
    pcm.clear();
    std::unique_ptr<int16_t[]> buf;
    size_t buf_bytes = 0;
    uint8_t channels = 0;
    auto size_output = [&]() {
        buf_bytes = (output_frames == 0)
                        ? micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES
                        : output_frames * (channels ? channels : 2) * sizeof(int16_t);
        buf.reset(new int16_t[buf_bytes / sizeof(int16_t)]);
    };
    size_output();

    size_t off = 0;
    size_t calls = 0;
    const size_t max_calls = 64 * (data.size() + 1024);
    bool input_done = false;
    while (calls++ < max_calls) {
        // Within a chunk, call until it is used up; then move to the next one.
        // Clamp rather than add: off + chunk would wrap for chunk == SIZE_MAX.
        const size_t avail = std::min(chunk, data.size() - off);
        size_t consumed = 0;
        size_t samples = 0;
        Mp3Result r =
            dec.decode(avail > 0 ? data.data() + off : nullptr, avail,
                       reinterpret_cast<uint8_t*>(buf.get()), buf_bytes, consumed, samples);
        off += consumed;
        if (r == micro_mp3::MP3_STREAM_INFO_READY || r == micro_mp3::MP3_STREAM_INFO_CHANGED) {
            channels = dec.get_channels();
            size_output();
            continue;
        }
        if (r == micro_mp3::MP3_DECODE_ERROR) {
            continue;
        }
        if (r < 0) {
            std::printf("    decode returned %d (chunk=%zu frames=%zu)\n", r, chunk, output_frames);
            return false;
        }
        pcm.insert(pcm.end(), buf.get(), buf.get() + (samples * channels));
        if (consumed == 0 && samples == 0) {
            if (avail > 0) {
                std::printf("    no progress with %zu bytes offered at %zu (chunk=%zu "
                            "frames=%zu)\n",
                            avail, off, chunk, output_frames);
                return false;
            }
            input_done = true;
            break;
        }
    }
    CHECK(input_done);
    CHECK_EQ(dec.get_pending_samples(), 0);
    return true;
}

static bool test_progress_contract() {
    std::vector<std::pair<std::string, std::vector<uint8_t>>> streams;
    {
        // Garbage that starts like a sync word between frames, every 10 frames
        std::vector<uint8_t> src = read_file("sine_stereo_44100_noxing.mp3");
        CHECK(!src.empty());
        std::vector<uint8_t> out;
        size_t pos = 0;
        size_t frames = 0;
        while (pos + 4 <= src.size()) {
            const size_t flen = frame_length_at(src.data() + pos, src.size() - pos);
            if (flen == 0 || pos + flen > src.size()) {
                break;
            }
            out.insert(out.end(), src.begin() + static_cast<std::ptrdiff_t>(pos),
                       src.begin() + static_cast<std::ptrdiff_t>(pos + flen));
            pos += flen;
            if (++frames % 10 == 0) {
                const uint8_t garbage[] = {0xFF, 0x00, 0x00, 0x00};
                out.insert(out.end(), garbage, garbage + sizeof(garbage));
            }
        }
        CHECK(frames > 20);
        streams.emplace_back("noxing stereo + FF 00 00 00 every 10 frames", out);
    }
    {
        // An "APETAGEX" fragment that is not a valid APE block, between frames
        std::vector<uint8_t> src = read_file("sine_mono_24000_8kbps.mp3");
        CHECK(!src.empty());
        size_t pos = 0;
        for (int i = 0; i < 8; i++) {
            const size_t flen = frame_length_at(src.data() + pos, src.size() - pos);
            CHECK(flen > 0);
            pos += flen;
        }
        std::vector<uint8_t> out(src.begin(), src.begin() + static_cast<std::ptrdiff_t>(pos));
        const char* ape = "APETAGEX";
        out.insert(out.end(), ape, ape + 8);
        out.insert(out.end(), src.begin() + static_cast<std::ptrdiff_t>(pos), src.end());
        streams.emplace_back("8 kbps mono + broken APETAGEX", out);
    }
    {
        // Stream 2's Info frame arrives after a format change
        std::vector<uint8_t> combined = read_file("sine_stereo_44100.mp3");
        std::vector<uint8_t> second = read_file("sine_mono_8000.mp3");
        CHECK(!combined.empty() && !second.empty());
        combined.insert(combined.end(), second.begin(), second.end());
        streams.emplace_back("stereo 44100 + mono 8000", combined);
    }

    size_t compared = 0;
    for (const auto& st : streams) {
        std::vector<int16_t> ref;
        if (!decode_strict(st.second, SIZE_MAX, 0, ref)) {
            std::printf("    %s: whole-input decode failed\n", st.first.c_str());
            return false;
        }
        CHECK(!ref.empty());
        const size_t chunks[] = {1, 2, 3, 5, 7, 13, 16, 37, 64, 101, 257, 1000};
        for (size_t chunk : chunks) {
            for (size_t frames :
                 {static_cast<size_t>(0), static_cast<size_t>(7), static_cast<size_t>(33)}) {
                std::vector<int16_t> pcm;
                if (!decode_strict(st.second, chunk, frames, pcm)) {
                    std::printf("    %s: chunk=%zu frames=%zu failed\n", st.first.c_str(), chunk,
                                frames);
                    return false;
                }
                if (pcm != ref) {
                    std::printf("    %s: chunk=%zu frames=%zu: %zu samples vs %zu\n",
                                st.first.c_str(), chunk, frames, pcm.size(), ref.size());
                    return false;
                }
                compared++;
            }
        }
    }
    CHECK_EQ(compared, streams.size() * 12 * 3);
    return true;
}

// The files' bytes one after the other
static std::vector<uint8_t> join_bytes(std::initializer_list<std::vector<uint8_t>> parts) {
    std::vector<uint8_t> out;
    for (const std::vector<uint8_t>& part : parts) {
        out.insert(out.end(), part.begin(), part.end());
    }
    return out;
}

// Decode `data` whole, in chunks, and in chunks with empty calls between them.
// All must succeed and give the same PCM, returned in `out`.
static bool decode_joined(const char* name, const std::vector<uint8_t>& data, DecodeOutput& out) {
    Mp3Decoder whole;
    out = decode_stream(whole, data.data(), data.size());
    bool ok = !out.errored;
    for (size_t chunk : {static_cast<size_t>(100), static_cast<size_t>(1)}) {
        Mp3Decoder dec;
        const DecodeOutput chunked = decode_stream(dec, data.data(), data.size(), chunk);
        ok = ok && !chunked.errored && outputs_equal(out, chunked);
    }
    const DecodeOutput polled = decode_with_empty_polls(data, 100);
    ok = ok && !polled.errored && polled.info_changed_events == 0 && polled.pcm == out.pcm;
    if (!ok) {
        std::printf("    %s: error, or output depends on the input's chunks\n", name);
    }
    return ok;
}

// Check that `pcm` is `first` and then `second`. The first `blend` samples of
// `second` are not compared: with no Xing/Info header there is no start trim to
// drop the frame that the end of the first track still overlaps.
static bool is_joined(const char* name, const std::vector<int16_t>& pcm,
                      const std::vector<int16_t>& first, const std::vector<int16_t>& second,
                      size_t blend = 0) {
    const std::ptrdiff_t skip = static_cast<std::ptrdiff_t>(blend);
    const std::ptrdiff_t split = static_cast<std::ptrdiff_t>(first.size());
    if (pcm.size() != first.size() + second.size() ||
        !std::equal(first.begin(), first.end(), pcm.begin()) ||
        !std::equal(second.begin() + skip, second.end(), pcm.begin() + split + skip)) {
        std::printf("    %s: %zu samples, expected %zu + %zu, or their content differs\n", name,
                    pcm.size(), first.size(), second.size());
        return false;
    }
    return true;
}

// Files of one format joined end to end must all play, each with its own
// gapless trims: a Xing/Info header, a tag, or the frame after the last one the
// header counted starts a new track.
static bool test_joined_tracks() {
    const std::vector<uint8_t> xing = read_file("sine_stereo_44100.mp3");
    const std::vector<uint8_t> plain = read_file("sine_stereo_44100_noxing.mp3");
    CHECK(!xing.empty() && !plain.empty());
    const DecodeOutput xing_ref = reference_decode("sine_stereo_44100.mp3");
    const DecodeOutput plain_ref = reference_decode("sine_stereo_44100_noxing.mp3");
    CHECK_EQ(xing_ref.pcm.size(), 2 * 88200);
    CHECK_EQ(plain_ref.pcm.size(), 2 * 89856);
    // The first frame after a joint without a start trim (stereo samples)
    const size_t blend = static_cast<size_t>(2) * 1152;

    std::vector<uint8_t> id3v1 = {'T', 'A', 'G'};
    id3v1.resize(128, 0x20);
    const std::vector<uint8_t> id3v2 = {'I', 'D', '3', 4, 0, 0, 0, 0, 0, 0};
    // An APE tag without items: header (flags bit 29) and footer
    std::vector<uint8_t> ape_footer = {'A', 'P',  'E',  'T', 'A', 'G', 'E',
                                       'X', 0xD0, 0x07, 0,   0,   32};
    ape_footer.resize(32, 0);
    ape_footer[23] = 0x80;
    std::vector<uint8_t> ape_header = ape_footer;
    ape_header[23] = 0xA0;
    const std::vector<uint8_t> ape = join_bytes({ape_header, ape_footer});

    // Damage to the first track: frames lost, and a frame's side information
    // overwritten so that it fails to decode or decodes as something else
    const std::vector<size_t> starts = frame_starts(xing);
    CHECK(starts.size() > 40);
    const size_t lost_frames = 3;
    std::vector<uint8_t> lost = xing;
    lost.erase(lost.begin() + static_cast<std::ptrdiff_t>(starts[20]),
               lost.begin() + static_cast<std::ptrdiff_t>(starts[20 + lost_frames]));
    std::vector<uint8_t> broken = xing;
    std::fill_n(broken.begin() + static_cast<std::ptrdiff_t>(starts[30]) + 4, 32, uint8_t{0xFF});

    DecodeOutput out;
    const struct {
        const char* name{nullptr};
        std::vector<uint8_t> tag;
    } joints[] = {{"no tag", {}},
                  {"ID3v2", id3v2},
                  {"ID3v1", id3v1},
                  {"APE", ape},
                  {"APE + ID3v1 + ID3v2", join_bytes({ape, id3v1, id3v2})}};
    const struct {
        const char* name{nullptr};
        const std::vector<uint8_t>* data{nullptr};
    } firsts[] = {{"whole", &xing}, {"lost frames", &lost}, {"broken frame", &broken}};
    for (const auto& first : firsts) {
        DecodeOutput first_ref;
        CHECK(decode_joined(first.name, *first.data, first_ref));
        for (const auto& joint : joints) {
            const std::string name = std::string(first.name) + ", " + joint.name;
            CHECK(decode_joined(name.c_str(), join_bytes({*first.data, joint.tag, xing}), out));
            CHECK(is_joined((name + ", Xing").c_str(), out.pcm, first_ref.pcm, xing_ref.pcm));

            // Nothing marks this joint, so the count runs on into the second
            // track (checked below)
            if (first.data == &lost && joint.tag.empty()) {
                continue;
            }
            CHECK(decode_joined(name.c_str(), join_bytes({*first.data, joint.tag, plain}), out));
            CHECK(is_joined((name + ", no Xing").c_str(), out.pcm, first_ref.pcm, plain_ref.pcm,
                            blend));
        }
    }

    // The first track's end trim (less than a frame here) falls in the second
    // one, as many frames in as were lost. The rest plays.
    DecodeOutput lost_ref;
    CHECK(decode_joined("lost", lost, lost_ref));
    CHECK(decode_joined("lost, unmarked", join_bytes({lost, plain}), out));
    const size_t untrimmed = lost_ref.pcm.size() + plain_ref.pcm.size();
    CHECK(out.pcm.size() < untrimmed && out.pcm.size() > untrimmed - blend);
    const std::ptrdiff_t tail =
        static_cast<std::ptrdiff_t>(plain_ref.pcm.size() - ((lost_frames + 1) * blend));
    CHECK(std::equal(plain_ref.pcm.end() - tail, plain_ref.pcm.end(), out.pcm.end() - tail));

    // A track without a header before one with, and more than two tracks
    CHECK(decode_joined("no Xing, Xing", join_bytes({plain, xing}), out));
    CHECK(is_joined("no Xing, Xing", out.pcm, plain_ref.pcm, xing_ref.pcm));
    CHECK(decode_joined("three", join_bytes({xing, plain, xing}), out));
    CHECK_EQ(out.pcm.size(), (2 * xing_ref.pcm.size()) + plain_ref.pcm.size());

    // Every kind of stream with a header, joined to itself
    for (const Fixture& fx : FIXTURES) {
        if (!fx.has_xing) {
            continue;
        }
        const std::vector<uint8_t> file = read_file(fx.file);
        const DecodeOutput ref = reference_decode(fx.file);
        CHECK(!ref.errored);
        CHECK(decode_joined(fx.file, join_bytes({file, file}), out));
        CHECK(is_joined(fx.file, out.pcm, ref.pcm, ref.pcm));
    }

    // A tag between a header and its audio ends nothing: both trims apply
    const std::ptrdiff_t info_end = static_cast<std::ptrdiff_t>(starts[1]);
    const std::vector<uint8_t> info(xing.begin(), xing.begin() + info_end);
    const std::vector<uint8_t> audio(xing.begin() + info_end, xing.end());
    CHECK(decode_joined("tag after Info", join_bytes({info, id3v1, audio, xing}), out));
    CHECK(is_joined("tag after Info", out.pcm, xing_ref.pcm, xing_ref.pcm));

    // Audio that spells the magic of a header is still audio. This frame does
    // not use the bytes where the magic goes, so the output must not change.
    std::vector<uint8_t> spelled = read_file("sine_mono_44100.mp3");
    const std::vector<size_t> mono_starts = frame_starts(spelled);
    CHECK(mono_starts.size() > 5);
    const char magic[] = {'I', 'n', 'f', 'o'};
    std::copy_n(magic, 4, spelled.begin() + static_cast<std::ptrdiff_t>(mono_starts[5]) + 4 + 17);
    CHECK(decode_joined("audio with magic", spelled, out));
    CHECK(out.pcm == reference_decode("sine_mono_44100.mp3").pcm);

    // Nor may it be skipped if it is damaged as well: a wrong CRC, or the
    // reserved emphasis, says nothing about how much audio the frame holds
    const std::vector<uint8_t> crc_file = read_file("sine_mono_44100_crc.mp3");
    const std::vector<size_t> crc_starts = frame_starts(crc_file);
    CHECK(crc_starts.size() > 6);
    for (size_t offset : {static_cast<size_t>(4 + 17), static_cast<size_t>(4 + 2 + 17)}) {
        std::vector<uint8_t> damaged = crc_file;
        const auto frame = damaged.begin() + static_cast<std::ptrdiff_t>(crc_starts[6]);
        frame[4] = static_cast<uint8_t>(frame[4] ^ 0x55);
        DecodeOutput damaged_ref;
        CHECK(decode_joined("wrong CRC", damaged, damaged_ref));
        std::copy_n(magic, 4, frame + static_cast<std::ptrdiff_t>(offset));
        CHECK(decode_joined("wrong CRC with magic", damaged, out));
        CHECK(out.pcm == damaged_ref.pcm);
    }
    {
        std::vector<uint8_t> emphasis = read_file("sine_mono_44100.mp3");
        const auto frame = emphasis.begin() + static_cast<std::ptrdiff_t>(mono_starts[5]);
        frame[3] = static_cast<uint8_t>((frame[3] & 0xFC) | 0x02);
        DecodeOutput emphasis_ref;
        CHECK(decode_joined("reserved emphasis", emphasis, emphasis_ref));
        std::copy_n(magic, 4, frame + 4 + 17);
        CHECK(decode_joined("reserved emphasis with magic", emphasis, out));
        CHECK(out.pcm == emphasis_ref.pcm);
    }

    // A header frame with a CRC still starts a track, even if the CRC is wrong
    {
        const DecodeOutput crc_ref = reference_decode("sine_mono_44100_crc.mp3");
        CHECK(!crc_ref.errored);
        std::vector<uint8_t> wrong = crc_file;
        wrong[4] = static_cast<uint8_t>(wrong[4] ^ 0x55);
        for (const std::vector<uint8_t>& second : {crc_file, wrong}) {
            CHECK(decode_joined("CRC", join_bytes({crc_file, second}), out));
            CHECK(is_joined("CRC", out.pcm, crc_ref.pcm, crc_ref.pcm));
        }
    }

    // A header frame that claims main data (part2_3_length of the first granule)
    // counts as one at the start of a stream only. Later it is taken for audio:
    // its track plays, untrimmed.
    std::vector<uint8_t> odd = xing;
    odd[7] = 0x10;
    CHECK(decode_joined("odd header", odd, out));
    CHECK(out.pcm == xing_ref.pcm);
    CHECK(decode_joined("Xing, odd header", join_bytes({xing, odd}), out));
    CHECK(out.pcm.size() > 2 * xing_ref.pcm.size());

#ifdef MICRO_MP3_FREE_FORMAT
    // A standard track of one frame after a free-format one: its header frame,
    // though skipped, ends the free format, so the last frame needs no more
    // input to be confirmed
    {
        const std::vector<uint8_t> one(xing.begin(),
                                       xing.begin() + static_cast<std::ptrdiff_t>(starts[2]));
        const DecodeOutput free_ref = reference_decode("sine_stereo_44100_free.mp3");
        DecodeOutput one_ref;
        CHECK(!free_ref.errored);
        CHECK(decode_joined("one frame", one, one_ref));
        CHECK(!one_ref.pcm.empty());
        CHECK(decode_joined("free, one frame",
                            join_bytes({read_file("sine_stereo_44100_free.mp3"), one}), out));
        CHECK(is_joined("free, one frame", out.pcm, free_ref.pcm, one_ref.pcm));
    }

    // A free-format frame is decoded with the 4 bytes after it buffered. Those
    // may start a tag, which must not undo the end trim of that last frame, but
    // still end the track if frames were lost before it.
    {
        const std::vector<uint8_t> free = read_file("sine_stereo_44100_free.mp3");
        const DecodeOutput free_ref = reference_decode("sine_stereo_44100_free.mp3");
        CHECK(!free_ref.errored);
        CHECK(decode_joined("free, ID3v1", join_bytes({free, id3v1}), out));
        CHECK(out.pcm == free_ref.pcm);

        // Frames are 489 or 490 bytes: find the headers 20 and 23 frames in
        std::vector<size_t> heads;
        for (size_t pos = 0; pos + 4 <= free.size() && heads.size() <= 23;) {
            heads.push_back(pos);
            pos += 489 + static_cast<size_t>((free[pos + 2] >> 1) & 0x01);
            CHECK(free[pos] == 0xFF && free[pos + 1] == free[1]);
        }
        std::vector<uint8_t> free_lost = free;
        free_lost.erase(free_lost.begin() + static_cast<std::ptrdiff_t>(heads[20]),
                        free_lost.begin() + static_cast<std::ptrdiff_t>(heads[23]));
        DecodeOutput free_lost_ref;
        CHECK(decode_joined("free, lost frames", free_lost, free_lost_ref));
        CHECK(decode_joined("free, lost frames, ID3v1, no Xing",
                            join_bytes({free_lost, id3v1, plain}), out));
        CHECK(is_joined("free, lost frames, ID3v1, no Xing", out.pcm, free_lost_ref.pcm,
                        plain_ref.pcm, blend));
    }
#endif

    // Output buffers smaller than a frame: the first track's last samples are
    // still pending when the second one's header or tag comes up
    for (const std::vector<uint8_t>& data :
         {join_bytes({xing, xing}), join_bytes({xing, plain}), join_bytes({xing, id3v1, plain}),
          join_bytes({lost, id3v2, xing})}) {
        Mp3Decoder dec;
        const DecodeOutput ref = decode_stream(dec, data.data(), data.size());
        CHECK(!ref.errored);
        for (size_t frames : {static_cast<size_t>(1), static_cast<size_t>(33),
                              static_cast<size_t>(1151), kVaryingFrames}) {
            for (size_t chunk : {static_cast<size_t>(SIZE_MAX), static_cast<size_t>(100)}) {
                std::vector<int16_t> pcm;
                PartialStats stats;
                CHECK(decode_partial(data, frames, chunk, micro_mp3::MP3_EQ_FLAT, pcm, stats));
                CHECK(pcm == ref.pcm);
            }
        }
    }
    return true;
}

// A Xing/Info header whose frame count is wrong must not silence the file, or
// the one after it
static bool test_wrong_frame_count() {
    const std::vector<uint8_t> xing = read_file("sine_stereo_44100.mp3");
    const DecodeOutput ref = reference_decode("sine_stereo_44100.mp3");
    CHECK(!ref.errored && xing.size() > 48);
    // The count follows the magic (after the header and 32 bytes of side
    // information) and the flags, whose bit 0 says that there is one
    const size_t count_pos = 4 + 32 + 8;
    CHECK((xing[count_pos - 1] & 0x01) != 0);
    auto with_count = [&](uint32_t count) {
        std::vector<uint8_t> file = xing;
        for (size_t i = 0; i < 4; i++) {
            file[count_pos + i] = static_cast<uint8_t>(count >> (24 - (8 * i)));
        }
        return file;
    };
    const uint32_t count = static_cast<uint32_t>(frame_starts(xing).size() - 1);

    for (uint32_t wrong : {uint32_t{10}, count - 1, count + 1, count + 1000, uint32_t{0}}) {
        const std::vector<uint8_t> file = with_count(wrong);
        const std::string name = "count " + std::to_string(wrong);
        DecodeOutput alone;
        CHECK(decode_joined(name.c_str(), file, alone));
        if (wrong != 0 && wrong < count) {
            // Trimmed where the count ends (less than a frame), not at the end
            CHECK_EQ(alone.pcm.size(), ref.pcm.size());
        } else {
            CHECK(alone.pcm.size() > ref.pcm.size());  // Padding kept
        }
        DecodeOutput out;
        CHECK(decode_joined(name.c_str(), join_bytes({file, xing}), out));
        CHECK(is_joined(name.c_str(), out.pcm, alone.pcm, ref.pcm));
        CHECK(decode_joined(name.c_str(), join_bytes({xing, file}), out));
        CHECK(is_joined(name.c_str(), out.pcm, ref.pcm, alone.pcm));
    }

    // Fewer samples than the trims: no end trim, nor the one of the track before
    const std::vector<uint8_t> file = with_count(1);
    DecodeOutput alone;
    DecodeOutput out;
    CHECK(decode_joined("count 1", file, alone));
    CHECK(alone.pcm.size() > ref.pcm.size());
    CHECK(decode_joined("Xing, count 1", join_bytes({xing, file}), out));
    CHECK(is_joined("Xing, count 1", out.pcm, ref.pcm, alone.pcm));
    return true;
}

// Decode `data` offered in pieces of `chunk` bytes, and check what
// get_total_samples_per_channel() says on the way: 0 before the stream is known,
// then `expected` from MP3_STREAM_INFO_READY to the end, which must also be the
// number of samples decoded unless it is 0.
static bool check_length(const char* name, const std::vector<uint8_t>& data, uint64_t expected) {
    for (size_t chunk : {SIZE_MAX, static_cast<size_t>(100), static_cast<size_t>(1)}) {
        Mp3Decoder dec;
        std::vector<int16_t> buf(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
        size_t off = 0;
        size_t total = 0;
        bool ready = false;
        while (true) {
            size_t consumed = 0;
            size_t samples = 0;
            const Mp3Result r = dec.decode(data.data() + off, std::min(chunk, data.size() - off),
                                           reinterpret_cast<uint8_t*>(buf.data()),
                                           buf.size() * sizeof(int16_t), consumed, samples);
            ready = ready || r == micro_mp3::MP3_STREAM_INFO_READY;
            const uint64_t want = ready ? expected : 0;
            if (r < 0 || dec.get_total_samples_per_channel() != want) {
                std::printf("    %s, chunk %zu, byte %zu: result %d, length %llu, not %llu\n", name,
                            chunk, off, static_cast<int>(r),
                            static_cast<unsigned long long>(dec.get_total_samples_per_channel()),
                            static_cast<unsigned long long>(want));
                return false;
            }
            off += consumed;
            total += samples;
            if (off == data.size() && consumed == 0 && samples == 0 &&
                r != micro_mp3::MP3_STREAM_INFO_READY) {
                break;
            }
        }
        if (!ready || (expected > 0 && total != expected)) {
            std::printf("    %s, chunk %zu: %zu samples, not %llu\n", name, chunk, total,
                        static_cast<unsigned long long>(expected));
            return false;
        }
        dec.reset();
        CHECK_EQ(dec.get_total_samples_per_channel(), 0);
    }
    return true;
}

// The track length must be known at MP3_STREAM_INFO_READY and be exactly what
// is decoded, or 0
static bool test_track_length() {
    for (const Fixture& fx : FIXTURES) {
        CHECK(check_length(fx.file, read_file(fx.file), fx.has_xing ? fx.orig_samples : 0));
    }

    const std::vector<uint8_t> xing = read_file("sine_stereo_44100.mp3");
    const std::vector<uint8_t> plain = read_file("sine_stereo_44100_noxing.mp3");
    const std::vector<uint8_t> mono = read_file("sine_mono_44100.mp3");
    const uint64_t decoded = (frame_starts(xing).size() - 1) * 1152;
    const size_t magic_pos = 4 + 32;
    // The LAME tag follows the magic, flags, frame and byte counts, seek table
    // and quality. Its delay and padding are 12 bits each, 21 bytes in.
    const size_t trim_pos = magic_pos + 8 + 4 + 4 + 100 + 4 + 21;
    CHECK(xing.size() > trim_pos + 3);
    CHECK_EQ(xing[magic_pos + 7] & 0x0F, 0x0F);
    const uint64_t delay = (static_cast<uint64_t>(xing[trim_pos]) << 4) | (xing[trim_pos + 1] >> 4);

    // Less padding than the decoder delay: the last samples never come out
    for (uint32_t padding : {0U, 528U, 529U, 530U}) {
        std::vector<uint8_t> file = xing;
        file[trim_pos + 1] = static_cast<uint8_t>((file[trim_pos + 1] & 0xF0) | (padding >> 8));
        file[trim_pos + 2] = static_cast<uint8_t>(padding);
        CHECK(check_length(("padding " + std::to_string(padding)).c_str(), file,
                           decoded - delay - std::max(padding, 529U)));
    }

    // No frame count, and one that the trims use up
    std::vector<uint8_t> file = xing;
    file[magic_pos + 7] = 0;
    CHECK(check_length("no count", file, 0));
    file = xing;
    std::fill_n(file.begin() + magic_pos + 8, 4, uint8_t{0});
    file[magic_pos + 11] = 1;
    CHECK(check_length("count 1", file, 0));

    // A joined track of the same format is not reported, so there is no length
    // from its first frame on
    for (const std::vector<uint8_t>& second : {xing, plain}) {
        const std::vector<uint8_t> joined = join_bytes({xing, second});
        Mp3Decoder dec;
        const DecodeOutput first = decode_stream(dec, joined.data(), xing.size());
        CHECK(!first.errored);
        CHECK_EQ(dec.get_total_samples_per_channel(), 88200);
        dec.reset();
        CHECK(!decode_stream(dec, joined.data(), joined.size()).errored);
        CHECK_EQ(dec.get_total_samples_per_channel(), 0);
    }

    // A track of another format is: its length is there with the change
    for (size_t chunk : {SIZE_MAX, static_cast<size_t>(100)}) {
        for (const bool has_length : {true, false}) {
            const std::vector<uint8_t> data =
                has_length ? join_bytes({xing, mono}) : join_bytes({mono, plain});
            Mp3Decoder dec;
            std::vector<int16_t> buf(micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
            size_t off = 0;
            size_t changes = 0;
            size_t after = 0;
            while (off < data.size()) {
                size_t consumed = 0;
                size_t samples = 0;
                const Mp3Result r =
                    dec.decode(data.data() + off, std::min(chunk, data.size() - off),
                               reinterpret_cast<uint8_t*>(buf.data()), buf.size() * sizeof(int16_t),
                               consumed, samples);
                CHECK(r >= 0 || r == micro_mp3::MP3_STREAM_INFO_CHANGED);
                off += consumed;
                if (r == micro_mp3::MP3_STREAM_INFO_CHANGED) {
                    changes++;
                }
                if (changes > 0) {
                    after += samples;
                    CHECK_EQ(dec.get_total_samples_per_channel(), has_length ? 66150 : 0);
                }
            }
            CHECK_EQ(changes, 1);
            CHECK(after > 0);
        }
    }
    return true;
}

// A VBRI header must be skipped and give the length. Its count includes the
// header frame. It has no trims to use, so it must decode like a Xing header
// without a LAME tag.
static bool test_vbri_header() {
    size_t tested = 0;
    for (const Fixture& fx : FIXTURES) {
        const std::vector<uint8_t> source = read_file(fx.file);
        const size_t header_len = frame_length_at(source.data(), source.size());
        const size_t vbri_pos = 4 + 32;
        if (!fx.has_xing || header_len < vbri_pos + 26) {
            continue;
        }
        tested++;
        const bool mpeg1 = fx.version == micro_mp3::MP3_MPEG1;
        const size_t side_info = mpeg1 ? (fx.channels == 1 ? 17 : 32) : (fx.channels == 1 ? 9 : 17);
        const size_t xing_pos = 4 + side_info;
        // Read the count from the file, as VBR frames differ in length
        const uint8_t* count_bytes = source.data() + xing_pos + 8;
        const uint32_t frames =
            (static_cast<uint32_t>(count_bytes[2]) << 8) | static_cast<uint32_t>(count_bytes[3]);
        CHECK(frames > 0);

        std::vector<uint8_t> xing = source;
        std::fill_n(xing.begin() + 4, header_len - 4, uint8_t{0});
        std::vector<uint8_t> vbri = xing;
        auto put = [](std::vector<uint8_t>& data, size_t pos,
                      std::initializer_list<uint8_t> bytes) {
            std::copy(bytes.begin(), bytes.end(), data.begin() + static_cast<std::ptrdiff_t>(pos));
        };
        put(xing, xing_pos, {'X', 'i', 'n', 'g', 0, 0, 0, 1, 0, 0});
        put(xing, xing_pos + 10, {count_bytes[2], count_bytes[3]});
        // Version 1, a delay, quality, byte count (not used), frame count
        put(vbri, vbri_pos, {'V', 'B', 'R', 'I', 0, 1, 0x08, 0xD1, 0, 75, 0, 1, 2, 3, 0, 0});
        put(vbri, vbri_pos + 16,
            {static_cast<uint8_t>((frames + 1) >> 8), static_cast<uint8_t>(frames + 1)});

        DecodeOutput xing_out;
        DecodeOutput vbri_out;
        CHECK(decode_joined(fx.file, xing, xing_out));
        CHECK(decode_joined(fx.file, vbri, vbri_out));
        CHECK(outputs_equal(xing_out, vbri_out));
        const uint64_t expected = (static_cast<uint64_t>(frames) * (mpeg1 ? 1152 : 576)) - 529;
        CHECK(check_length(fx.file, vbri, expected));

        // Joined: the header is not played there either. The start trim is only
        // the decoder delay, so the first track's end overlaps the next samples.
        DecodeOutput joined;
        CHECK(decode_joined(fx.file, join_bytes({vbri, vbri}), joined));
        CHECK(is_joined(fx.file, joined.pcm, vbri_out.pcm, vbri_out.pcm,
                        static_cast<size_t>(fx.channels) * 576));

        // A count that leaves the header frame out cuts no audio
        put(vbri, vbri_pos + 16, {static_cast<uint8_t>(frames >> 8), static_cast<uint8_t>(frames)});
        CHECK(decode_joined(fx.file, vbri, joined));
        CHECK(joined.pcm == vbri_out.pcm);

        // No count: still skipped, but no length
        put(vbri, vbri_pos + 16, {0, 0});
        CHECK(check_length(fx.file, vbri, 0));
        CHECK(decode_joined(fx.file, vbri, joined));
        CHECK(joined.pcm == vbri_out.pcm);
    }
    CHECK(tested >= 4);

    // A 48-byte frame ends inside the header's fields: it is not taken for one,
    // and nothing past it is read
    const std::vector<uint8_t> small_file = read_file("sine_mono_8000.mp3");
    CHECK(small_file.size() > 4);
    std::vector<uint8_t> frame(48, 0);
    std::copy_n(small_file.begin(), 4, frame.begin());
    frame[2] = 0x14;  // 8 kbps at 12 kHz
    CHECK_EQ(frame_length_at(frame.data(), frame.size()), frame.size());
    const char magic[] = "VBRI";
    std::copy_n(magic, 4, frame.begin() + 36);
    std::unique_ptr<uint8_t[]> exact(new uint8_t[2 * frame.size()]);
    std::copy(frame.begin(), frame.end(), exact.get());
    std::copy(frame.begin(), frame.end(), exact.get() + frame.size());
    Mp3Decoder dec;
    const DecodeOutput out = decode_stream(dec, exact.get(), 2 * frame.size());
    CHECK(!out.errored);
    CHECK_EQ(out.pcm.size(), 2 * 576);
    return true;
}

// Decode `data` into a buffer of `frames` frames per call
static std::vector<int16_t> decode_small(uint8_t channels, const std::vector<uint8_t>& data,
                                         size_t frames) {
    Mp3Decoder dec(channels);
    std::vector<int16_t> pcm;
    std::vector<int16_t> buf(frames * channels);
    size_t off = 0;
    while (true) {
        size_t consumed = 0;
        size_t samples = 0;
        const Mp3Result r =
            dec.decode(data.data() + off, data.size() - off, reinterpret_cast<uint8_t*>(buf.data()),
                       buf.size() * sizeof(int16_t), consumed, samples);
        off += consumed;
        pcm.insert(pcm.end(), buf.begin(),
                   buf.begin() + static_cast<std::ptrdiff_t>(samples * channels));
        if (consumed == 0 && samples == 0 && r != micro_mp3::MP3_STREAM_INFO_READY) {
            return pcm;
        }
    }
}

// Check mono output against the mean of a stereo decode's channels. Both sides
// are rounded to 16 bits, so they may differ by up to 1.5. Frames where the
// stereo output may have clipped are not compared: mono is mixed before that.
static bool is_mono_mix(const char* name, const std::vector<int16_t>& mono,
                        const std::vector<int16_t>& stereo) {
    bool ok = stereo.size() == 2 * mono.size() && !mono.empty();
    double sum = 0;
    size_t i = 0;
    for (; ok && i < mono.size(); i++) {
        const int left = stereo[2 * i];
        const int right = stereo[(2 * i) + 1];
        if (std::max(std::abs(left), std::abs(right)) >= INT16_MAX) {
            continue;
        }
        const int twice = (2 * mono[i]) - (left + right);
        ok = std::abs(twice) <= 3;
        sum += twice / 2.0;
    }
    ok = ok && std::abs(sum / static_cast<double>(mono.size())) < 0.1;
    if (!ok) {
        std::printf("    %s: mono is not the mix, at frame %zu of %zu\n", name, i, mono.size());
    }
    return ok;
}

// The constructor's channel count: stereo is mixed to mono, mono is copied to
// both channels, and a stream that has that count already decodes as ever
static bool test_output_channels() {
    for (const Fixture& fx : FIXTURES) {
        const std::vector<uint8_t> data = read_file(fx.file);
        const DecodeOutput native = reference_decode(fx.file);
        CHECK(!native.errored);
        for (uint8_t channels = 1; channels <= 2; channels++) {
            Mp3Decoder dec(channels);
            const DecodeOutput out = decode_stream(dec, data.data(), data.size());
            CHECK(!out.errored);
            CHECK_EQ(out.decode_errors, 0);
            CHECK_EQ(out.channels, channels);
            CHECK_EQ(out.sample_rate, fx.sample_rate);
            CHECK_EQ(dec.get_total_samples_per_channel(), fx.has_xing ? fx.orig_samples : 0);

            if (channels == fx.channels) {
                CHECK(out.pcm == native.pcm);
            } else if (channels == 1) {
                CHECK(is_mono_mix(fx.file, out.pcm, native.pcm));
            } else {
                CHECK_EQ(out.pcm.size(), 2 * native.pcm.size());
                for (size_t i = 0; i < native.pcm.size(); i++) {
                    CHECK_EQ(out.pcm[2 * i], native.pcm[i]);
                    CHECK_EQ(out.pcm[(2 * i) + 1], native.pcm[i]);
                }
            }

            // Neither the input's chunks nor the output buffer matter, and
            // reset() keeps the setting
            for (size_t chunk : {static_cast<size_t>(1), static_cast<size_t>(100)}) {
                dec.reset();
                CHECK_EQ(dec.get_channels(), 0);
                CHECK(outputs_equal(decode_stream(dec, data.data(), data.size(), chunk), out));
            }
            for (size_t frames : {1, 33, 575}) {
                CHECK(decode_small(channels, data, frames) == out.pcm);
            }
        }
    }

    // The same file with its headers changed to mid/side stereo: its channels'
    // block types may match in a frame's first granule only, where the side
    // channel's scalefactors must still be read for the second one to share
    std::vector<uint8_t> midside = read_file("clicks_dual_44100.mp3");
    for (size_t start : frame_starts(midside)) {
        midside[start + 3] = static_cast<uint8_t>((midside[start + 3] & 0x0F) | 0x60);
    }
    Mp3Decoder midside_two;
    Mp3Decoder midside_one(1);
    const DecodeOutput sides = decode_stream(midside_two, midside.data(), midside.size());
    const DecodeOutput mid = decode_stream(midside_one, midside.data(), midside.size());
    CHECK_EQ(mid.decode_errors, sides.decode_errors);
    CHECK(is_mono_mix("dual channel as mid/side", mid.pcm, sides.pcm));

    // Block types no encoder at hand writes: the granules' window switching bits
    // rewritten in one channel. What they decode to is noise, but the filterbanks
    // are linear, so mono still is the mix.
    const std::vector<uint8_t> clicks = read_file("clicks_dual_44100.mp3");
    const std::vector<size_t> starts = frame_starts(clicks);
    CHECK(starts.size() > 20);
    for (size_t channel = 0; channel < 2; channel++) {
        for (unsigned bits = 0; bits < 8; bits++) {
            std::vector<uint8_t> file = clicks;
            for (size_t f = 1; f < starts.size(); f++) {
                for (size_t gr = 0; gr < 2; gr++) {
                    // Side info: 20 bits, then 59 per granule and channel, with
                    // the window switching flag, block type (2) and mixed block
                    // flag from the 34th on
                    const size_t bit = 20 + (59 * ((2 * gr) + channel)) + 33;
                    uint8_t* side_info = &file[starts[f] + 4];
                    const bool switched = ((side_info[bit / 8] >> (7 - (bit % 8))) & 1) != 0;
                    const unsigned type = bits >> 1;
                    if (!switched || type == 0) {
                        continue;
                    }
                    for (size_t i = 0; i < 3; i++) {
                        const size_t at = bit + 1 + i;
                        const auto mask = static_cast<uint8_t>(0x80 >> (at % 8));
                        const bool set = ((bits >> (2 - i)) & 1) != 0;
                        side_info[at / 8] = static_cast<uint8_t>(set ? (side_info[at / 8] | mask)
                                                                     : (side_info[at / 8] & ~mask));
                    }
                }
            }
            Mp3Decoder native;
            Mp3Decoder mixed(1);
            const DecodeOutput two = decode_stream(native, file.data(), file.size());
            const DecodeOutput one = decode_stream(mixed, file.data(), file.size());
            CHECK_EQ(one.decode_errors, two.decode_errors);
            const std::string name = "channel " + std::to_string(channel) + ", block type and " +
                                     "mixed flag " + std::to_string(bits);
            CHECK(is_mono_mix(name.c_str(), one.pcm, two.pcm));
        }
    }

    // Other values stand for the stream's count
    const std::vector<uint8_t> stereo = read_file("sine_stereo_44100.mp3");
    for (uint8_t channels : {0, 3, 255}) {
        Mp3Decoder dec(channels);
        const DecodeOutput out = decode_stream(dec, stereo.data(), stereo.size());
        CHECK(outputs_equal(out, reference_decode("sine_stereo_44100.mp3")));
    }

    // One mono frame is 2 bytes, whatever the stream
    Mp3Decoder dec(1);
    int16_t sample = 0;
    size_t consumed = 0;
    size_t samples = 0;
    CHECK_EQ(dec.decode(stereo.data(), stereo.size(), reinterpret_cast<uint8_t*>(&sample), 1,
                        consumed, samples),
             micro_mp3::MP3_STREAM_INFO_READY);
    CHECK_EQ(dec.decode(stereo.data(), stereo.size(), reinterpret_cast<uint8_t*>(&sample), 1,
                        consumed, samples),
             micro_mp3::MP3_OUTPUT_BUFFER_TOO_SMALL);
    return true;
}

// A decoder with mono output has no memory for the right channel's filterbank
// history. Frames that are muted or dropped clear the history, which must stay
// within that memory (ASan reports it otherwise) and give the mix all the same.
static bool test_mono_damaged_frames() {
    struct Case {
        const char* name = nullptr;
        std::vector<uint8_t> data;
        size_t errors = 0;
    };
    std::vector<Case> cases;

    // Cut in the middle: the first frames miss their main data and are muted
    const std::vector<uint8_t> plain = read_file("sine_stereo_44100_noxing.mp3");
    const std::vector<size_t> starts = frame_starts(plain);
    CHECK(starts.size() > 20);
    cases.push_back({"missing main data",
                     {plain.begin() + static_cast<std::ptrdiff_t>(starts[10]), plain.end()},
                     0});

    // A wrong CRC mutes the frame
    std::vector<uint8_t> crc = read_file("noise_stereo_24000_crc.mp3");
    const std::vector<size_t> crc_starts = frame_starts(crc);
    CHECK(crc_starts.size() > 4);
    crc[crc_starts[3] + 4] ^= 0xFF;
    cases.push_back({"Layer III CRC", crc, 0});
#ifdef MICRO_MP3_LAYER12
    std::vector<uint8_t> l2 = make_layer2_stream(2, 20, true);
    l2[(10 * L2_MPEG1.frame_bytes) + 4] ^= 0xFF;
    cases.push_back({"Layer II CRC", l2, 0});

    // The forbidden bit allocation 15 drops the frame
    std::vector<uint8_t> l1 = make_layer1_stream(2, 40);
    l1[(20 * L1_MPEG1.frame_bytes) + 4] = 0xFF;
    cases.push_back({"Layer I allocation", l1, 1});
#endif

    for (const Case& c : cases) {
        Mp3Decoder native;
        Mp3Decoder mono(1);
        const DecodeOutput two = decode_stream(native, c.data.data(), c.data.size());
        const DecodeOutput one = decode_stream(mono, c.data.data(), c.data.size());
        CHECK(!two.errored && !one.errored);
        CHECK_EQ(two.decode_errors, c.errors);
        CHECK_EQ(one.decode_errors, c.errors);
        CHECK(c.errors > 0 || longest_quiet_run(one.pcm) >= 400);  // Really muted
        CHECK(is_mono_mix(c.name, one.pcm, two.pcm));
    }
    return true;
}

// With an output channel count, a change of the stream's count alone is not
// reported, and each track is still trimmed by its own header
static bool test_hidden_channel_change() {
    const std::vector<uint8_t> stereo = read_file("sine_stereo_44100.mp3");
    const std::vector<uint8_t> mono = read_file("sine_mono_44100.mp3");
    const std::vector<uint8_t> plain = read_file("sine_stereo_44100_noxing.mp3");
    const std::vector<uint8_t> other_rate = read_file("sine_mono_24000_8kbps.mp3");

    for (uint8_t channels = 1; channels <= 2; channels++) {
        auto decode = [&](const std::vector<uint8_t>& data, size_t chunk = SIZE_MAX) {
            Mp3Decoder dec(channels);
            // Takes MP3_STREAM_INFO_CHANGED for a fatal error
            DecodeOutput out = decode_stream(dec, data.data(), data.size(), chunk);
            out.errored = out.errored || out.decode_errors != 0;
            return out;
        };
        const DecodeOutput stereo_ref = decode(stereo);
        const DecodeOutput mono_ref = decode(mono);
        const DecodeOutput plain_ref = decode(plain);
        for (size_t chunk : {SIZE_MAX, static_cast<size_t>(100), static_cast<size_t>(1)}) {
            const DecodeOutput up = decode(join_bytes({mono, stereo}), chunk);
            CHECK(!up.errored);
            CHECK(is_joined("mono, stereo", up.pcm, mono_ref.pcm, stereo_ref.pcm));
            const DecodeOutput down = decode(join_bytes({stereo, mono}), chunk);
            CHECK(!down.errored);
            CHECK(is_joined("stereo, mono", down.pcm, stereo_ref.pcm, mono_ref.pcm));
            // No header: the first track's trims must not reach the second
            const DecodeOutput bare = decode(join_bytes({mono, plain}), chunk);
            CHECK(!bare.errored);
            CHECK(is_joined("mono, no Xing", bare.pcm, mono_ref.pcm, plain_ref.pcm,
                            static_cast<size_t>(channels) * 1152));
        }

        // The caller is not told, so the length is withdrawn
        const std::vector<uint8_t> joined = join_bytes({mono, stereo});
        Mp3Decoder dec(channels);
        CHECK(!decode_stream(dec, joined.data(), mono.size()).errored);
        CHECK_EQ(dec.get_total_samples_per_channel(), 66150);
        dec.reset();
        CHECK(!decode_stream(dec, joined.data(), joined.size()).errored);
        CHECK_EQ(dec.get_total_samples_per_channel(), 0);

        // Any other change still is reported
        CHECK_EQ(decode(join_bytes({stereo, other_rate})).error,
                 micro_mp3::MP3_STREAM_INFO_CHANGED);
    }

    // Mono turning stereo with stereo output: the right channel must go on from
    // the mono signal, as the left one does, not from what it held before
    // Cut in the middle of the tones, as the files end in silence.
    auto cut = [](const std::vector<uint8_t>& file) {
        const size_t end = frame_starts(file)[40];
        return std::vector<uint8_t>(file.begin(), file.begin() + static_cast<std::ptrdiff_t>(end));
    };
    const std::vector<uint8_t> loud = join_bytes({cut(plain), cut(mono), plain});
    Mp3Decoder dec(2);
    const DecodeOutput out = decode_stream(dec, loud.data(), loud.size());
    CHECK(!out.errored);
    const std::vector<int16_t> alone = reference_decode("sine_stereo_44100_noxing.mp3").pcm;
    const size_t joint = out.pcm.size() - alone.size();
    for (size_t i = 0; i < 1152; i++) {
        // What the first track adds to the second one's start is the same in
        // both channels
        const int left = out.pcm[joint + (2 * i)] - alone[2 * i];
        const int right = out.pcm[joint + (2 * i) + 1] - alone[(2 * i) + 1];
        CHECK(std::abs(left - right) <= 2);
    }

    // Mono frames that are rejected output nothing, so the right channel goes on
    // from its own history, as in a decoder that reports the changes
    const std::vector<size_t> starts = frame_starts(plain);
    const std::vector<size_t> mono_starts = frame_starts(mono);
    std::vector<uint8_t> bad(mono.begin() + static_cast<std::ptrdiff_t>(mono_starts[30]),
                             mono.begin() + static_cast<std::ptrdiff_t>(mono_starts[32]));
    for (size_t start : frame_starts(bad)) {
        for (size_t gr = 0; gr < 2; gr++) {
            // Mono side info: 18 bits, then 59 per granule. Window switching (the
            // 34th) with block type 0 (the next two) is illegal.
            for (size_t i = 0; i < 3; i++) {
                const size_t bit = 18 + (59 * gr) + 33 + i;
                const auto mask = static_cast<uint8_t>(0x80 >> (bit % 8));
                uint8_t& byte = bad[start + 4 + (bit / 8)];
                byte = static_cast<uint8_t>(i == 0 ? (byte | mask) : (byte & ~mask));
            }
        }
    }
    const auto split = plain.begin() + static_cast<std::ptrdiff_t>(starts[40]);
    const std::vector<uint8_t> rejected =
        join_bytes({std::vector<uint8_t>(plain.begin(), split), bad,
                    std::vector<uint8_t>(split, plain.end())});
    Mp3Decoder rejecting(2);
    const DecodeOutput gap = decode_stream(rejecting, rejected.data(), rejected.size());
    CHECK(!gap.errored);
    CHECK_EQ(gap.decode_errors, 2);
    CHECK(gap.pcm == decode_with_empty_polls(rejected, SIZE_MAX, false).pcm);

#ifdef MICRO_MP3_LAYER12
    // Mono Layer II does not touch the Layer III overlap, so each channel keeps
    // its own through it. With silent frames, what follows must be the same as
    // after stereo ones: 192 kbps at 44.1 kHz, nothing allocated.
    auto with_silence = [&](uint8_t mode) {
        std::vector<uint8_t> frame(626, 0);
        frame[0] = 0xFF;
        frame[1] = 0xFD;
        frame[2] = 0xA0;
        frame[3] = mode;
        const std::vector<uint8_t> data =
            join_bytes({std::vector<uint8_t>(plain.begin(), split), frame, frame, frame,
                        std::vector<uint8_t>(split, plain.end())});
        return decode_with_empty_polls(data, SIZE_MAX, false, 2);
    };
    const DecodeOutput after_mono = with_silence(0xC0);
    const DecodeOutput after_stereo = with_silence(0x00);
    CHECK(!after_mono.errored && !after_stereo.errored);
    CHECK_EQ(after_mono.info_changed_events, 2);
    CHECK_EQ(after_mono.decode_errors, 0);
    CHECK_EQ(after_mono.pcm.size(), after_stereo.pcm.size());
    const auto rest = static_cast<std::ptrdiff_t>((starts.size() - 40) * 1152 * 2);
    CHECK(std::equal(after_mono.pcm.end() - rest, after_mono.pcm.end(),
                     after_stereo.pcm.end() - rest));
#endif

    // Without a channel count the change is reported, as ever
    const std::vector<uint8_t> joined = join_bytes({mono, stereo});
    Mp3Decoder native;
    CHECK_EQ(decode_stream(native, joined.data(), joined.size()).error,
             micro_mp3::MP3_STREAM_INFO_CHANGED);
    return true;
}

// version.h must follow the project version, and work in #if
static bool test_version() {
    std::printf("    version.h %s, project %s\n", MICRO_MP3_VERSION, MICRO_MP3_PROJECT_VERSION);
    CHECK(std::strcmp(MICRO_MP3_VERSION, MICRO_MP3_PROJECT_VERSION) == 0);
#if MICRO_MP3_VERSION_NUM < MICRO_MP3_VERSION_VAL(0, 7, 0)
    CHECK(false);
#endif
    CHECK(MICRO_MP3_VERSION_VAL(0, 7, 1) > MICRO_MP3_VERSION_VAL(0, 7, 0));
    CHECK(MICRO_MP3_VERSION_VAL(0, 10, 0) > MICRO_MP3_VERSION_VAL(0, 9, 9));
    CHECK(MICRO_MP3_VERSION_VAL(1, 0, 0) > MICRO_MP3_VERSION_VAL(0, 255, 255));
    return true;
}

struct TestCase {
    const char* name;
    bool (*fn)();
};

static const TestCase TESTS[] = {
    {"version", test_version},
    {"stream_info_contract", test_stream_info_contract},
    {"chunked_invariance", test_chunked_invariance},
    {"decode_accuracy", test_decode_accuracy},
    {"reset_reuse", test_reset_reuse},
    {"error_contract", test_error_contract},
    {"per_stream_output_buffer", test_per_stream_output_buffer},
    {"stream_info_change", test_stream_info_change},
    {"corrupt_frame_recovery", test_corrupt_frame_recovery},
    {"sideinfo_overread_guard", test_sideinfo_overread_guard},
    {"leading_garbage_resync", test_leading_garbage_resync},
    {"format_confirmation", test_format_confirmation},
    {"free_format_patterns", test_free_format_patterns},
#ifdef MICRO_MP3_FREE_FORMAT
    {"free_format", test_free_format},
#else
    {"free_format_disabled", test_free_format_disabled},
#endif
    {"random_cut_points", test_random_cut_points},
    {"id3v2_skip", test_id3v2_skip},
    {"trailing_tags", test_trailing_tags},
    {"tag_lookalikes", test_tag_lookalikes},
    {"gapless_trim", test_gapless_trim},
    {"joined_tracks", test_joined_tracks},
    {"wrong_frame_count", test_wrong_frame_count},
    {"track_length", test_track_length},
    {"vbri_header", test_vbri_header},
    {"output_channels", test_output_channels},
    {"mono_damaged_frames", test_mono_damaged_frames},
    {"hidden_channel_change", test_hidden_channel_change},
    {"crc_validation", test_crc_validation},
    {"equalizer_presets", test_equalizer_presets},
    {"partial_output", test_partial_output},
    {"progress_contract", test_progress_contract},
#ifdef MICRO_MP3_LAYER12
    {"layer1_synthetic", test_layer1_synthetic},
    {"layer_change", test_layer_change},
    {"layer3_resumes", test_layer3_resumes},
    {"layer2_synthetic", test_layer2_synthetic},
    {"layer2_extreme_codes", test_layer2_extreme_codes},
    {"layer12_confirmation", test_layer12_confirmation},
    {"layer12_input_edges", test_layer12_input_edges},
#ifdef MICRO_MP3_FREE_FORMAT
    {"layer12_free_format", test_layer12_free_format},
#endif
#else
    {"layer12_disabled", test_layer12_disabled},
#endif
};

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::fprintf(stderr, "Usage: %s <data_dir> [test_name]\n", argv[0]);
        return 2;
    }
    g_data_dir = argv[1];
    const char* filter = (argc > 2) ? argv[2] : nullptr;

    int ran = 0;
    int failed = 0;
    for (const TestCase& t : TESTS) {
        if (filter && std::strcmp(filter, t.name) != 0) {
            continue;
        }
        ran++;
        std::printf("[ RUN  ] %s\n", t.name);
        bool ok = t.fn();
        std::printf("[ %s ] %s\n", ok ? "PASS" : "FAIL", t.name);
        if (!ok) {
            failed++;
        }
    }
    if (ran == 0) {
        std::fprintf(stderr, "no test matches '%s'\n", filter);
        return 2;
    }
    std::printf("%d/%d tests passed\n", ran - failed, ran);
    return failed == 0 ? 0 : 1;
}
