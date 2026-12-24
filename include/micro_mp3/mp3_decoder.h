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

/// @file
/// @brief MP3 streaming decoder wrapper

#pragma once

#include <cstddef>
#include <cstdint>

// Marks functions whose return value must not be ignored (the decoder reports
// errors only through return codes). [[nodiscard]] needs C++17; at C++14 (the
// library's minimum standard) fall back to the GNU attribute. The standard the
// library is compiled at varies by build, so this keys off __cplusplus per
// translation unit rather than assuming one.
#if defined(__cplusplus) && __cplusplus >= 201703L
#define MICRO_MP3_NODISCARD [[nodiscard]]
#elif defined(__GNUC__)
#define MICRO_MP3_NODISCARD __attribute__((warn_unused_result))
#else
#define MICRO_MP3_NODISCARD
#endif

// Forward declaration for private method signatures (defined by OpenCore decoder)
struct tPVMP3DecoderExternal;  // NOLINT(readability-identifier-naming)

namespace micro_mp3 {

/// @brief Result codes for Mp3Decoder operations
///
/// Error Checking Pattern:
///       - Use `result < 0` to check for errors
///       - Use `result >= 0` to check for non-error (success or informational)
///       - Use `samples_decoded > 0` to check if samples were decoded
///
/// Informational codes: Positive values (> 0), not errors, safe to continue
/// Success code: MP3_OK (0)
/// Error codes: All negative values (< 0)
///
/// @note Three negative codes are recoverable and should be handled before a
///       generic `result < 0` bail: MP3_DECODE_ERROR (skip the bad frame and
///       continue), MP3_STREAM_INFO_CHANGED (reconfigure from the accessors and
///       continue), and MP3_OUTPUT_BUFFER_TOO_SMALL (enlarge the output buffer
///       to at least one frame and continue).
enum Mp3Result : int8_t {
    // Success / informational (>= 0)
    MP3_OK = 0,                 // Success (check samples_decoded output parameter)
    MP3_NEED_MORE_DATA = 1,     // Incomplete frame, feed more bytes and call decode() again
    MP3_STREAM_INFO_READY = 2,  // Stream format parsed from frame header; samples_decoded is 0
                                // Advance by bytes_consumed and call decode() again for PCM

    // Errors (< 0)
    MP3_INPUT_INVALID = -1,            // Null output, or null input with input_len > 0
    MP3_ALLOCATION_FAILED = -2,        // Memory allocation failed
    MP3_OUTPUT_BUFFER_TOO_SMALL = -3,  // Output buffer holds less than one frame
    MP3_DECODE_ERROR = -4,             // MP3 decode failed (corrupted/invalid frame); recoverable
    MP3_STREAM_INFO_CHANGED = -5       // Stream format (sample rate, channels, MPEG version,
                                       // or layer) changed mid-stream
};

/// @brief MPEG version identifiers
///
/// Values match the OpenCore internal representation.
enum Mp3Version : uint8_t {
    MP3_MPEG1 = 0,    // MPEG 1 (Layer III: 1152 samples per channel per frame)
    MP3_MPEG2 = 1,    // MPEG 2 (Layer III: 576 samples per channel per frame)
    MP3_MPEG2_5 = 2,  // MPEG 2.5 (Layer III only: 576 samples per channel per frame)
};

/// @brief Equalizer presets for Mp3Decoder
///
/// Built-in 32-subband equalizer presets from the OpenCore decoder.
/// Applied in the frequency domain before polyphase synthesis.
///
/// Can be changed between decode() calls for immediate effect.
///
/// @note All non-flat presets only attenuate (gains <= 0 dB), so they will not
///       clip but may reduce overall volume.
enum Mp3Equalizer : uint8_t {
    MP3_EQ_FLAT = 0,        // No equalization (default)
    MP3_EQ_BASS_BOOST = 1,  // Boost low frequencies relative to high
    MP3_EQ_ROCK = 2,        // Rock preset (bass + mid emphasis)
    MP3_EQ_POP = 3,         // Pop preset (mid-high cut)
    MP3_EQ_JAZZ = 4,        // Jazz preset (low-mid emphasis)
    MP3_EQ_CLASSICAL = 5,   // Classical preset (low emphasis)
    MP3_EQ_TALK = 6,        // Talk/speech preset (mid emphasis, high cut)
};

/// Maximum PCM samples per channel per frame (1152 for Layer II and MPEG1 Layer
/// III, 576 for MPEG2/2.5 Layer III, 384 for Layer I)
static constexpr size_t MP3_MAX_SAMPLES_PER_FRAME = 1152;

/// Maximum number of output channels
static constexpr size_t MP3_MAX_OUTPUT_CHANNELS = 2;

/// Recommended output buffer size in bytes for decode(): it takes a whole MP3
/// frame of any stream (MPEG1 stereo: 1152 * 2 * 2) in one call, so nothing is
/// ever left pending. Despite the name, it is not the minimum: decode() accepts
/// any buffer that holds one frame (channels * 2 bytes; 4 for stereo) and
/// outputs a larger MP3 frame across several calls.
static constexpr size_t MP3_MIN_OUTPUT_BUFFER_BYTES =
    MP3_MAX_SAMPLES_PER_FRAME * MP3_MAX_OUTPUT_CHANNELS * sizeof(int16_t);  // 4608

/// Internal input buffer size, large enough for the maximum frame plus the 4
/// bytes after it that confirm its header. Layer III
/// peaks at 1441 bytes, from the highest bitrate at the lowest sample rate:
///   MPEG1:   144 * 320kbps / 32kHz  + 1 = 1441  (32kHz is the lowest MPEG1 rate)
///   MPEG2.5:  72 * 160kbps /  8kHz  + 1 = 1441  ( 8kHz is the lowest MPEG2.5 rate)
/// With Layer I and II decoding built in (MICRO_MP3_LAYER12), Layer II peaks
/// higher: MPEG1 144 * 384kbps / 32kHz + 1 = 1729.
/// With free-format decoding built in (MICRO_MP3_FREE_FORMAT), it holds a
/// Layer III frame of 2880 bytes and a padding byte (640 kbps, the highest
/// lame writes, at 32 and 16 kHz; 320 at 8 kHz) and the 38 bytes of the next
/// frame up to the end of its side information.
#if defined(MICRO_MP3_FREE_FORMAT)
static constexpr size_t MP3_INPUT_BUFFER_SIZE = 2920;
#elif defined(MICRO_MP3_LAYER12)
static constexpr size_t MP3_INPUT_BUFFER_SIZE = 1792;
#else
static constexpr size_t MP3_INPUT_BUFFER_SIZE = 1536;
#endif

/// @brief Parsed MP3 frame header information
///
/// Used by the decoder internally (no public member takes or returns it); its
/// fields may change between versions.
struct Mp3FrameInfo {
    int32_t frame_length;   // Frame size in bytes (>0), 0 = need more data, -1 = invalid
                            // (or a free-format frame whose length is not known yet)
    uint32_t sample_rate;   // Sample rate in Hz
    uint32_t bitrate_kbps;  // Bitrate in kbps (0 for free format until its length is known)
    uint8_t channels;       // 1 = mono, 2 = stereo
    Mp3Version version;     // MPEG version
    uint8_t layer;          // MPEG audio layer: 1, 2, or 3
    uint8_t padding;        // Padding slot bytes in frame_length: 0, 1, or 4 (Layer I)
    bool free_format;       // Free-format header: it gives no length (MICRO_MP3_FREE_FORMAT only)
};

/**
 * @brief Streaming MP3 Decoder
 *
 * This class provides a high-level interface for decoding MP3 audio.
 * It handles:
 * - MP3 frame header parsing and synchronization
 * - Streaming decode with user-managed buffers
 * - Internal input buffering for frame accumulation
 * - MPEG1, MPEG2, and MPEG2.5 Layer III; MPEG1 and MPEG2 Layers I and II when
 *   built with MICRO_MP3_LAYER12 (Kconfig CONFIG_MICRO_MP3_LAYER12)
 * - Free-format streams (bitrate index 0), when built with
 *   MICRO_MP3_FREE_FORMAT (Kconfig CONFIG_MICRO_MP3_FREE_FORMAT)
 * - Gapless trimming (Xing/Info/LAME encoder delay and end padding)
 * - Metadata tag skipping: ID3v2 (leading or between chained tracks),
 *   plus trailing ID3v1 "TAG" and APE "APETAGEX" tags
 *
 * @warning Thread Safety: This class is NOT thread-safe. Each decoder instance
 *          must be accessed from only one thread at a time.
 *
 * @note Lazy Allocation: The constructor always succeeds and does not allocate
 *       any resources. All allocations (decoder state, internal buffers) are
 *       deferred until the first call to decode().
 *
 *       **First decode() call**: May return MP3_ALLOCATION_FAILED if memory
 *       allocation fails. If this occurs, the decoder remains in an uninitialized
 *       state, and subsequent calls will retry allocation.
 *
 *       The allocations live until the decoder is destroyed: reset() keeps them
 *       for the next stream, so moving from one track to the next causes no heap
 *       churn. Destroy the decoder to free its memory.
 *
 * Usage:
 * 1. Create decoder instance (constructor always succeeds)
 * 2. Call decode() with chunks of MP3 data
 * 3. Check return value:
 *    - MP3_STREAM_INFO_READY (2): first call only; stream format parsed from
 *      frame header (no audio decoded). Advance input by bytes_consumed.
 *      Set up your audio pipeline using get_sample_rate() / get_channels() /
 *      get_bitrate(), then call decode() again to get the first frame's PCM.
 *    - MP3_NEED_MORE_DATA (1): partial frame buffered, feed more data.
 *    - MP3_OK (0): success; check samples_decoded.
 *    - MP3_OUTPUT_BUFFER_TOO_SMALL (-3): recoverable; the output buffer holds
 *      less than one frame. Enlarge it and call decode() again (the frame is
 *      retained). Cannot occur when output_size >= 4 bytes.
 *    - MP3_DECODE_ERROR (-4): recoverable (bad frame skipped, advance and retry).
 *    - MP3_STREAM_INFO_CHANGED (-5): recoverable; the sample rate, channel count,
 *      MPEG version, or layer changed mid-stream (no audio decoded). Re-read
 *      get_sample_rate() / get_channels() / get_version() / get_layer(),
 *      reconfigure your pipeline, then call decode() again to decode the
 *      new-format frame. A layer change alone keeps the PCM format.
 *    - Other negative codes: fatal (allocation failure, invalid input, etc.).
 * 4. Check samples_decoded to see if you got audio samples
 * 5. Advance input pointer by bytes_consumed (always set, even on error)
 * 6. Repeat until stream is complete. After the last input, keep calling
 *    with no input until a call consumes and outputs nothing (see decode()).
 *
 * Example:
 * @code
 * Mp3Decoder decoder;  // Constructor always succeeds
 * std::vector<int16_t> pcm_buffer(MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t));
 *
 * // Loop until a call consumes and outputs nothing: the decoder needs more
 * // input (or, once the input is used up, the stream is done)
 * while (true) {
 *     size_t consumed, samples;
 *     Mp3Result result = decoder.decode(
 *         input_ptr, input_len,
 *         reinterpret_cast<uint8_t*>(pcm_buffer.data()),
 *         pcm_buffer.size() * sizeof(int16_t),
 *         consumed, samples
 *     );
 *
 *     input_ptr += consumed;
 *     input_len -= consumed;
 *
 *     if (result == MP3_STREAM_INFO_READY || result == MP3_STREAM_INFO_CHANGED) {
 *         setup_pipeline(decoder.get_sample_rate(), decoder.get_channels());
 *         continue;  // No audio samples yet; re-call to decode the frame
 *     }
 *     if (result == MP3_DECODE_ERROR) {
 *         continue;  // Skip corrupt frame
 *     }
 *     if (result < 0) {
 *         break;  // Fatal error
 *     }
 *     if (consumed == 0 && samples == 0) {
 *         break;  // Needs more input: refill input_ptr/input_len here, or stop
 *     }
 *
 *     if (samples > 0) {
 *         process_audio(pcm_buffer, samples);
 *     }
 * }
 * @endcode
 */
class Mp3Decoder {
public:
    // ========================================
    // Lifecycle
    // ========================================

    /// @brief Construct a new MP3 Decoder
    ///
    /// The constructor always succeeds and does not allocate any resources.
    /// All allocations are deferred to the first call to decode().
    /// The decoder reports the actual channel count from the stream (1 or 2).
    Mp3Decoder();

    /// @brief Destroy the decoder and free its memory
    ~Mp3Decoder();

    // Non-copyable, non-movable
    Mp3Decoder(const Mp3Decoder&) = delete;
    Mp3Decoder& operator=(const Mp3Decoder&) = delete;
    Mp3Decoder(Mp3Decoder&&) = delete;
    Mp3Decoder& operator=(Mp3Decoder&&) = delete;

    // ========================================
    // Core API
    // ========================================

    /// @brief Decode MP3 data and output PCM samples
    ///
    /// Accepts arbitrary byte spans: buffers leftover bytes across calls, skips
    /// ID3v2/APE metadata tags, and resynchronizes on the next frame header
    /// after corrupt input.
    ///
    /// The output buffer must hold at least one frame (channels * 2 bytes: 4 for
    /// stereo, 2 for mono); a smaller one returns MP3_OUTPUT_BUFFER_TOO_SMALL.
    /// MP3_MIN_OUTPUT_BUFFER_BYTES (4608) is recommended: it always takes a
    /// whole MP3 frame per call. A smaller buffer is filled completely (unless
    /// the MP3 frame runs out first), and the following calls output the rest
    /// of that MP3 frame before any more input is read: each returns MP3_OK
    /// with bytes_consumed == 0 until get_pending_samples() is 0. The frame is
    /// decoded only once; those calls only run the rest of its synthesis
    /// filterbank. A call never continues into the next MP3 frame, so a call
    /// that finishes a frame may leave part of the buffer unused. Buffers of a
    /// multiple of 32 frames are the most efficient: the filterbank produces
    /// 32 frames at a time, and a piece of output that ends partway through
    /// those 32 is copied out through a small internal buffer.
    ///
    /// After the last input, keep calling with no new input (input_len 0, input
    /// may be nullptr) until a call consumes and outputs nothing: it then returns
    /// MP3_OK at the end of the stream, or MP3_NEED_MORE_DATA if a truncated frame
    /// is left over. Neither is returned while output is pending, so a loop that
    /// stops as soon as its input runs out loses the end of the last frame. Also
    /// call again after MP3_STREAM_INFO_READY or MP3_STREAM_INFO_CHANGED even with
    /// no input left: a frame that changes the format is held back undecoded, and
    /// get_pending_samples() does not count it. A one-frame input is reported
    /// only by a call with no input, since nothing after its frame confirms its
    /// header. A call that consumes and outputs
    /// nothing (returning MP3_OK or MP3_NEED_MORE_DATA) always means the decoder
    /// can go no further without more input, so it is the stop condition while
    /// streaming too. With a buffer of MP3_MIN_OUTPUT_BUFFER_BYTES nothing is ever
    /// pending, so the end-of-input calls only matter for a one-frame input or a
    /// frame held back by a format change.
    ///
    /// @param input Pointer to input MP3 data (may be nullptr only when input_len is 0)
    /// @param input_len Number of bytes available in input
    /// @param[out] output Pointer to output buffer for PCM samples (must not be nullptr).
    ///               The buffer should be aligned for int16_t access. Outputs
    ///               16-bit signed PCM samples (int16_t), interleaved for stereo.
    /// @param output_size Number of bytes available in output buffer: at least
    ///                    one frame (channels * 2 bytes).
    ///                    MP3_MIN_OUTPUT_BUFFER_BYTES (4608 bytes) is recommended:
    ///                    it covers the worst case (MPEG1 stereo: 1152 * 2 * 2), so
    ///                    every MP3 frame is output in one call.
    /// @param[out] bytes_consumed Number of input bytes consumed. Always set,
    ///                           even on error. For MP3_STREAM_INFO_READY, this
    ///                       is 0: the first header is confirmed by the header
    ///                       after its frame, so the input must reach 4 bytes
    ///                       past the first frame. When it does, the frame is
    ///                       left in the caller's buffer. When it does not, the
    ///                       frame and those 4 bytes are copied to the internal
    ///                       buffer through MP3_NEED_MORE_DATA returns first;
    ///                       a one-frame input is then reported by the next
    ///                       call with no input. ID3v2 tag bytes and resync
    ///                       skip bytes are also reported via separate
    ///                       MP3_NEED_MORE_DATA returns.
    ///                       For MP3_DECODE_ERROR, advance by this amount to skip
    ///                       the bad frame. For MP3_STREAM_INFO_CHANGED, advance
    ///                       by this amount (0 on the direct path, or the bytes
    ///                       buffered this call) and re-call after reconfiguring;
    ///                       the frame is retained and decoded on the next call.
    ///                       MP3_OUTPUT_BUFFER_TOO_SMALL behaves the same way:
    ///                       advance by this amount (0 unless bytes were buffered
    ///                       this call), enlarge the output buffer, and re-call;
    ///                       the frame is retained. For all other error codes
    ///                       (fatal errors), this is 0; i.e., do not advance. In
    ///                       the success case, this equals the bytes used for one
    ///                       frame, or 0 when the call only output pending samples
    ///                       of the previous frame. When buffering partial frame
    ///                       data, this equals the bytes copied into the internal
    ///                       buffer.
    /// @param[out] samples_decoded Number of valid PCM samples decoded (per channel)
    ///
    /// @return Mp3Result result code
    ///         - 0 (MP3_OK): Success (check samples_decoded: a whole frame, or with
    ///           a buffer smaller than the frame, the part that fit)
    ///         - 1 (MP3_NEED_MORE_DATA): Incomplete frame buffered, feed more data
    ///         - -3 (MP3_OUTPUT_BUFFER_TOO_SMALL): Output buffer smaller than one
    ///           frame; enlarge it and call again (recoverable)
    ///         - -4 (MP3_DECODE_ERROR): Corrupt frame skipped (recoverable)
    ///         - -5 (MP3_STREAM_INFO_CHANGED): Format changed mid-stream;
    ///           reconfigure from the accessors and call again (recoverable)
    ///         - Other negative values: Fatal error
    MICRO_MP3_NODISCARD
    Mp3Result decode(const uint8_t* input, size_t input_len, uint8_t* output, size_t output_size,
                     size_t& bytes_consumed, size_t& samples_decoded);

    // ========================================
    // Accessors
    // ========================================

    /// @brief Get the bit depth of decoded samples
    /// @return Bit depth (always 16 for int16_t output samples)
    uint8_t get_bit_depth() const {
        return 16;
    }

    /// @brief Get the bitrate of the decoded audio
    /// @return Bitrate in kbps (e.g., 128, 320)
    ///         Returns 0 if not yet decoded. May vary frame to frame for VBR.
    uint32_t get_bitrate() const {
        return this->bitrate_;
    }

    /// @brief Get the number of bytes per sample
    /// @return Bytes per sample (always 2 for int16_t output samples)
    uint8_t get_bytes_per_sample() const {
        return 2;
    }

    /// @brief Get the number of output channels
    ///
    /// Reports the actual channel count from the MP3 stream: 1 for mono,
    /// 2 for stereo/joint stereo/dual channel.
    ///
    /// @return 1 or 2 (0 if not yet decoded)
    uint8_t get_channels() const {
        return this->output_channels_;
    }

    /// @brief Get the current equalizer preset
    /// @return Current Mp3Equalizer setting
    Mp3Equalizer get_equalizer() const {
        return this->equalizer_;
    }

    /// @brief Check if the decoder has been initialized
    /// @return true if decoder memory is allocated and ready (stays true
    ///         across reset(), which keeps the memory)
    bool is_initialized() const {
        return this->initialized_;
    }

    /// @brief Get the recommended output buffer size for decode()
    ///
    /// Always returns MP3_MIN_OUTPUT_BUFFER_BYTES (4608 bytes), which covers the
    /// worst case (MPEG1 stereo) and takes a whole MP3 frame of any stream per
    /// call. Despite the name, it is not the minimum: decode() accepts any
    /// buffer that holds one frame (channels * 2 bytes) and outputs larger MP3
    /// frames across several calls (see decode()).
    ///
    /// @return Recommended output buffer size in bytes (always MP3_MIN_OUTPUT_BUFFER_BYTES)
    size_t get_min_output_buffer_bytes() const {
        return MP3_MIN_OUTPUT_BUFFER_BYTES;
    }

    /// @brief Get the decoded samples still waiting to be output
    ///
    /// Nonzero only after decode() was given an output buffer smaller than the
    /// MP3 frame it decoded. The next decode() calls output these samples first,
    /// consuming no input. Excludes samples that gapless trimming will drop.
    ///
    /// @return Pending samples per channel (the same unit as samples_decoded),
    ///         0 when nothing is pending
    size_t get_pending_samples() const;

    /// @brief Get the sample rate of the decoded audio
    /// @return Sample rate in Hz (e.g., 44100, 48000, 22050)
    ///         Returns 0 if not yet decoded
    uint32_t get_sample_rate() const {
        return this->sample_rate_;
    }

    /// @brief Get the number of PCM samples per channel per frame
    ///
    /// Layer II and MPEG1 Layer III produce 1152 samples per channel, MPEG2/2.5
    /// Layer III produce 576, Layer I produces 384.
    ///
    /// @return Samples per channel per frame (0 if not yet decoded)
    size_t get_samples_per_frame() const;

    /// @brief Get the MPEG version of the decoded stream
    /// @return Mp3Version (MP3_MPEG1, MP3_MPEG2, or MP3_MPEG2_5).
    ///         Returns MP3_MPEG1 if not yet decoded.
    Mp3Version get_version() const {
        return this->version_;
    }

    /// @brief Get the MPEG audio layer of the decoded stream
    /// @return 1, 2, or 3 (Layer I, II, or III; always 3 without
    ///         MICRO_MP3_LAYER12). Returns 0 if not yet decoded.
    uint8_t get_layer() const {
        return this->layer_;
    }

    // ========================================
    // Mutators
    // ========================================

    /// @brief Set the equalizer preset
    ///
    /// Changes take effect on the next decode() call. Can be changed
    /// at any time, including between frames during decoding.
    ///
    /// @param eq Equalizer preset to use
    void set_equalizer(Mp3Equalizer eq) {
        this->equalizer_ = eq;
    }

    /// @brief Reset the decoder to its initial state, ready to decode a new stream
    ///
    /// Clears all stream state: buffered input, pending output, the probed
    /// stream format, gapless trim and tag-skip progress, and the codec's
    /// inter-frame history. The next decode() probes the new stream and returns
    /// MP3_STREAM_INFO_READY again.
    ///
    /// Allocated memory is kept: the decoder state and input buffer have fixed
    /// sizes, so a decoder reused across tracks allocates them once and reset()
    /// cannot fail. Only the destructor frees them.
    ///
    /// User configuration is preserved across the reset:
    /// - The equalizer preset (set via set_equalizer())
    ///
    /// After this call the decoder decodes exactly as a freshly constructed
    /// Mp3Decoder would, except that the preserved configuration above is
    /// retained and is_initialized() stays true.
    void reset();

private:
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

    /// Outcome of looking for the end of a free-format frame (measure_free_frame())
    enum class FreeLength : uint8_t {
        FOUND,      ///< The next header was found: the frame's length is known
        NEED_MORE,  ///< Not found in the bytes so far; more could hold it
        NONE,       ///< No next header within the longest possible frame: junk
    };

    /// How far the stream's measured free-format length (free_format_) is borne out
    enum class FreeTrust : uint8_t {
        CONFIRMED,  ///< The last frame of that length ended on a header or tag
        ASSUMED,    ///< The last one was decoded on a call with no input, before
                    ///< the bytes after it came (free_length_stale())
        DOUBTED,    ///< Those bytes started no frame: wait for them from now on
    };

    /// Classification of a short unvalidated fragment held in input_buffer_.
    /// Recorded when the fragment is buffered, so tag detection never has to
    /// infer intent from buffer content alone (a mid-stream frame fragment
    /// whose bytes happen to spell a tag magic must not be treated as a tag).
    enum class PendingTag : uint8_t {
        NONE,   ///< Frame data or garbage; the decode paths resync as needed
        ID3V2,  ///< Bytes so far match a prefix of an ID3v2 "ID3" header
        ID3V1,  ///< Bytes so far match a prefix of an ID3v1 "TAG" trailer
        APE,    ///< Bytes so far match a prefix of an "APETAGEX" APE tag
    };

    // ========================================
    // Internal Helpers
    // ========================================

    /// @brief One pass of decode() on validated arguments and an initialized decoder
    ///
    /// decode() repeats it while a pass consumes and outputs nothing but
    /// shrinks the internal buffer. Same parameters and results as decode().
    Mp3Result decode_step(const uint8_t* input, size_t input_len, uint8_t* output,
                          size_t output_size, size_t& bytes_consumed, size_t& samples_decoded);

    /// @brief Initialize the decoder (lazy init on first decode)
    ///
    /// Allocates decoder state memory and initializes the OpenCore library.
    ///
    /// @return MP3_OK on success, MP3_ALLOCATION_FAILED on failure
    Mp3Result initialize();

    /// @brief Initialize the OpenCore decoder state in the allocated memory
    ///
    /// Called on first initialization and by reset(). Clears all inter-frame
    /// codec state (bit reservoir, IMDCT overlap, synthesis history, pending
    /// output).
    void init_codec();

    /// @brief Parse the first MP3 frame header to determine stream format
    ///
    /// Parses the frame header to extract sample rate, channel count, bitrate,
    /// and version without decoding audio. No scratch buffer needed.
    ///
    /// Sets sample_rate_, output_channels_, bitrate_, version_, and probe_done_.
    ///
    /// @param input     Pointer to input MP3 data
    /// @param input_len Number of bytes available in input
    /// @param[out] bytes_consumed Bytes consumed (0 if need more data)
    /// @return MP3_STREAM_INFO_READY when probe is complete,
    ///         MP3_NEED_MORE_DATA if more data is needed
    Mp3Result run_probe(const uint8_t* input, size_t input_len, size_t& bytes_consumed);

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
    static Mp3FrameInfo parse_mp3_frame_header(const uint8_t* data, size_t len);

    /// @brief Parse a frame header, giving a free-format header of the current
    ///        stream its measured length
    ///
    /// As parse_mp3_frame_header(), except that a free-format header with the
    /// current stream's format, once that stream's free-format length was
    /// measured (free_format_), gets that length plus its own padding.
    ///
    /// @param data Pointer to potential MP3 frame header
    /// @param len Number of bytes available at data
    /// @return Mp3FrameInfo as parse_mp3_frame_header() returns it
    Mp3FrameInfo parse_header(const uint8_t* data, size_t len) const;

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
    static FreeLength measure_free_frame(const uint8_t* data, size_t len, bool input_ended,
                                         Mp3FrameInfo& info);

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
    static FreeLength new_stream_follows(const uint8_t* data, size_t pos, size_t len,
                                         bool input_ended);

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
    static FreeLength standard_frame_inside(const uint8_t* data, size_t length, size_t len,
                                            bool input_ended);

    /// @brief Find the standard frame that an undecided free-format header hides
    ///
    /// Behind a free-format header that may turn out to be junk, looks for
    /// what the decoder would take next if it were: the first standard header
    /// not contradicted by the bytes after its frame, once they confirm it
    /// (confirms_frame()), a whole frame of the current stream (which needs no
    /// confirmation), or before the probe an ID3v2 tag, or on a call with
    /// no input a Layer III frame that ends the input. So ordinary streams start
    /// as soon as in a build without free format. Free-format streams hold a
    /// confirmed standard frame by chance hardly ever. Where one follows a
    /// standard stream of the same format, a chance header of that format can be
    /// taken before the free-format length is known, as without free format.
    ///
    /// @param data The bytes from the free-format header on
    /// @param len Bytes at data
    /// @param input_ended The call has no input
    /// @param[out] end Offset of the end of the bytes that decided it
    /// @return Offset of the frame or tag, or 0 if there is none (yet)
    size_t find_standard_start(const uint8_t* data, size_t len, bool input_ended,
                               size_t& end) const;

    /// @brief Hold input that starts with an undecided free-format header
    ///
    /// Copies the input into the empty internal buffer until more arrives, or
    /// skips to a standard frame in it (find_standard_start()).
    ///
    /// @param input The input, shorter than the free-format search
    /// @param input_len Bytes at input
    /// @param[out] bytes_consumed Bytes copied or skipped
    void hold_free_candidate(const uint8_t* input, size_t input_len, size_t& bytes_consumed);

    /// @brief Measure the free-format frame at the internal buffer's start
    ///
    /// Takes input as far as the search needs, then measures it
    /// (measure_free_frame()). Undecided, skips to a standard frame in the
    /// buffer if there is one (find_standard_start()).
    ///
    /// @param input The call's input
    /// @param input_len Bytes at input (0: a call with no input)
    /// @param[in,out] bytes_consumed Bytes of input taken so far
    /// @param[in,out] info As for measure_free_frame()
    /// @return As measure_free_frame()
    FreeLength measure_buffered_free_frame(const uint8_t* input, size_t input_len,
                                           size_t& bytes_consumed, Mp3FrameInfo& info);

    /// @brief Check whether the buffered bytes show the stream's free-format length stale
    ///
    /// For the free-format frame at the internal buffer's start, held with the
    /// stream's measured length. With the 4 bytes after it buffered, it is
    /// stale if they start no frame or tag (starts_frame_or_tag()), or a header
    /// continuing the stream divides it evenly (its frames got shorter). A call with
    /// no input and the whole frame but fewer of them buffered may be a caller
    /// polling between the pieces of its input: stale if the bytes after it
    /// can start no header or tag, or a header continuing the stream lies
    /// inside it (its frames got shorter). Otherwise not stale.
    ///
    /// @param length The stream's measured length for this frame
    /// @param input_ended The call has no input
    /// @return true if the frame must be measured again
    bool free_length_stale(size_t length, bool input_ended) const;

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
    static bool starts_frame_or_tag(const uint8_t* next);

    /// @brief Whether the stream goes on at its known free-format length
    ///
    /// For a frame that ends on no header. If two headers continuing the stream
    /// lie that length apart further on, the length holds and bytes were only
    /// lost or damaged here: the frame is decoded as a standard one would be.
    ///
    /// @param data The frame, starting with its header
    /// @param len Bytes at data
    /// @param input_ended The call has no input: a frame that ends exactly at
    ///                    data + len counts too, unless the length is doubted
    /// @param info The frame's header
    /// @return true if the stream goes on at that length
    bool stream_resumes(const uint8_t* data, size_t len, bool input_ended,
                        const Mp3FrameInfo& info) const;

    /// @brief Note that bytes after a frame started no frame (free_trust_)
    ///
    /// Called where junk is skipped. If the last frame was decoded before the
    /// bytes after it came, its length may be stale: a caller polling with
    /// empty calls could otherwise decode every frame of a new free-format
    /// stream with the old stream's length.
    void doubt_free_length();

    /// @brief Record a measured free-format frame's length for the frames after it
    /// @param info The frame's header, with its measured frame_length
    void accept_free_frame(const Mp3FrameInfo& info);

    /// @brief Parse the total size of an ID3v2 tag
    ///
    /// Detects the "ID3" signature and decodes the syncsafe size field.
    /// Accounts for the 10-byte header and optional 10-byte footer.
    ///
    /// @param data Pointer to potential ID3v2 header
    /// @param len Number of bytes available at data
    /// @return Total tag size in bytes (header + body + optional footer),
    ///         or 0 if not a valid ID3v2 header (requires at least 10 bytes)
    static size_t parse_id3v2_tag_size(const uint8_t* data, size_t len);

    /// @brief Classify a short unvalidated fragment being buffered
    ///
    /// Determines whether the bytes could begin a metadata tag (a prefix of
    /// "ID3", or, once the stream is probed, of "TAG" or "APETAGEX") so the
    /// tag-continuation logic in decode() may finish parsing it. A real frame
    /// fragment always starts with 0xFF and classifies as NONE.
    ///
    /// @param data Fragment bytes
    /// @param len Number of bytes at data (may be 0)
    /// @return The PendingTag classification for the fragment
    PendingTag classify_fragment(const uint8_t* data, size_t len) const;

    /// @brief Detect a Xing/Info VBR header frame and extract gapless metadata
    ///
    /// The first frame of a LAME/Xing/Fraunhofer-encoded stream is an
    /// informational frame (silent audio payload) carrying the "Xing" or "Info"
    /// magic after the side information. When a LAME extension follows, it
    /// stores the encoder delay and padding. This frame must not be emitted as
    /// audio.
    ///
    /// @param frame         Pointer to a complete frame (header + body)
    /// @param frame_len     Length of the frame in bytes
    /// @param version       MPEG version (determines side-info size)
    /// @param channels      Channel count (1 = mono, determines side-info size)
    /// @param[out] encoder_delay   Encoder delay from the LAME tag (0 if absent)
    /// @param[out] encoder_padding Encoder padding from the LAME tag (0 if absent)
    /// @param[out] frame_count     Xing/Info frame count, excluding this header
    ///                             frame (0 if the count field is absent)
    /// @return true if the frame is a Xing/Info header frame (and must be
    ///         skipped); false if it is an ordinary audio frame
    static bool parse_vbr_header(const uint8_t* frame, size_t frame_len, Mp3Version version,
                                 uint8_t channels, uint16_t& encoder_delay,
                                 uint16_t& encoder_padding, uint32_t& frame_count);

    /// @brief Classify a complete frame and, if it is a Xing/Info header frame,
    ///        arm the gapless start and end trim state
    ///
    /// On a header frame, primes start_skip_remaining_ with the encoder delay
    /// plus the fixed decoder delay, and (when the Xing frame count is present)
    /// arms end trimming via output_samples_remaining_. The caller is
    /// responsible for consuming the frame's bytes and emitting no PCM.
    ///
    /// @param frame     Pointer to a complete frame (header + body)
    /// @param frame_len Length of the frame in bytes
    /// @return true if the frame was a Xing/Info header frame (skip it)
    bool record_vbr_header_frame(const uint8_t* frame, size_t frame_len);

    /// @brief Whether a frame header must be confirmed by the header after it
    ///
    /// Junk bytes look like a valid header now and then. A stream's first
    /// header, and a header that would change the stream's format (layer, MPEG
    /// version, sample rate or channel count), are accepted only once the 4
    /// bytes after the frame confirm them (see confirms_frame()). Without this,
    /// joining a stream partway or losing bytes mid-stream can lock onto junk:
    /// a false format is reported, a frame of junk may be decoded into audio,
    /// and then MP3_STREAM_INFO_CHANGED reports the real format. The one
    /// exception is a stream's first header when a call with no input finds
    /// its whole frame buffered (a one-frame file); a format change is never
    /// taken unconfirmed. Frames that keep the stream's format are not
    /// confirmed.
    ///
    /// @param info A validly parsed header (frame_length > 0)
    /// @return true if the header needs confirmation before it is used
    bool needs_confirmation(const Mp3FrameInfo& info) const;

    /// @brief The current stream's format as a header would describe it
    ///
    /// @return sample rate, bitrate, channel count, MPEG version and layer of
    ///         the current stream, with frame_length 0
    Mp3FrameInfo current_format() const;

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
    static bool confirms_frame(const uint8_t* next, const Mp3FrameInfo& info);

    /// @brief Check for a whole current-stream frame behind the buffer's first byte
    ///
    /// Used when a call with no input finds an unconfirmed format change: such a
    /// frame shows the change was junk before the end of the input. It must
    /// have the stream's layer, MPEG version, sample rate and channel count,
    /// lie wholly in the buffer, and be followed by a confirming header or tag
    /// (confirms_frame()) or end exactly at the buffered bytes' end.
    ///
    /// @return true if such a frame is buffered
    bool holds_current_stream_frame() const;

    /// @brief Classify bytes left in the internal buffer after a frame was removed
    ///
    /// Bytes buffered past a frame stay behind when it is removed: the 4 that
    /// confirmed a frame's header, or more after a resync inside a longer
    /// buffered candidate. They start at a frame boundary, so a tag there is
    /// skipped like one found in the input: a whole buffered tag is removed
    /// and the bytes after it classified in turn, a tag running past the
    /// buffer is skipped from the input, and the start of a tag header goes
    /// to the tag-continuation paths.
    void classify_leftover();

    /// @brief Drop the internal buffer's first byte and resync on the next candidate
    ///
    /// Shifts the buffer, in one move, so it starts at the next header after
    /// byte 0 that is valid or still incomplete, or empties it if there is
    /// none. Before the probe it also stops at an ID3v2 tag, as the probe does
    /// on the direct path, and classify_leftover() then skips the tag.
    void resync_buffer();

    /// @brief Drop bytes from the start of the internal buffer
    ///
    /// The bytes left start at a header or tag, which classify_leftover() skips.
    ///
    /// @param bytes Bytes to drop
    void drop_buffered(size_t bytes);

    /// @brief Detect a mid-stream sample rate, channel count, version, or layer change
    ///
    /// Compares a parsed frame header against the established stream format. On a
    /// change, updates the stored sample rate / channel count / version / layer (so the
    /// accessors report the new values), discards the prior stream's gapless trim
    /// state, re-arms Xing/Info detection for the new stream, and returns true,
    /// letting decode() surface MP3_STREAM_INFO_CHANGED before the frame is
    /// decoded. Bitrate is excluded because it varies per frame on VBR. A header
    /// with frame_length <= 0 is ignored (returns false).
    ///
    /// @param info Parsed header of the frame about to be decoded
    /// @return true if the format changed (stored values were updated)
    bool detect_format_change(const Mp3FrameInfo& info);

    /// @brief Set up the OpenCore ext struct with common fields for decoding
    ///
    /// @param output_size Caller's output buffer capacity in bytes. Passed
    ///        through to OpenCore, which rejects a frame when the buffer cannot
    ///        hold one sample per channel, before consuming it.
    void setup_decode_ext(::tPVMP3DecoderExternal& ext, size_t output_size);

    /// @brief Decode directly from user buffer (no leftover data in internal buffer)
    Mp3Result decode_direct(::tPVMP3DecoderExternal& ext, const uint8_t* input, size_t input_len,
                            size_t& bytes_consumed, bool& frame_decoded);

    /// @brief Decode from internal buffer with leftover data from a previous call
    Mp3Result decode_buffered(::tPVMP3DecoderExternal& ext, const uint8_t* input, size_t input_len,
                              size_t& bytes_consumed, bool& frame_decoded);

    /// @brief Update stream properties after a successful decode, and record
    ///        the frame's PCM as pending
    void finalize_decode(const ::tPVMP3DecoderExternal& ext);

    /// @brief Write pending PCM to the output, applying the gapless trims
    ///
    /// Writes the rest of a split time step first, then synthesizes as many
    /// whole time steps of the pending MP3 frame as fit. When less than a step
    /// of room is left, synthesizes the next step into OpenCore's step buffer
    /// and copies out the part that fits. Drops the frames inside the gapless
    /// start and end trims and leaves the rest pending.
    ///
    /// @param output   Caller's output buffer
    /// @param capacity Output buffer size in frames (at least 1)
    /// @return Frames (samples per channel) written to the start of output
    size_t emit_pending(int16_t* output, size_t capacity);

    /// @brief Apply the gapless trims to freshly synthesized frames
    /// @param pcm    The synthesized frames; the kept ones are moved to the start
    /// @param frames Frames synthesized (whole time steps)
    /// @return Frames kept
    size_t keep_frames(int16_t* pcm, size_t frames);

    /// @brief Copy up to `room` frames of a split time step to the output
    /// @return Frames copied
    size_t take_staged(int16_t* output, size_t room);

    /// @brief Frames of a split time step still waiting in the step buffer
    size_t staged_frames() const {
        return this->staged_end_ - this->staged_begin_;
    }

    /// @brief Synthesize the next `steps` pending time steps into output
    /// @param output Destination for steps * 32 frames
    /// @param steps  Time steps to write (at most pending_steps_)
    void synthesize(int16_t* output, size_t steps);

    // ========================================
    // Member Variables
    // ========================================

    // Struct fields
    Mp3FrameInfo expected_frame_info_{};  // Parsed header backing expected_frame_length_
    // Format of the last measured free-format frame, with its length without
    // padding in frame_length (0 = none measured). Applies to the free-format
    // headers of the current stream when it has this format (parse_header()).
    Mp3FrameInfo free_format_{};

    // Pointer fields
    void* decoder_memory_{nullptr};   // Decoder state memory (opaque to OpenCore)
    uint8_t* input_buffer_{nullptr};  // Internal input buffer for accumulating MP3 data

    // size_t fields
    size_t expected_frame_length_{0};     // MP3 frame length from parsed header, 0 = unknown
    size_t input_buffer_fill_{0};         // Number of valid bytes in the internal input buffer
    size_t output_samples_remaining_{0};  // Per-channel output samples still allowed (gapless end)
    size_t start_skip_remaining_{0};      // Leading PCM samples to drop at start (gapless)
    size_t tag_skip_remaining_{0};  // Remaining bytes of a detected metadata tag (0 = no skip)

    // 32-bit fields
    uint32_t bitrate_{0};      // Stream bitrate (set after first successful decode)
    uint32_t sample_rate_{0};  // Stream sample rate (set after first successful decode)

    // 8-bit fields
    FreeTrust free_trust_{FreeTrust::CONFIRMED};
    bool end_trim_active_{false};          // True when the Xing frame count armed end trimming
    Mp3Equalizer equalizer_{MP3_EQ_FLAT};  // Equalizer preset (applied per-frame during decode)
    bool free_stream_{false};              // The current stream is free format
    bool initialized_{false};              // True after decoder memory is allocated and set up
    uint8_t output_channels_{0};  // Decoded channel count (1 = mono, 2 = stereo), 0 = unknown
    uint8_t pending_steps_{0};    // 32-frame synthesis time steps not yet output
    uint8_t staged_begin_{0};     // Next frame of a split step in the step buffer
    uint8_t staged_end_{0};       // End of the kept frames in the step buffer
    PendingTag pending_tag_{PendingTag::NONE};  // What the buffered fragment was classified as
    bool probe_done_{false};          // True after first frame header parsed (probe complete)
    bool vbr_header_checked_{false};  // Set once the first frame was checked for a Xing/Info header
    Mp3Version version_{MP3_MPEG1};
    uint8_t layer_{0};
};

}  // namespace micro_mp3
