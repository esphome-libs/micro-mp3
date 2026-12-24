# microMP3: Claude Development Guide

ESP-IDF component wrapping a forked OpenCore MP3 decoder (fixed-point MPEG 1/2/2.5 Layer III, plus optional MPEG 1/2 Layers I and II) with PSRAM-aware allocation, lazy init, built-in frame synchronization, gapless trimming, and selectable EQ presets. Apache 2.0.

## Documentation Map

- [README.md](README.md) - Public API, usage example, Kconfig options, EQ presets, return codes, performance and memory numbers
- [src/opencore-mp3dec/CHANGES.md](src/opencore-mp3dec/CHANGES.md) - File-by-file changelog of the OpenCore fork vs upstream

## Layout

```text
src/opencore-mp3dec/        # Forked OpenCore MP3 decoder, modified in place (no submodule, no patches)
src/mp3_decoder.cpp         # Mp3Decoder C++ wrapper (frame sync, probe, ID3v2 skip, gapless trim)
include/micro_mp3/          # Public API header (mp3_decoder.h)
cmake/                      # Build modules (source lists, host and ESP-IDF configuration)
examples/decode_benchmark/  # ESP32 benchmark example (esp32, esp32s3, esp32p4)
host_examples/mp3_to_wav/   # mp3_to_wav CLI decoder
tests/                      # Mp3Decoder unit tests (ctest; fixtures in tests/data/)
tests/fuzz/                 # libFuzzer harness (self-contained CMake project, not part of ctest)
tests/conformance/          # ISO 11172-4/13818-4 Layer I/II/III accuracy gate (self-contained CMake project, not part of ctest)
tests/xtensa_window/        # ESP-IDF test of the Xtensa polyphase window vs the C version, run under QEMU in CI (run_qemu.py)
script/clang-tidy.sh        # Lint wrapper (uses the mp3_to_wav build's compile_commands.json)
```

## Build and Test

### ESP32 (ESP-IDF)

The ESP32 benchmark builds with `idf.py` (CI: ESP-IDF v5.5), one build directory per target with its `sdkconfig` inside. ESP-IDF names a component after its directory, so the checkout must be named `micro-mp3`.

```bash
cd examples/decode_benchmark
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build   # configure + build (also esp32, esp32p4)
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor                                  # flash and watch benchmark output
idf.py -B build/esp32s3 menuconfig                                                     # Component config, microMP3 Decoder
```

### Host (macOS/Linux)

```bash
cd host_examples/mp3_to_wav
cmake -DENABLE_SANITIZERS=ON -B build && cmake --build build
./build/mp3_to_wav input.mp3 output.wav
```

### Unit tests

```bash
cd tests
cmake -DENABLE_SANITIZERS=ON -B build && cmake --build build
ctest --test-dir build --output-on-failure
```

Fixtures are checked into `tests/data/`; regenerate with `tests/generate_test_data.sh` (needs ffmpeg with libmp3lame, plus the lame CLI for the CRC-protected fixture). Most tests use the all-at-once full-buffer decode of a fixture as a self-consistency reference that streamed and modified-input decodes must match; `decode_accuracy` additionally checks recovered tone power with a Goertzel filter.

Add `-DENABLE_WERROR=ON` to the host or test cmake command to treat warnings as errors (off by default). With `ENABLE_SANITIZERS=ON` the build disables only UBSan's `shift-base` check. The OpenCore DSP intentionally left-shifts negatives in ~100 documented places; all other checks stay live.

## Working Notes

- Edit OpenCore files directly in `src/opencore-mp3dec/` - there is no staging or patching step. Record any upstream divergence in `src/opencore-mp3dec/CHANGES.md`.
- Every external OpenCore symbol is renamed to `mmp3_*` by `src/opencore-mp3dec/symbol_prefix.h` (so the library links beside `esp_audio_codec`). A new non-static function or table needs a line there; the `symbol_prefix` test catches those from the C++ sources, not assembly labels.
- Layers I and II are optional, off by default: Kconfig `CONFIG_MICRO_MP3_LAYER12` / CMake `-DMICRO_MP3_LAYER12=ON` define `MICRO_MP3_LAYER12` (PUBLIC, since `MP3_INPUT_BUFFER_SIZE` depends on it). Off, the build must stay behaviorally identical to a Layer III-only decoder (Layer I/II headers rejected; `LAYER12_ENABLED` folds the Layer I/II code away). The tests, conformance, fuzz and mp3_to_wav builds turn it on; CI also runs the unit tests and the conformance partial check with it off (`layer12_disabled`, `MICRO_MP3_LAYER12=OFF run_conformance.sh --partial`, and once more with `MICRO_MP3_FREE_FORMAT=OFF`). The code lives in `src/opencore-mp3dec/pvmp3_layer12.cpp` (our addition, not upstream). They write subband samples into the same `work_buf_int32` layout the Layer III IMDCT leaves, so the equalizer and resumable synthesis are shared. Samples are decoded one subband at a time, not in bitstream order (a subband's codes repeat at a constant bit stride), from a copy of the frame in the Layer III bit reservoir (`frameWords`, a union with `mainDataBuffer`; the 512 bytes a later Layer III frame may refer to are saved in `Scratch_mem` around it, which `layer3_resumes` checks); a sample is one `muluh` and an add, with the truncation bias folded into the added constant. A Layer II frame is two 18-step blocks like MPEG-1 Layer III; a Layer I frame is one 12-step block (`synthBlockSteps`). No bit reservoir of their own: the whole frame must be in the input before decoding, and a frame whose fields run past its end is dropped (`MP3_DECODE_ERROR`). Illegal codes are clamped to the quantizer's top level, which keeps every subband sample below 2.0 and the synthesis DCT clear of int32 overflow. Free format, when built in, decodes in Layer I and II as in Layer III (see the free-format note below). A layer change mid-stream is reported as `MP3_STREAM_INFO_CHANGED`. Xing/Info/LAME gapless trimming is Layer III only.
- The wrapper accepts a stream's first header, and a header that would change the stream's format (layer, MPEG version, sample rate or channel count), only once the 4 bytes after its frame confirm it (a header of the same format or a tag magic). The only unconfirmed exception: a stream's first frame when a call with no input finds that whole frame buffered (a one-frame file). An empty call otherwise discards nothing, and a format change is never taken unconfirmed: an empty call finding one keeps its bytes and returns `MP3_OK`, unless a whole frame of the current stream is buffered behind it (junk before the end of the input), which it resyncs onto (`holds_frame_behind()`; with free format built in, the probe does the same for a first header cut by the end of a short input, behind which a whole frame of any format is buffered that the next header confirms; a frame merely ending at the buffered end counts only for the current stream, since callers polling between small pieces make the buffer end exactly at some junk frame's end now and then). Bytes left after a frame that a tag confirmed start that tag (`classify_leftover()`). Without this, joining a stream mid-frame or losing bytes mid-stream locks onto a junk header with a false format a few percent of the time (more with Layer I/II built in), and callers that cannot change format once audio starts (ESPHome) stop the stream on the `MP3_STREAM_INFO_CHANGED` that follows. Frames that keep the stream's format are not confirmed, so normal streams decode byte-identically and still zero-copy (`needs_confirmation()`, `confirms_frame()`).
- Free format is optional, off by default: Kconfig `CONFIG_MICRO_MP3_FREE_FORMAT` / CMake `-DMICRO_MP3_FREE_FORMAT=ON` define `MICRO_MP3_FREE_FORMAT`. Its measuring costs ordinary streams a little (up to 1.5 KB more input before audio after a join or lost bytes, when junk looks like a free-format header), and almost nobody has such files. Off, the decoder must behave call by call exactly as if the feature did not exist: bitrate index 0 is an invalid header, so gate anything new on `FREE_FORMAT_ENABLED` (wrapper) or `IS_FREE_FORMAT()` (OpenCore). `Mp3FrameInfo` and the class layout do not depend on it. The test, conformance, fuzz and mp3_to_wav builds turn it on; CI runs the unit tests in every combination with `MICRO_MP3_LAYER12` (`free_format_disabled`).
- Free format, when built in: the header gives no length, so the wrapper measures it (`measure_free_frame()`): the next header with the same version, layer, protection bit, sample rate and channel count, also free format, from a structural floor (header + CRC + Layer III side info; lame goes down to 8 kbps) up to the highest standard bitrate's frame length. The frames after a candidate must end on such headers too, as many as fit `FREE_SEARCH_BYTES` (the input buffer), up to `FREE_GAPS_MAX` (8), and at least two (`RunEnd` says how a run ended): a tag ends a run at any length; the end of the input (empty call) after two gaps, since a caller polling between small pieces finds the buffer ending at any junk pair's end; a header of another format or bitrate after two gaps, if its own next header bears it out (`new_stream_follows()`; `l2-nonstandard-fl1_fl2_ff` needs this); bytes that start no new stream after `FREE_GAPS_DAMAGE` (4) gaps (damage), unless a pattern was passed over. Once a header-like pattern was rejected (junk), a candidate needs all 8. So two frames must fit the search: frames over 766 bytes (894 with Layer I/II) never decode; accepting one gap made `l3-nonstandard-big-iscf` lock in the Layer III-only build. A candidate whose first frame holds a confirmed standard header is vetoed (`standard_frame_inside()`): the `l3-he_*` vectors repeat a free-format pattern at a fixed offset of every frame. Measuring confirms the header. A free-format header confirms only a free-format frame (`confirms_frame()`), so planted patterns do not help junk standard headers. An empty call may be a caller polling between pieces: it accepts a run ending exactly at the buffered end and rejects nothing (`input_ended`); an undecided first header on an empty call yields to a whole confirmed frame behind it (`holds_frame_behind()`). `free_need_` skips re-measuring on calls with input until the bytes an undecided measurement waits for arrive. The length is kept per stream, also across resyncs (`free_format_`, applied by `parse_header()` for the current format only), and handed to OpenCore as `freeFormatFrameLength` (bounded there by `BUFSIZE`). A stored-length frame is decoded only with the 4 bytes after it starting a frame or tag (`free_length_stale()`; decode_direct buffers a frame without them), or it is measured again, falling back to the stored length when nothing else fits within the search on a call with input (trailing bytes). An empty call decodes a whole stored-length frame without those 4 bytes (the last frame) unless the bytes after it so far cannot start a header or tag or the stream's next header lies inside it; never with a stale length. Frames that get longer at a same-format join cannot be told from the end on a poll. `l2-nonstandard-free_format` is `l2-fl10` with zeroed bitrate indices and stale CRCs, so it mutes and stays out of the accuracy gate. `l3-nonstandard-big-iscf` is junk dense with free-format patterns; it must stay empty in both builds when input is not polled (CI runs the partial check with `MICRO_MP3_LAYER12=OFF` too).
- Fixed-point only, C equivalent on all platforms. No Xtensa `mulsh` path (unlike micro-aac); expect lower throughput on Xtensa than AAC-LC. Watch for integer overflow when touching the DSP.
- Accuracy is gated by tolerances, never fixed hashes: the conformance run's PSNR floor, 2 LSB peak, and mean error over all gated vectors (`MAX_BIAS`, +/-0.02 LSB). Each truncating Q32 term is off by half a unit on average (low for `fxp_mac32_Q32`, high for `fxp_msb32_Q32`), so a sum of them needs the net bias added back (the polyphase window starts its sums at `0x24`/`0x28` instead of the rounding `0x20`); the Xtensa window must change in step, which the QEMU test checks.
- Stores in Xtensa assembly: put `STORE_BARRIER` on the line after each one (`pvmp3_polyphase_filter_window_xtensa.h` says why). ESP32s before revision 3 lose unfenced stores to PSRAM, which QEMU does not show; `run_qemu.py esp32_psram` checks the disassembly instead.
- `Mp3Decoder` allocates lazily on the first `decode()`; the constructor always succeeds. The first `decode()` returns `MP3_STREAM_INFO_READY` (2) with `samples_decoded == 0` - read `get_sample_rate()`/`get_channels()`/`get_bitrate()`, then call again for PCM. Always check for this code.
- `MP3_DECODE_ERROR` is recoverable: advance input by `bytes_consumed` and keep going (the wrapper already skipped the bad frame). Only `result < 0` other than that is fatal.
- Output buffer: `MP3_MIN_OUTPUT_BUFFER_BYTES` (4608, the 1152-sample stereo worst case) is the recommended size and takes a whole MP3 frame per call; despite the name, the real minimum is one frame (4 bytes stereo). A smaller buffer gets the frame across several calls: pending output goes out first with `bytes_consumed == 0` and fills the buffer (or finishes the frame), and NEED_MORE_DATA / end of stream / STREAM_INFO_CHANGED come only once `get_pending_samples()` is 0. After the last input, drain with `decode(nullptr, 0, ...)`. Never pass `sizeof(pointer)`.
- Partial output lives in pvmp3: `pvmp3_framedecoder()` decodes through the IMDCT and leaves the PCM pending; `pvmp3_synthesize()` writes 32-frame time steps and resumes from a saved granule/step. With less than a step of room, the wrapper synthesizes the step into `pvmp3_stepBuffer()` (a union over `Scratch_mem`, free between frames since pending output always drains before the next `pvmp3_framedecoder()`) and copies it out in pieces (`staged_begin_`/`staged_end_`). The wrapper's `emit_pending()` applies the gapless trims per step. Nothing may keep data in `Scratch_mem` across calls. A whole-frame buffer must stay byte-identical to the one-call decode.
- `samples_decoded` is per channel: stereo `1152` means 2304 `int16_t` written. `get_bitrate()` is kbps and may vary per frame on VBR.
- In FreeRTOS tasks, heap-allocate PCM buffers - a 4608-byte buffer on the stack risks overflow.
- Zero-copy direct path: when a full frame is available with no buffered leftover, `decode_direct()` hands the caller's pointer straight to OpenCore (no memcpy). Keep the input alive for the duration of the call.
- Decoder state plus PSRAM-aware placement is Kconfig-controlled (`MICRO_MP3_PREFER_PSRAM` and friends; see README/Kconfig). Besides memory placement, the only configuration is the optional Layer I and II and free-format decoding. Host builds use plain `malloc`.
