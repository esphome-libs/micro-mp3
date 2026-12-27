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

/* MP3 to WAV Converter
 * Converts .mp3 files to .wav format using micro_mp3
 */

#include "micro_mp3/mp3_decoder.h"
#include "wav_writer.h"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <iostream>
#include <memory>
#include <vector>

// Smallest --output-frames: the smallest output buffer decode() accepts
constexpr size_t MIN_OUTPUT_FRAMES = 1;
// Largest --output-frames: a whole 1152-sample frame (Layer II, MPEG-1 Layer
// III), the largest of any stream, so a bigger buffer never helps
constexpr size_t MAX_OUTPUT_FRAMES = micro_mp3::MP3_MAX_SAMPLES_PER_FRAME;
// Default and largest --chunk-size (input bytes read per chunk)
constexpr size_t DEFAULT_CHUNK_SIZE = 4096;
constexpr size_t MAX_CHUNK_SIZE = size_t{1} << 30;
constexpr int DECIMAL_BASE = 10;

struct Options {
    const char* input_file = nullptr;
    const char* output_file = nullptr;
    size_t output_frames = 0;  // Output buffer size in frames; 0 = MP3_MIN_OUTPUT_BUFFER_BYTES
    size_t chunk_size = DEFAULT_CHUNK_SIZE;
    size_t channels = 0;  // Output channel count; 0 = as in the file
};

struct DecodeStats {
    size_t total_packets = 0;
    size_t total_bytes_read = 0;
    size_t total_bytes_consumed = 0;
    size_t decode_calls = 0;
    size_t decode_errors = 0;
    bool format_changed = false;  // Stopped at MP3_STREAM_INFO_CHANGED; the rest was not decoded
};

static void print_usage(const char* program_name) {
    std::cerr << "Usage: " << program_name
              << " [--channels <n>] [--output-frames <n>] [--chunk-size <bytes>]"
                 " <input.mp3> <output.wav>\n";
    std::cerr << "\nConverts an MP3 file to WAV format.\n";
    std::cerr << "\nOptions:\n";
    std::cerr << "  --channels <n>         Output channels: 1 (mix to mono), 2 (stereo), or 0\n"
                 "                         (default) for the file's own.\n";
    std::cerr << "  --output-frames <n>    Output buffer size in frames, " << MIN_OUTPUT_FRAMES
              << " to " << MAX_OUTPUT_FRAMES
              << ". A buffer smaller than an MP3 frame\n"
                 "                         receives the frame across several decode() calls.\n"
                 "                         Default: MP3_MIN_OUTPUT_BUFFER_BYTES, a whole frame.\n";
    std::cerr << "  --chunk-size <bytes>   Input bytes read and fed per chunk, 1 to "
              << MAX_CHUNK_SIZE << ". Default: " << DEFAULT_CHUNK_SIZE << ".\n";
    std::cerr << "\nA WAV file holds one format. If the sample rate or channel count changes\n"
                 "mid-stream, conversion stops there with a warning: the WAV file keeps the\n"
                 "audio before the change and the rest of the input is not converted. A change\n"
                 "before any audio is written restarts the WAV file in the new format.\n";
}

/// Parse a decimal count in [min_value, max_value]. Rejects a sign, leading
/// whitespace, trailing characters and overflow: strtoull() alone would turn
/// "-1" into its maximum value.
static bool parse_count(const char* text, size_t min_value, size_t max_value, size_t& value) {
    if (text[0] < '0' || text[0] > '9') {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(text, &end, DECIMAL_BASE);
    if (errno == ERANGE || *end != '\0' || parsed < min_value || parsed > max_value) {
        return false;
    }
    value = static_cast<size_t>(parsed);
    return true;
}

/// Parse the command line. Returns false (after printing why) on a bad argument.
static bool parse_args(int argc, const char* const argv[], Options& options) {
    const char* files[2] = {nullptr, nullptr};
    size_t file_count = 0;
    for (int arg = 1; arg < argc; arg++) {
        const char* name = argv[arg];
        if (std::strncmp(name, "--", 2) != 0) {
            if (file_count == 2) {
                return false;  // Too many file arguments
            }
            files[file_count++] = name;
            continue;
        }
        if (std::strcmp(name, "--output-frames") != 0 && std::strcmp(name, "--chunk-size") != 0 &&
            std::strcmp(name, "--channels") != 0) {
            std::cerr << "Error: unknown option " << name << "\n";
            return false;
        }
        if (arg + 1 >= argc) {
            std::cerr << "Error: " << name << " requires a value\n";
            return false;
        }
        const char* text = argv[++arg];
        if (std::strcmp(name, "--output-frames") == 0) {
            if (!parse_count(text, MIN_OUTPUT_FRAMES, MAX_OUTPUT_FRAMES, options.output_frames)) {
                std::cerr << "Error: invalid frame count '" << text << "' (must be "
                          << MIN_OUTPUT_FRAMES << " to " << MAX_OUTPUT_FRAMES << ")\n";
                return false;
            }
        } else if (std::strcmp(name, "--channels") == 0) {
            if (!parse_count(text, 0, micro_mp3::MP3_MAX_OUTPUT_CHANNELS, options.channels)) {
                std::cerr << "Error: invalid channel count '" << text << "' (must be 0 to "
                          << static_cast<int>(micro_mp3::MP3_MAX_OUTPUT_CHANNELS) << ")\n";
                return false;
            }
        } else if (!parse_count(text, 1, MAX_CHUNK_SIZE, options.chunk_size)) {
            std::cerr << "Error: invalid chunk size '" << text << "' (must be 1 to "
                      << MAX_CHUNK_SIZE << ")\n";
            return false;
        }
    }
    if (file_count != 2) {
        return false;
    }
    options.input_file = files[0];
    options.output_file = files[1];
    return true;
}

static void print_error_description(micro_mp3::Mp3Result result) {
    switch (result) {
        case micro_mp3::MP3_INPUT_INVALID:
            std::cerr << " (MP3_INPUT_INVALID - Invalid input data)";
            break;
        case micro_mp3::MP3_ALLOCATION_FAILED:
            std::cerr << " (MP3_ALLOCATION_FAILED - Memory allocation failed)";
            break;
        case micro_mp3::MP3_OUTPUT_BUFFER_TOO_SMALL:
            std::cerr << " (MP3_OUTPUT_BUFFER_TOO_SMALL - Output buffer too small)";
            break;
        case micro_mp3::MP3_DECODE_ERROR:
            std::cerr << " (MP3_DECODE_ERROR - Decode failed)";
            break;
        default:
            break;
    }
}

/// Create the WavWriter once stream format is known (on MP3_STREAM_INFO_READY).
/// Returns false if the output file could not be opened.
static bool try_initialize_wav_writer(std::unique_ptr<WavWriter>& wav_writer,
                                      const micro_mp3::Mp3Decoder& decoder,
                                      const char* output_file) {
    if (wav_writer) {
        return true;
    }

    uint32_t sample_rate = decoder.get_sample_rate();
    uint8_t channels = decoder.get_channels();

    std::cout << "MP3 stream info:\n";
    std::cout << "  Sample rate: " << sample_rate << " Hz\n";
    std::cout << "  Channels: " << static_cast<int>(channels) << "\n";
    std::cout << "  Bit depth: " << static_cast<int>(decoder.get_bit_depth()) << " bits\n";
    std::cout << "  Bitrate: " << decoder.get_bitrate() << " kbps\n";

    wav_writer = std::make_unique<WavWriter>(output_file, sample_rate, channels, 16);

    if (!wav_writer->is_open()) {
        std::cerr << "Error: Could not create output file: " << output_file << "\n";
        return false;
    }

    return true;
}

/// Handle a mid-stream format change (MP3_STREAM_INFO_CHANGED). A change that
/// keeps the sample rate and channel count (only the MPEG layer changed, say a
/// Layer III stream followed by a Layer II one) leaves the WAV format as it is,
/// so the conversion carries on. A WAV file can't change format otherwise. With
/// no audio written yet (the first header found was not the real stream's,
/// say), it restarts the WAV file in the new format and returns true. Otherwise
/// it stops the conversion: everything before the change is already written,
/// since the decoder returns MP3_STREAM_INFO_CHANGED only with nothing pending.
/// Returns false if the output file could not be reopened.
static bool handle_format_change(std::unique_ptr<WavWriter>& wav_writer,
                                 const micro_mp3::Mp3Decoder& decoder, const char* output_file,
                                 DecodeStats& stats) {
    if (wav_writer && wav_writer->get_sample_rate() == decoder.get_sample_rate() &&
        wav_writer->get_num_channels() == decoder.get_channels()) {
        std::cerr << "Note: stream changed to MPEG layer " << static_cast<int>(decoder.get_layer())
                  << " at or before input byte " << stats.total_bytes_consumed
                  << "; the sample rate and channel count are unchanged, so conversion "
                     "continues.\n";
        return true;
    }

    // The decoder may already hold the new-format frame, so the change starts
    // at or before the consumed byte count
    std::cerr << "Warning: stream format changed at or before input byte "
              << stats.total_bytes_consumed << ", to " << decoder.get_sample_rate() << " Hz, "
              << static_cast<int>(decoder.get_channels()) << " channel(s)";
    if (wav_writer) {
        std::cerr << ", from " << wav_writer->get_sample_rate() << " Hz, "
                  << wav_writer->get_num_channels() << " channel(s)";
    }
    std::cerr << ".\n";

    if (!wav_writer || wav_writer->get_samples_written() == 0) {
        std::cerr << "No audio written yet, so the WAV file restarts in the new format.\n";
        wav_writer.reset();  // Close the empty file before reopening it
        return try_initialize_wav_writer(wav_writer, decoder, output_file);
    }

    stats.format_changed = true;
    std::cerr << "A WAV file holds one format, so conversion stops here. The rest of the "
                 "input is not converted.\n";
    return true;
}

/// Output buffer size in bytes to pass to decode(): the whole vector, or with
/// --output-frames that many frames of the stream's channel count (2 before the
/// format is known)
static size_t output_bytes(const micro_mp3::Mp3Decoder& decoder,
                           const std::vector<int16_t>& pcm_buffer, size_t output_frames) {
    if (output_frames == 0) {
        return pcm_buffer.size() * sizeof(int16_t);
    }
    const size_t channels = decoder.get_channels() > 0 ? decoder.get_channels() : 2;
    return output_frames * channels * sizeof(int16_t);
}

/// Decode all complete MP3 frames from a chunk of input data. A null `data`
/// with `data_size` 0 marks the end of the input: it keeps calling until a call
/// makes no progress, which drains pending output and decodes anything still
/// buffered. A format change after audio was written sets stats.format_changed
/// and returns true without decoding further; the caller then stops feeding
/// input. Returns false on fatal error.
static bool decode_chunk(micro_mp3::Mp3Decoder& decoder, const uint8_t* data, size_t data_size,
                         std::vector<int16_t>& pcm_buffer, size_t output_frames,
                         std::unique_ptr<WavWriter>& wav_writer, const char* output_file,
                         DecodeStats& stats) {
    size_t chunk_offset = 0;

    // Keep calling while output is pending: an MP3 frame larger than the output
    // buffer is output across calls that consume no input. After the last chunk
    // (a null input, valid with length 0) keep calling even with nothing
    // pending: a complete frame can still be buffered, for example behind bytes
    // that looked like a tag and were not. The no-progress check below ends it.
    const bool end_of_input = (data == nullptr);
    while (end_of_input || chunk_offset < data_size || decoder.get_pending_samples() > 0) {
        size_t consumed = 0;
        size_t samples = 0;

        stats.decode_calls++;

        const uint8_t* input = (chunk_offset < data_size) ? data + chunk_offset : nullptr;
        micro_mp3::Mp3Result result = decoder.decode(
            input, data_size - chunk_offset, reinterpret_cast<uint8_t*>(pcm_buffer.data()),
            output_bytes(decoder, pcm_buffer, output_frames), consumed, samples);

        stats.total_bytes_consumed += consumed;
        chunk_offset += consumed;

        if (result == micro_mp3::MP3_STREAM_INFO_READY) {
            if (!try_initialize_wav_writer(wav_writer, decoder, output_file)) {
                return false;
            }
            continue;  // samples_decoded is 0; nothing to write
        }

        if (result == micro_mp3::MP3_STREAM_INFO_CHANGED) {
            // Recoverable for the decoder; the WAV file follows it only while empty
            if (!handle_format_change(wav_writer, decoder, output_file, stats)) {
                return false;
            }
            if (stats.format_changed) {
                return true;
            }
            continue;  // samples_decoded is 0; the next call decodes the held frame
        }

        if (result < 0) {
            if (result == micro_mp3::MP3_OUTPUT_BUFFER_TOO_SMALL && output_frames == 0) {
                size_t larger_size = pcm_buffer.size() * 2;
                std::cout << "Resizing PCM buffer from " << pcm_buffer.size() << " to "
                          << larger_size << " samples\n";
                pcm_buffer.resize(larger_size);
                continue;
            }

            if (result == micro_mp3::MP3_DECODE_ERROR) {
                // Recoverable — the decoder has already skipped the bad frame
                stats.decode_errors++;
                if (stats.decode_errors == 1) {
                    std::cerr << "Warning: skipping corrupt frame at byte position "
                              << stats.total_bytes_consumed << "\n";
                }
                continue;
            }

            // Fatal errors (allocation failure, invalid input, etc.)
            std::cerr << "Error at byte position " << stats.total_bytes_consumed << " in file\n";
            std::cerr << "Decode call #" << stats.decode_calls << ", consumed=" << consumed
                      << ", samples=" << samples << "\n";
            std::cerr << "Error: Decoding failed with error code: " << static_cast<int>(result);
            print_error_description(result);
            std::cerr << "\n";
            return false;
        }

        if (samples > 0) {
            stats.total_packets++;

            if (wav_writer) {
                if (!wav_writer->write_samples(pcm_buffer.data(), samples)) {
                    std::cerr << "Error: Failed to write samples to WAV file\n";
                    return false;
                }
            }
        }

        // Decoder needs more data
        if (consumed == 0 && samples == 0) {
            break;
        }
    }

    return true;
}

/// Drain the output still pending after the last chunk, then check the decoder
/// reports the end of the stream with nothing left. Does nothing after a format
/// change stopped the conversion. Returns false on error.
static bool finish_stream(micro_mp3::Mp3Decoder& decoder, std::vector<int16_t>& pcm_buffer,
                          size_t output_frames, std::unique_ptr<WavWriter>& wav_writer,
                          const char* output_file, DecodeStats& stats) {
    if (stats.format_changed) {
        return true;
    }
    if (!decode_chunk(decoder, nullptr, 0, pcm_buffer, output_frames, wav_writer, output_file,
                      stats)) {
        return false;
    }
    if (decoder.get_pending_samples() > 0) {
        std::cerr << "Error: " << decoder.get_pending_samples()
                  << " samples still pending at the end of the stream\n";
        return false;
    }
    return true;
}

static void print_stats(const DecodeStats& stats, const WavWriter& wav_writer) {
    if (stats.format_changed) {
        std::cout << "\nConversion stopped at a stream format change; the rest of the input "
                     "was not converted.\n";
    } else {
        std::cout << "\nConversion complete!\n";
    }
    std::cout << "Total decode() calls: " << stats.decode_calls << "\n";
    std::cout << "Total bytes read from file: " << stats.total_bytes_read << "\n";
    std::cout << "Total bytes consumed by decoder: " << stats.total_bytes_consumed << "\n";
    std::cout << "Average bytes per packet: "
              << (stats.total_bytes_consumed / (stats.total_packets > 0 ? stats.total_packets : 1))
              << "\n";
    std::cout << "Total packets decoded: " << stats.total_packets << "\n";
    if (stats.decode_errors > 0) {
        std::cout << "Corrupt frames skipped: " << stats.decode_errors << "\n";
    }
    std::cout << "Total samples written: " << wav_writer.get_samples_written() << "\n";
    std::cout << "Duration: "
              << (wav_writer.get_samples_written() /
                  static_cast<double>(wav_writer.get_sample_rate()))
              << " seconds\n";
}

int main(int argc, char* argv[]) {
    try {
        Options options;
        if (!parse_args(argc, argv, options)) {
            print_usage(argv[0]);
            return 1;
        }

        const char* input_file = options.input_file;
        const char* output_file = options.output_file;

        // Open input file
        std::ifstream input(input_file, std::ios::binary);
        if (!input) {
            std::cerr << "Error: Could not open input file: " << input_file << "\n";
            return 1;
        }

        micro_mp3::Mp3Decoder decoder(static_cast<uint8_t>(options.channels));
        std::unique_ptr<WavWriter> wav_writer;
        DecodeStats stats;

        // Input buffer - read chunks sequentially, decoder handles internal buffering
        const size_t chunk_size = options.chunk_size;
        std::vector<uint8_t> input_buffer(chunk_size);

        // Output PCM buffer - MP3 frame: up to 1152 samples per channel
        // Worst case: 1152 samples * 2 channels * 2 bytes = 4608 bytes
        // MP3_MIN_OUTPUT_BUFFER_BYTES takes any frame in one call. With
        // --output-frames the buffer holds that many stereo frames, and
        // decode() is told the size for the stream's channel count.
        const size_t pcm_buffer_size =
            (options.output_frames > 0) ? options.output_frames * micro_mp3::MP3_MAX_OUTPUT_CHANNELS
                                        : micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES / sizeof(int16_t);
        std::vector<int16_t> pcm_buffer(pcm_buffer_size);
        if (options.output_frames > 0) {
            std::cout << "Output buffer: " << options.output_frames << " frames\n";
        }

        // Process file - read chunks and feed to decoder, up to the end of the
        // input or the first format change
        while (input && !stats.format_changed) {
            input.read(reinterpret_cast<char*>(input_buffer.data()),
                       static_cast<std::streamsize>(chunk_size));
            std::streamsize bytes_read = input.gcount();

            if (bytes_read == 0) {
                break;
            }

            stats.total_bytes_read += static_cast<size_t>(bytes_read);

            if (!decode_chunk(decoder, input_buffer.data(), static_cast<size_t>(bytes_read),
                              pcm_buffer, options.output_frames, wav_writer, output_file, stats)) {
                return 1;
            }
        }

        if (!finish_stream(decoder, pcm_buffer, options.output_frames, wav_writer, output_file,
                           stats)) {
            return 1;
        }

        if (!wav_writer) {
            std::cerr << "Error: No MP3 stream found in input file\n";
            return 1;
        }

        print_stats(stats, *wav_writer);
        std::cout << "Output file: " << output_file << "\n";

        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
