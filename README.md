# microMP3 - Embedded MP3 Decoder Wrapper

[![CI](https://github.com/esphome-libs/micro-mp3/actions/workflows/ci.yml/badge.svg)](https://github.com/esphome-libs/micro-mp3/actions/workflows/ci.yml)
[![Component Registry](https://components.espressif.com/components/esphome/micro-mp3/badge.svg)](https://components.espressif.com/components/esphome/micro-mp3)

Streaming MP3 decoder for embedded devices. Fixed-point decoder forked from OpenCore with frame synchronization, PSRAM-aware allocation, and lazy initialization. Supports MPEG 1, 2, and 2.5 Layer III, and optionally MPEG 1 and 2 Layers I and II.

[![A project from the Open Home Foundation](https://www.openhomefoundation.org/badges/ohf-project.png)](https://www.openhomefoundation.org/)

## Features

- **Streaming decode**: Decodes directly from the caller's buffer when a complete MP3 frame is available, avoiding an intermediate copy. Falls back to internal buffering only when frames span chunk boundaries.
- **Small output buffers**: Any output buffer of at least one frame (4 bytes for 16-bit stereo) works, and every call that outputs pending samples fills it. A larger MP3 frame is output across several calls, resuming the synthesis filterbank where it stopped, so nothing is decoded twice.
- **MP3 frame synchronization**: Built-in frame header parsing handles sync-word detection and frame-boundary alignment. No external demuxer needed.
- **Metadata tag skipping**: Automatically detects and skips ID3v2 tags (leading or between chained tracks) and trailing ID3v1/APE tags, even when they span chunk boundaries.
- **Gapless trimming**: Automatically removes encoder delay and end padding from Layer III files with a Xing/Info/LAME header, so output length matches the source audio. Files joined end to end are each trimmed by their own header.
- **Track length**: The exact number of samples a track decodes to is known before any audio is output, if the file has a Xing/Info or VBRI (Fraunhofer) header with a frame count.
- **PSRAM-aware allocation**: Configurable memory placement with automatic fallback.
- **MPEG version support**: MPEG 1 (44.1/48/32kHz), MPEG 2 (22.05/24/16kHz), and MPEG 2.5 (11.025/12/8kHz) Layer III
- **Optional Layer I and II**: MPEG 1 and MPEG 2 Layer I (`.mp1`) and Layer II (`.mp2`, as in DAB and DVB broadcast audio), off by default (see [Layer I and II](#layer-i-and-ii))
- **Optional free format**: Streams whose headers carry no bitrate (bitrate index 0, as `lame --freeformat` writes), off by default (see [Free Format](#free-format))
- **Mono or stereo output**: Outputs the stream's own channels, or always mono or always stereo. Stereo is mixed to mono before the filterbanks run, so mono output of a stereo file takes about half the time to decode at 128 kbps (see [Output Channels](#output-channels))
- **VBR compatible**: Bitrate reported per-frame from decoded header data
- **Probe on first frame**: Stream format (sample rate, channel count, bitrate) determined automatically from the first decoded frame before any PCM is written to the caller's buffer
- **Built-in equalizer**: 7 preset EQ modes (flat, bass boost, rock, pop, jazz, classical, talk) applied in the frequency domain. Switchable per-frame.

## Usage Example

### Embedded

```cpp
#include "micro_mp3/mp3_decoder.h"

micro_mp3::Mp3Decoder decoder;  // Constructor always succeeds (lazy init)

// Heap-allocate on embedded targets to avoid stack overflow
int16_t* pcm_buffer = new int16_t[micro_mp3::MP3_MAX_SAMPLES_PER_FRAME *
                                   micro_mp3::MP3_MAX_OUTPUT_CHANNELS];  // 4608 bytes

// Loop until a call consumes and outputs nothing, which means the decoder
// needs more input (or, once the input is used up, that the stream is done)
while (true) {
    size_t consumed = 0, samples = 0;
    micro_mp3::Mp3Result result = decoder.decode(
        input_ptr, input_len,
        reinterpret_cast<uint8_t*>(pcm_buffer),
        micro_mp3::MP3_MIN_OUTPUT_BUFFER_BYTES,
        consumed, samples
    );

    input_ptr += consumed;
    input_len -= consumed;

    if (result == micro_mp3::MP3_STREAM_INFO_READY ||
        result == micro_mp3::MP3_STREAM_INFO_CHANGED) {
        // Format parsed (first frame) or changed mid-stream; no PCM yet
        // Reconfigure the pipeline, then call again to decode the frame
        setup_pipeline(decoder.get_sample_rate(), decoder.get_channels());
        continue;
    }
    if (result == micro_mp3::MP3_DECODE_ERROR) {
        continue;  // Skip corrupt frame, recoverable
    }
    if (result < 0) {
        break;  // Fatal error (allocation failure, invalid input, etc.)
    }
    if (consumed == 0 && samples == 0) {
        break;  // Needs more input: refill input_ptr/input_len here, or stop at the end
    }

    if (samples > 0) {
        // samples is per-channel; total int16_t values = samples * channels
        process_audio(pcm_buffer, samples, decoder.get_channels());
    }
}

delete[] pcm_buffer;
```

See the [decode benchmark example](examples/decode_benchmark) for a complete working example.

### Host Tool

A standalone `mp3_to_wav` converter is included for testing on macOS/Linux:

```bash
cd host_examples/mp3_to_wav
mkdir build && cd build && cmake .. && make
./mp3_to_wav input.mp3 output.wav
```

`--channels <n>` sets the output channels (1 or 2; default 0, the file's own), `--output-frames <n>` (1 to 1152) decodes into a buffer of that many frames, so a larger MP3 frame is output across several calls, and `--chunk-size <bytes>` sets how many input bytes are fed per chunk (default 4096).

A WAV file holds one format, so `mp3_to_wav` stops at the first `MP3_STREAM_INFO_CHANGED` that changes the sample rate or channel count. A change of MPEG layer alone (a Layer III stream followed by a Layer II one, say) keeps the WAV format, so conversion continues. It prints a warning, keeps the audio decoded before the change in a valid WAV file, and exits with status 0; the rest of the input is not converted. A change before any audio is written (for example when the first header found was not the real stream's) instead restarts the WAV file in the new format.

## API Reference

### `Mp3Decoder`

| Member | Description |
| ------ | ----------- |
| `Mp3Decoder()` | Constructor, always succeeds, no allocations. Outputs the stream's channel count |
| `Mp3Decoder(uint8_t channels)` | The same, with a fixed output channel count: 0 = as in the stream, 1 = mono, 2 = stereo; any other value is taken as 0 (see [Output Channels](#output-channels)) |
| `~Mp3Decoder()` | Destructor, frees all resources |
| `decode(input, input_len, output, output_size, bytes_consumed, samples_decoded)` | Decode one MP3 frame, or output the pending part of the last one; see result codes below. `output_size` must hold at least one frame (`channels * 2` bytes); `MP3_MIN_OUTPUT_BUFFER_BYTES` is recommended. `input` may be null when `input_len` is 0. See [Small Output Buffers](#small-output-buffers) |
| `get_sample_rate()` | Sample rate in Hz (0 until first successful decode) |
| `get_channels()` | Output channel count: 1 (mono) or 2 (stereo), the constructor's `channels` if it set one; 0 until first decode |
| `get_bit_depth()` | Always 16 |
| `get_bytes_per_sample()` | Always 2 |
| `get_bitrate()` | Bitrate in kbps (e.g., 128); may vary frame-to-frame for VBR. For [free format](#free-format), the bitrate the measured frame length gives, rounded to the nearest kbps |
| `get_version()` | MPEG version: `MP3_MPEG1`, `MP3_MPEG2`, or `MP3_MPEG2_5` |
| `get_layer()` | MPEG audio layer: 1, 2, or 3 (always 3 unless built with Layer I and II; 0 until first decode) |
| `get_samples_per_frame()` | PCM samples per channel per frame (1152 for Layer II and MPEG1 Layer III, 576 for MPEG2/2.5 Layer III, 384 for Layer I; 0 until first decode) |
| `get_total_samples_per_channel()` | Length of the track in samples per channel after gapless trimming, from its Xing/Info or VBRI header. Known from `MP3_STREAM_INFO_READY` on; 0 if the stream does not say (never an estimate), and from the first frame of a joined track of the same output format on |
| `get_min_output_buffer_bytes()` | Always `MP3_MIN_OUTPUT_BUFFER_BYTES` (4608), the recommended size, which takes a whole MP3 frame per call. Despite the name, not the minimum (one frame) |
| `get_pending_samples()` | Decoded samples per channel not yet output (the unit of `samples_decoded`); nonzero only with a buffer smaller than an MP3 frame |
| `set_equalizer(eq)` | Set equalizer preset; takes effect on next `decode()` call |
| `get_equalizer()` | Current `Mp3Equalizer` preset |
| `is_initialized()` | True once decoder memory has been allocated (stays true across `reset()`) |
| `reset()` | Reset stream state for decoding a new stream; keeps allocated memory, the equalizer preset and the output channel count, so the next stream allocates nothing |

### Result Codes (`Mp3Result`)

| Code | Value | Meaning |
| ---- | ----- | ------- |
| `MP3_OK` | 0 | Success; check `samples_decoded` |
| `MP3_NEED_MORE_DATA` | 1 | Partial frame buffered; feed more data and call again |
| `MP3_STREAM_INFO_READY` | 2 | Stream format parsed from header; no PCM yet; advance by `bytes_consumed` |
| `MP3_INPUT_INVALID` | -1 | Null `output`, or null `input` with a nonzero `input_len`. A null `input` with `input_len` 0 is valid: it supplies no new bytes |
| `MP3_ALLOCATION_FAILED` | -2 | Memory allocation failed |
| `MP3_OUTPUT_BUFFER_TOO_SMALL` | -3 | Output buffer holds less than one frame (recoverable; enlarge it and call again, the frame and any pending output are retained). Any buffer of 4 bytes or more suffices |
| `MP3_DECODE_ERROR` | -4 | Corrupt/invalid frame (recoverable; advance by `bytes_consumed`) |
| `MP3_STREAM_INFO_CHANGED` | -5 | Sample rate, channels, MPEG version, or layer changed mid-stream (recoverable; no PCM). Re-read the accessors, reconfigure, and call again. Not returned when only the channel count changes and the constructor set one |

Use `result < 0` to check for any error. Use `result >= 0` for non-error (success or informational). `MP3_DECODE_ERROR`, `MP3_STREAM_INFO_CHANGED`, and `MP3_OUTPUT_BUFFER_TOO_SMALL` are negative but recoverable. Handle them before a generic `result < 0` bail.

### Constants

| Constant | Value | Description |
| -------- | ----- | ----------- |
| `MP3_MAX_SAMPLES_PER_FRAME` | 1152 | Max PCM samples per channel per frame (Layer II, MPEG1 Layer III) |
| `MP3_MAX_OUTPUT_CHANNELS` | 2 | Max output channels |
| `MP3_MIN_OUTPUT_BUFFER_BYTES` | 4608 | Recommended output buffer size (1152 x 2ch x 2 bytes): takes a whole MP3 frame of any stream per call. Despite the name, not the minimum, which is one frame |
| `MP3_INPUT_BUFFER_SIZE` | 1536 | Internal input buffer size; holds the largest frame (1441 bytes). 1792 when built with Layer I and II, for MPEG1 Layer II's 1729-byte frames; 2920 when built with free format, for frames of up to 2882 bytes |

### Library Version

`micro_mp3/version.h`, which `mp3_decoder.h` includes, gives the library's version for checks at compile time:

| Macro | Description |
| ----- | ----------- |
| `MICRO_MP3_VERSION` | String, such as `"0.7.0"` |
| `MICRO_MP3_VERSION_MAJOR`, `_MINOR`, `_PATCH` | The three numbers |
| `MICRO_MP3_VERSION_NUM` | The version as one number, to compare with `MICRO_MP3_VERSION_VAL(major, minor, patch)` |

```cpp
#if MICRO_MP3_VERSION_NUM >= MICRO_MP3_VERSION_VAL(0, 7, 0)
```

Releases before 0.7.0 define none of these. To support them too, put the comparison inside an `#ifdef` of its own. Joining the two with `defined(...) &&` does not compile there, as `MICRO_MP3_VERSION_VAL` is missing too.

```cpp
#ifdef MICRO_MP3_VERSION_NUM
#if MICRO_MP3_VERSION_NUM >= MICRO_MP3_VERSION_VAL(0, 8, 0)
// 0.8.0 or later
#endif
#endif
```

### Output Channels

By default the output has the stream's channel count. A decoder constructed with a channel count always outputs that many, for every stream it decodes:

```cpp
micro_mp3::Mp3Decoder decoder(1);  // Always mono
```

- **1 (mono)**: stereo is mixed as (left + right) / 2, which cannot clip more than the stereo output would. The mix happens before the inverse transforms and synthesis, so only one channel goes through them, and the side channel of mid/side stereo is usually not even decoded. The decoder state is about 6.4KB smaller too (see [Memory Usage](#memory-usage)).
- **2 (stereo)**: mono is copied to both channels.

When only the stream's channel count changes (joined files, or a radio stream that switches between mono and stereo), the output format stays the same, so `decode()` does not return `MP3_STREAM_INFO_CHANGED`. The new track is handled like a joined track of the same format.

A dual channel stream (two independent programs, such as two languages) is mixed like stereo.

### Joining a Stream Partway

Random bytes sometimes look like a frame header. So the stream's first header, and any header that would change the stream's format (layer, MPEG version, sample rate or channel count), is accepted only when the 4 bytes after its frame are a header of the same format or the start of a tag. Joining a radio stream mid-frame, or losing bytes mid-stream, then does not report a false format, decode a frame of junk, or report `MP3_STREAM_INFO_CHANGED` for the real one. `MP3_STREAM_INFO_READY` therefore needs the input to reach 4 bytes past the first frame; when a call's input is shorter, the frame is copied into the internal buffer and reported later. A one-frame input is reported by the first call with no input (see "Drain after the last input" under [Small Output Buffers](#small-output-buffers)). A format change still unconfirmed when the input ends is not taken: the stream ends with `MP3_OK`, as with other trailing junk.

### Free Format

Free-format decoding is compiled out unless `CONFIG_MICRO_MP3_FREE_FORMAT` is set (see [Optional Formats](#optional-formats)). Off, free-format frames are skipped like any other non-MP3 data, and the rest of this section does not apply.

A free-format header (bitrate index 0, as `lame --freeformat` writes) gives no frame length, so the decoder measures it once per stream: the distance to the next header with the same layer, MPEG version, protection bit, sample rate and channel count, also free format. Later frames decode like any other, zero-copy too when the input holds the 4 bytes after the frame, and `get_bitrate()` returns the bitrate the length gives.

| Layer | Bitrates decoded |
| ----- | ---------------- |
| III | From 8 kbps up to 640, the highest lame writes, at sample rates from 16 kHz; up to 480 at 12 kHz, 441 at 11.025 kHz and 320 at 8 kHz (frames of up to 2882 bytes) |
| I, II | Up to the layer's highest standard bitrate (MPEG 1: 448 kbps for Layer I, 384 for Layer II; MPEG 2: 256 and 160), except Layer II at 32 kHz, which ends at about 324 |

Random bytes repeat a header-like pattern now and then, so one matching header is not enough. The decoder also checks the side information of Layer III frames (and its CRC, if there is one) and that several frames in a row have the same length. `MP3_STREAM_INFO_READY` for a free-format stream can therefore need up to `MP3_INPUT_BUFFER_SIZE` bytes of input, usually about three frames, and some very short inputs give no audio: a free-format input needs three frames, or two and a tag. Two are enough if they are at least 2917 bytes together (about 447 kbps at 44.1 kHz).

Ordinary streams decode the same with free format built in: while a header-like pattern is undecided, a standard frame wins once the header after it confirms it (see [Joining a Stream Partway](#joining-a-stream-partway)), or at once if it has the current stream's format. The costs are memory and flash (see [Optional Formats](#optional-formats)) and more CPU time to skip non-MP3 data: about 20% more, or several times as much if the input comes in pieces of a few bytes, since a possible free-format header is measured again with each piece.

If bytes are lost or damaged in a free-format stream, it resumes with the length already measured. A free-format stream of the same format but another bitrate may also follow (joined files): when a frame ends on no header, and the stream does not go on at the known length either, the frame is measured again. Two things can cost the frame next to them:

- Bytes after the last frame that start no frame or tag, fewer than `MP3_INPUT_BUFFER_SIZE`.
- A join where the frames get longer, if the caller polls with empty calls between pieces of input.

### Small Output Buffers

The output buffer may be smaller than an MP3 frame, down to one frame (`channels * 2` bytes: 4 for stereo, 2 for mono). `decode()` then fills the buffer and returns `MP3_OK`. The following calls output the rest of that MP3 frame, consuming no input (`bytes_consumed` is 0) and filling the buffer each time, until `get_pending_samples()` is 0; then decoding continues with the next frame. A call never continues into the next MP3 frame, so the call that finishes a frame may leave part of the buffer unused; call again to get more. The synthesis filterbank produces 32 frames at a time, so buffers of a multiple of 32 frames are slightly cheaper: output that ends partway through 32 frames is copied out through a step buffer that reuses decoder scratch memory, at no extra RAM. Each MP3 frame is decoded once, so later calls only run the rest of its filterbank. `MP3_NEED_MORE_DATA`, a mid-stream `MP3_STREAM_INFO_CHANGED` and the end of stream (`MP3_OK` with no samples for an empty input) are returned only once nothing is pending.

**Drain after the last input.** The last frame's input is consumed by the call that decodes it, so a loop that stops as soon as its input runs out loses whatever part of that frame did not fit. Keep calling with no new input (`input_len` 0; `input` may be null) until a call consumes and outputs nothing: it then returns `MP3_OK` at the end of the stream, or `MP3_NEED_MORE_DATA` if a truncated frame is left over. Also call again after `MP3_STREAM_INFO_READY` or `MP3_STREAM_INFO_CHANGED`, even with no input left: a frame that changes the format is held back undecoded, and `get_pending_samples()` does not count it. A one-frame input is reported only by a call with no input, since nothing after its frame confirms its header. A loop on `input_len > 0 || get_pending_samples() > 0` would lose such a frame at the end of a stream.

```cpp
// A 256-frame stereo buffer, smaller than an MP3 frame
int16_t pcm[256 * 2];

// Each call outputs at most 256 frames
while (true) {
    size_t consumed = 0, samples = 0;
    micro_mp3::Mp3Result result =
        decoder.decode(input, input_len, reinterpret_cast<uint8_t*>(pcm), sizeof(pcm),
                       consumed, samples);
    input += consumed;
    input_len -= consumed;
    if (result == micro_mp3::MP3_STREAM_INFO_READY ||
        result == micro_mp3::MP3_STREAM_INFO_CHANGED) {
        setup_pipeline(decoder.get_sample_rate(), decoder.get_channels());
        continue;  // Always call again: the frame is decoded by the next call
    }
    if (result == micro_mp3::MP3_DECODE_ERROR) {
        continue;  // Corrupt frame skipped, recoverable
    }
    if (result < 0) {
        break;  // Handle the error; it consumes no input, so looping again would not progress
    }
    process_audio(pcm, samples, decoder.get_channels());
    if (consumed == 0 && samples == 0) {
        break;  // Nothing pending and no progress; refill the input here when streaming
    }
}
```

A call that consumes and outputs nothing (returning `MP3_OK` or `MP3_NEED_MORE_DATA`) always means the decoder can go no further without more input, so that is the loop's stop condition while streaming too. With a buffer of `MP3_MIN_OUTPUT_BUFFER_BYTES` nothing is ever pending, so the end-of-input calls only matter for a one-frame input or a frame held back by a format change. Gapless trimming applies across the calls: `get_pending_samples()` excludes the samples it will drop.

### Equalizer Presets (`Mp3Equalizer`)

| Preset | Description |
| ------ | ----------- |
| `MP3_EQ_FLAT` | No equalization (default) |
| `MP3_EQ_BASS_BOOST` | Boost low frequencies relative to high |
| `MP3_EQ_ROCK` | Bass + mid emphasis |
| `MP3_EQ_POP` | Mid-high cut |
| `MP3_EQ_JAZZ` | Low-mid emphasis |
| `MP3_EQ_CLASSICAL` | Low emphasis |
| `MP3_EQ_TALK` | Mid emphasis, high cut |

The equalizer operates on 32 subbands in the frequency domain during decode. All non-flat presets only attenuate (gains ≤ 0 dB), so they will not introduce clipping but may reduce overall volume. The preset can be changed between `decode()` calls and takes effect on the next `decode()` call:

```cpp
decoder.set_equalizer(micro_mp3::MP3_EQ_BASS_BOOST);
// ... subsequent decode() calls use bass boost
decoder.set_equalizer(micro_mp3::MP3_EQ_FLAT);
// ... back to flat
```

## Configuration

microMP3 requires ESP-IDF 5.0 or later; an older version stops the build with an error.

```bash
idf.py menuconfig
# Navigate to: Component config, microMP3 Decoder
```

### Memory Placement

Decoder state memory can be configured with four placement options. The three PSRAM options require `SPIRAM` and only appear in menuconfig when it is enabled:

| Option | Description |
| ------ | ----------- |
| `CONFIG_MICRO_MP3_PREFER_PSRAM` | Try PSRAM first, fall back to internal RAM (requires `SPIRAM`) |
| `CONFIG_MICRO_MP3_PREFER_INTERNAL` | Try internal RAM first, fall back to PSRAM (requires `SPIRAM`) |
| `CONFIG_MICRO_MP3_PSRAM_ONLY` | Strict PSRAM; fails if unavailable (requires `SPIRAM`) |
| `CONFIG_MICRO_MP3_INTERNAL_ONLY` | Never use PSRAM |

The default is `CONFIG_MICRO_MP3_PREFER_PSRAM` when `SPIRAM` is enabled and `CONFIG_MICRO_MP3_INTERNAL_ONLY` otherwise. Prefer PSRAM conserves internal RAM at a slight performance cost; prefer internal RAM for better decode throughput when RAM is plentiful.

### Optional Formats

| Option | Description |
| ------ | ----------- |
| `CONFIG_MICRO_MP3_LAYER12` | Also decode MPEG 1 and MPEG 2 Layer I and Layer II (off by default) |
| `CONFIG_MICRO_MP3_FREE_FORMAT` | Also decode free-format streams (off by default) |

Free-format streams are very rare, so their decoding is compiled out unless `CONFIG_MICRO_MP3_FREE_FORMAT` is set; host builds use the CMake option `-DMICRO_MP3_FREE_FORMAT=ON`. It adds about 3.7 KB of flash on the ESP32-S3 and 3.4 KB of RAM, or 3.1 KB on top of Layers I and II (a 4096-byte bit reservoir in place of 2048, and `MP3_INPUT_BUFFER_SIZE` grows to 2920 bytes), and applies to every layer that is built in. See [Free Format](#free-format).

#### Layer I and II

MP3 is Layer III. Layer I (`.mp1`) and Layer II (`.mp2`, used in DAB and DVB broadcast audio) are rarely needed, so their decoding is compiled out unless `CONFIG_MICRO_MP3_LAYER12` is set; host builds use the CMake option `-DMICRO_MP3_LAYER12=ON`. It adds about 5.5 KB of flash on the ESP32-S3 and 256 bytes of RAM (`MP3_INPUT_BUFFER_SIZE` grows from 1536 to 1792 bytes). Off, Layer I and II frames are skipped like any other non-MP3 data, and the decoder behaves as a Layer III-only build.

With it on, the layer is detected from each frame header, so `.mp1`, `.mp2` and `.mp3` streams need no configuration, and `get_layer()` reports it. A change of layer mid-stream is reported as `MP3_STREAM_INFO_CHANGED`. Multichannel MPEG-2 Layer II streams decode as their backward-compatible stereo mix. Gapless trimming applies to Layer III only (Layer I and II streams carry no Xing/LAME data).

Layers I and II make more byte patterns valid frame headers, so junk in a Layer III stream looks like a Layer I or II header more often. A header that starts a Layer I or II stream, or switches the layer, is confirmed by the header after its frame like any other header that starts a stream or changes its format (see [Joining a Stream Partway](#joining-a-stream-partway)). Layer III streams decode exactly as in a Layer III-only build.

### Arduino (PlatformIO)

The Arduino framework in PlatformIO is community-supported and untested in CI. It needs Arduino-ESP32 3.x, which is built on ESP-IDF 5; Arduino-ESP32 2.x is built on ESP-IDF 4.4 and stops at the version check. With no Kconfig there, set the options above as defines in the project's `build_flags` (e.g. `-DMICRO_MP3_LAYER12` or `-DMICRO_MP3_FREE_FORMAT`).

## Performance

Decoding 48 kHz stereo MP3, single stream (128 kbps clip):

| Chip | Clock | Wall-clock (30s audio) | Per-task RTF | Throughput |
| ---- | ----- | ---------------------- | ------------ | ---------- |
| ESP32 (PSRAM), core 0 | 240 MHz | 4.3s to 5.3s | 0.142 to 0.175 | 5.7x to 7.0x real-time |
| ESP32 (PSRAM), core 1 | 240 MHz | 2.3s | 0.076 | 13.1x real-time |
| ESP32 (no PSRAM) | 240 MHz | 2.1s | 0.069 | 14.5x real-time |
| ESP32-S3 | 240 MHz | 1.7s | 0.056 | 17.9x real-time |
| ESP32-P4 | 360 MHz | 1.3s | 0.042 | 23.7x real-time |

With PSRAM, the ESP32 runs flash and PSRAM at 80 MHz (flash in DIO mode); without it, flash runs at 40 MHz in DIO mode (see [examples/decode_benchmark/README.md](examples/decode_benchmark/README.md)). Decoder state stays in PSRAM by default on every target that has it (the measured footprint lands entirely in PSRAM). On the original ESP32, where PSRAM is much slower than internal SRAM, that makes decoding on core 0 about 2x to 2.5x slower than with everything in internal RAM, but a single MP3 stream still decodes about 6x to 7x faster than real-time. Core 1 is much faster there while core 0 is idle and the decoder sits in the first 2 MB of PSRAM; see [Core 0 and core 1](examples/decode_benchmark/README.md#core-0-and-core-1). The other rows were measured on core 0. The ESP32-P4 decodes about 1.3x faster per stream than the ESP32-S3. On the ESP32 and ESP32-S3 the polyphase synthesis window, the decoder's largest single cost, is hand-scheduled Xtensa assembly, bit-identical to the C version. In ESP32 builds with PSRAM that support chips before revision 3 (ESP-IDF's PSRAM cache workaround), it fences every store against those chips' PSRAM bug; the ESP32 PSRAM rows were measured on such a chip. Decode cost scales with bitrate: the 320 kbps clip runs roughly 35% (ESP32 with PSRAM) to 50% (ESP32 without PSRAM) slower per frame than the 64 kbps clip.

On the original ESP32, decode time also depends on where the linker places the decoder in flash relative to the rest of the firmware, by up to about 25% for stereo with the decoder in PSRAM. That is why its core 0 row is a range, from builds of different versions whose own difference is only a few percent. A change elsewhere in an application can shift it either way with no change to the decoder; see [Code placement on the original ESP32](examples/decode_benchmark/README.md#code-placement-on-the-original-esp32).

The dual-core ESP32-S3 also scales across concurrent streams, each decoder instance on its own task and core (128 kbps clip):

| Concurrent tasks | Wall-clock (30s audio) | Per-task RTF | Throughput |
| ---------------- | ---------------------- | ------------ | ---------- |
| 1 | 1.7s | 0.056 | 17.9x real-time |
| 2 (one per core) | 1.9s | 0.062 | 16.2x real-time each |
| 3 | 3.9s | 0.128 | 7.8x real-time |
| 4 | 4.9s | 0.162 | 6.2x real-time |

Each stream decodes on a single thread. Running a second stream on the other core barely raises wall-clock time (1.9s against 1.7s) while nearly doubling combined throughput, but the two cores share one PSRAM bus, so adding a third and fourth task slows every task under contention. See [examples/decode_benchmark/README.md](examples/decode_benchmark/README.md) for per-frame timing statistics across all three bitrates, the test clip details, and instructions for running your own benchmark.

Mono output of the same stereo clips takes about half to two thirds of the time (decoder in PSRAM, core 0). The ESP32 rows give the range over several builds, the others are from one build each:

| Chip | Clip | Stereo output | Mono output |
| ---- | ---- | ------------- | ----------- |
| ESP32-S3 | 64 kbps | 1.37s | 0.71s |
| ESP32-S3 | 128 kbps | 1.69s | 0.92s |
| ESP32-S3 | 320 kbps | 2.00s | 1.31s |
| ESP32-P4 | 64 kbps | 1.03s | 0.55s |
| ESP32-P4 | 128 kbps | 1.27s | 0.71s |
| ESP32-P4 | 320 kbps | 1.55s | 1.05s |
| ESP32 (PSRAM) | 64 kbps | 3.8s to 4.5s | 1.8s to 2.2s |
| ESP32 (PSRAM) | 128 kbps | 4.5s to 5.3s | 2.3s to 2.6s |
| ESP32 (PSRAM) | 320 kbps | 5.2s to 5.9s | 3.3s to 3.4s |

## Memory Usage

| Allocation | Size | Notes |
| ---------- | ---- | ----- |
| Decoder state | ~20.9KB | ~14.5KB for `Mp3Decoder(1)`, always mono. PSRAM preferred by default. Free format adds 2KB |
| Internal input buffer | 1.5KB | MP3 frame accumulation (`MP3_INPUT_BUFFER_SIZE`, 1536 bytes; 1792 with Layer I and II, 2920 with free format) |
| PCM output buffer | 4.5KB | User-provided; `MP3_MIN_OUTPUT_BUFFER_BYTES` (4608 bytes) recommended, down to 4 bytes for stereo (see [Small Output Buffers](#small-output-buffers)) |

Total internal allocation: ~22.4KB, or ~16.0KB for `Mp3Decoder(1)` (decoder state + input buffer; ~3.4KB more with free format), made on the first `decode()` and kept until the decoder is destroyed; `reset()` reuses it for the next stream. The PCM output buffer is caller-owned.

**Stack:** a task that only runs the decoder peaks at about 1.5KB for MP3 and 2KB with Layer I or II, measured on the ESP32 and ESP32-S3. That includes the task's own overhead, but not the rest of your task's code, so leave room for that and for the PCM buffer if it is not on the heap.

**Flash:** about 34KB on the ESP32 and ESP32-S3 and 37KB on the ESP32-P4, without the [optional formats](#optional-formats).

## Testing

The wrapper is covered by a ctest suite (`tests/`) that decodes ffmpeg-generated fixtures and checks output against self-consistent references: the stream-info probe contract, chunked streaming at adversarial chunk sizes, with and without polling calls that carry no input, decode accuracy, reset and reuse, error codes, corrupt-frame recovery, leading-garbage resync, decoding from random start points with no false format, ID3v2 tag skipping, gapless (Xing/LAME) trimming, joined tracks of one format and wrong Xing frame counts, the track length and VBRI headers, mono and stereo output of streams with another channel count, free-format streams (lame `--freeformat` fixtures, and free-format copies of standard streams, which must decode identically), Layer I and II decoding (Layer I and joint stereo Layer II from frames the test builds, since common encoders write neither) and mid-stream layer changes, including back to the same Layer III stream, and output buffers smaller than an MP3 frame, which must give byte-identical output.

```bash
cd tests
cmake -DENABLE_SANITIZERS=ON -B build && cmake --build build
(cd build && ctest --output-on-failure)
```

The test, conformance, fuzz and `mp3_to_wav` builds turn on Layer I and II (`MICRO_MP3_LAYER12`) and free-format (`MICRO_MP3_FREE_FORMAT`) decoding so they are exercised; configure the tests with `-DMICRO_MP3_LAYER12=OFF -DMICRO_MP3_FREE_FORMAT=OFF` to test the default build, where such streams must be rejected. CI runs every combination.

Fixtures are checked into `tests/data/`; regenerate them with `tests/generate_test_data.sh` (needs ffmpeg with libmp3lame and the lame CLI). The host tool can also be run directly under AddressSanitizer and UBSan:

```bash
cd host_examples/mp3_to_wav
cmake -DENABLE_SANITIZERS=ON -B build && cmake --build build
./build/mp3_to_wav input.mp3 output.wav
```

Add `-DENABLE_WERROR=ON` to either cmake command to treat warnings as errors (off by default). A libFuzzer harness lives in [tests/fuzz/](tests/fuzz/) for fuzzing the streaming decoder; see its README for build and run instructions. An ISO conformance gate lives in [tests/conformance/](tests/conformance/), decoding the ISO/IEC 11172-4 and 13818-4 Layer I, II and III vectors and comparing PCM against the reference output shipped with each vector at a full-accuracy PSNR and peak threshold; its `--partial` mode decodes every vector with small output buffers under the sanitizers and requires byte-identical output. See its README for the accuracy criteria and how to run it.

## License

[Apache License 2.0](LICENSE)

## Links

- [OpenCore MP3 Decoder](https://android.googlesource.com/platform/external/opencore/)
- [ISO 11172-3 (MP3 specification)](https://www.iso.org/standard/22412.html)
- [ESP-IDF Programming Guide](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/index.html)
