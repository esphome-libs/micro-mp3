# ESP32 MP3 Decode Benchmark

Benchmarks MP3 decoding performance by decoding three 30-second MP3 clips in a loop, reporting per-frame timing statistics (min/max/avg/stddev). Tests 64kbps, 128kbps, and 320kbps bitrates. Demonstrates concurrent decoding with independent decoder instances across up to 4 tasks pinned to alternating cores.

## Features

- Three 30-second test audio clips (public domain), linked into flash from `main/clip_{64k,128k,320k}.mp3` with ESP-IDF's `EMBED_FILES` (see `main/CMakeLists.txt`):
  - **64 kbps**: stereo (~235KB)
  - **128 kbps**: stereo (~470KB)
  - **320 kbps**: stereo (~1174KB)
- Per-frame timing with statistical analysis
- Setup vs. decode time split, plus per-decoder memory footprint (single-task runs)
- Concurrent decoding demonstration with 1, 2, 3, and 4 independent decode tasks
- Tasks pinned to alternating cores (task 0 → core 0, task 1 → core 1, etc.)
- Pre-configured for maximum performance (240MHz, 360MHz on the P4, PSRAM, `-O2`)

## Building and Flashing

### Prerequisites

- ESP-IDF (CI builds with v5.5)
- ESP32, ESP32-S3, or ESP32-P4 development board with PSRAM

### Build and Flash

The project takes the library from this repository through `EXTRA_COMPONENT_DIRS` in `CMakeLists.txt`. ESP-IDF names a component after its directory, so the repository checkout must be named micro-mp3, the default git clone name. From this directory, with one build directory per target:

```bash
# ESP32, ESP32-S3 or ESP32-P4
idf.py -B build/esp32s3 -DSDKCONFIG=build/esp32s3/sdkconfig set-target esp32s3 build
idf.py -B build/esp32s3 -p /dev/ttyUSB0 flash monitor
```

ESP-IDF adds the target's `sdkconfig.defaults.<target>` on its own. Each build keeps its `sdkconfig` in its build directory, so targets build side by side; after the first build, `-B` alone finds the right one.

### Configuration Options

The default configuration is optimized for maximum performance. To customize, edit `sdkconfig.defaults` (all targets) or `sdkconfig.defaults.<target>`, then delete that target's `build/<target>/sdkconfig` so the next build picks up the change.

The benchmark runs up to 4 concurrent tasks. To set a different cap (for example, 1 on a board that cannot sustain more than one concurrent stream), pass `DECODE_BENCH_MAX_CONCURRENT_TASKS` when configuring:

```bash
idf.py -B build/esp32 -DSDKCONFIG=build/esp32/sdkconfig -DDECODE_BENCH_MAX_CONCURRENT_TASKS=1 set-target esp32 build
```

The value stays in that build directory's CMake cache, so later builds there keep it. To return to the default, clear it (or delete the build directory):

```bash
idf.py -B build/esp32 -DDECODE_BENCH_MAX_CONCURRENT_TASKS= reconfigure
```

For the full ESP-IDF configuration:

```bash
idf.py -B build/esp32s3 menuconfig
```

Navigate to **Component config → microMP3 Decoder** to adjust:

- Memory placement (PSRAM vs internal RAM for decoder state)

## Expected Output

Each iteration tests all three clips with 1, 2, 3, and 4 concurrent tasks, followed by a summary:

```text
I (951) DECODE_BENCH: === ESP32 MP3 Decode Benchmark ===
I (951) DECODE_BENCH: Audio: 30s Beethoven Symphony No. 3 (from 1:00), 48kHz stereo
I (961) DECODE_BENCH:   MP3 64kbps:  240744 bytes
I (961) DECODE_BENCH:   MP3 128kbps: 481128 bytes
I (971) DECODE_BENCH:   MP3 320kbps: 1202280 bytes
I (971) DECODE_BENCH: Free heap: 8718392 bytes
I (981) DECODE_BENCH: Free PSRAM: 8386156 bytes
I (981) DECODE_BENCH: Free Internal: 332236 bytes
I (981) DECODE_BENCH: Concurrent decode test: up to 4 independent tasks

I (1001) DECODE_BENCH: --- MP3 64kbps (48kHz stereo) - 1 concurrent task ---
I (1011) DECODE_BENCH: Task 0 starting MP3 decode on core 0...
I (2371) DECODE_BENCH: Task 0 finished (1363 ms)
I (2371) DECODE_BENCH: Task 0: Frame (us): min=1013 max=2002 avg=1085.2 sd=42.3 (n=1251)
I (2381) DECODE_BENCH: Task 0: Total: 1363 ms (setup: 0 ms, decode: 1362 ms), 30.0s audio, RTF: 0.045 (22.0x), decode RTF: 0.045 (22.0x), 48000 Hz, 2 ch, 64 kbps, core 0
I (2391) DECODE_BENCH: Task 0: Decoder footprint: 27660 bytes (internal: 0, PSRAM: 27660) (decoder state + PCM buffer)

...

I (11111) DECODE_BENCH: --- Summary (MP3 64kbps (48kHz stereo)) ---
I (11121) DECODE_BENCH:   1 task:     1368 ms
I (11121) DECODE_BENCH:   2 tasks:    1467 ms
I (11121) DECODE_BENCH:   3 tasks:    3056 ms
I (11131) DECODE_BENCH:   4 tasks:    3968 ms

...

I (38621) DECODE_BENCH: All decodes successful: YES
I (38631) DECODE_BENCH: Free heap: 8718084 bytes
I (38631) DECODE_BENCH: Min free heap ever:     8584628 bytes
I (38641) DECODE_BENCH: Min free internal ever: 309112 bytes
I (38641) DECODE_BENCH: Min free PSRAM ever:    8275516 bytes
```

The MP3 header probe is a few-byte parse, so `setup` is effectively 0 ms and `decode RTF` tracks the overall RTF; the split is reported for parity with the other codec benchmarks. The decoder footprint lands entirely in PSRAM here because decoder state defaults to PSRAM and `MALLOC_CAP_DEFAULT` resolves to PSRAM under this configuration; it is reported only for single-task runs.

### Output Fields

- **Frame (us)**: Per-frame decode time statistics (min/max/avg/sd in microseconds, n = frame count)
- **Total**: Wall-clock time to decode all audio, split into one-time `setup` (header probe + decoder init) and `decode`
- **RTF**: Real-Time Factor (total_time / audio_duration). RTF < 1 means faster than real-time
- **decode RTF**: Same factor with setup time excluded, so it reflects decode speed alone
- **Nx**: How many times faster than real-time playback (1/RTF)
- **Decoder footprint**: Bytes held by the decoder while running (decoder state + PCM buffer), split by internal RAM vs PSRAM. Logged only for single-task runs, where the global heap counters have no other writers
- **Min free ... ever**: Low-water marks since boot (overall heap, internal RAM, PSRAM). Captured after each iteration, they record the trough during peak concurrency even though every task has since exited
- **core N**: Which CPU core the task ran on

### Performance Scaling

The benchmark shows how performance scales with concurrent tasks. Each stream decodes on a single thread; concurrency comes from running independent decoder instances, one per task. The numbers below were measured on each board. Wall-clock is from the per-clip summary; per-task RTF is the slowest task in that run.

#### ESP32-S3 (240 MHz, octal PSRAM)

**MP3 64kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.4s | 0.045 (22.0x) | Single task on one core |
| 2 | 1.5s | 0.049 (20.5x) | One task per core |
| 3 | 3.1s | ~0.101 (9.9x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 4.0s | ~0.132 (7.6x) | Two tasks per core |

**MP3 128kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.7s | 0.056 (17.9x) | Single task on one core |
| 2 | 1.9s | 0.062 (16.2x) | One task per core |
| 3 | 3.9s | ~0.128 (7.8x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 4.9s | ~0.162 (6.2x) | Two tasks per core |

**MP3 320kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 2.0s | 0.066 (15.1x) | Single task on one core |
| 2 | 2.2s | 0.074 (13.5x) | One task per core |
| 3 | 4.7s | ~0.155 (6.5x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 5.8s | ~0.192 (5.2x) | Two tasks per core |

With 2 tasks (one per core), combined throughput nearly doubles while wall-clock time only grows ~7-12%. The 3- and 4-task cases are slower per task because tasks share a core: the contention shows up as large standard deviations and high max frame times. Higher bitrates cost more per frame, with 320kbps running roughly 45% slower per frame than 64kbps.

#### ESP32-P4 (360 MHz, hex PSRAM)

**MP3 64kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.0s | 0.034 (29.1x) | Single task on one core |
| 2 | 1.0s | 0.035 (28.9x) | One task per core, ~58x combined |
| 3 | 2.1s | ~0.069 (14.5x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 2.1s | ~0.071 (14.0x) | Two tasks per core |

**MP3 128kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.3s | 0.042 (23.7x) | Single task on one core |
| 2 | 1.3s | 0.043 (23.4x) | One task per core, ~47x combined |
| 3 | 2.6s | ~0.085 (11.7x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 2.7s | ~0.091 (11.0x) | Two tasks per core |

**MP3 320kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.5s | 0.051 (19.4x) | Single task on one core |
| 2 | 1.6s | 0.052 (19.3x) | One task per core, ~39x combined |
| 3 | 3.1s | ~0.104 (9.6x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 3.7s | ~0.123 (8.2x) | Two tasks per core |

The P4 decodes about 1.3x faster per stream than the S3 and scales nearly linearly to two tasks (one per core), where the second stream barely moves wall-clock time, before bus contention shows up at three and four.

#### ESP32 (240 MHz, quad PSRAM)

Measured on an ESP32 (rev v1.0) with flash at 80 MHz in DIO mode and PSRAM at 80 MHz, as `sdkconfig.defaults.esp32` sets.

These tables come from one build of 0.6.2 with a favorable [code placement](#code-placement-on-the-original-esp32). One build of 0.7.0 took 22% to 25% longer for a single task (4.5s, 5.3s and 5.9s at 64, 128 and 320 kbps) and 1% to 8% longer for two to four, most of it from placement.

This chip is older than revision 3, so the build needs ESP-IDF's PSRAM cache workaround, which is on by default. With it, the Xtensa polyphase window (`pvmp3_polyphase_filter_window_xtensa.S`) fences each of its stores, and GCC those of the C++ code. A build for revision 3 and later only (`CONFIG_ESP32_REV_MIN_3=y`) turns the workaround off and needs no fences.

ESP-IDF requires 80 MHz flash before it allows 80 MHz PSRAM (at 40 MHz flash, `CONFIG_SPIRAM_SPEED_80M` silently falls back to 40 MHz). Before using these clocks in an application, note that some ESP32-WROVER-B and -E batches run flash at 80 MHz but PSRAM only at 40 MHz, and fail at boot with "PSRAM chip not found or not supported". Set `CONFIG_SPIRAM_SPEED_40M=y` on those boards.

**MP3 64kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 3.6s | 0.120 (8.4x) | Single task on one core |
| 2 | 9.0s | ~0.298 (3.4x) | One task per core |
| 3 | 14.2s | ~0.471 (2.1x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 19.9s | ~0.664 (1.5x) | Two tasks per core |

**MP3 128kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 4.3s | 0.142 (7.0x) | Single task on one core |
| 2 | 10.3s | ~0.342 (2.9x) | One task per core |
| 3 | 16.1s | ~0.535 (1.9x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 22.5s | ~0.749 (1.3x) | Two tasks per core |

**MP3 320kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 4.9s | 0.162 (6.2x) | Single task on one core |
| 2 | 11.5s | ~0.383 (2.6x) | One task per core |
| 3 | 18.5s | ~0.616 (1.6x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 25.3s | ~0.844 (1.2x) | Two tasks per core |

A single MP3 stream decodes 6.2x to 8.4x faster than real-time on the ESP32 with PSRAM, depending on bitrate: its PSRAM is quad rather than octal, and one small cache per core serves both code from flash and data in PSRAM. Per-task time grows about 2.4x with two concurrent streams under PSRAM bus contention. Four streams still decode in real time at all three bitrates.

##### Core 0 and core 1

The single task in the tables above runs on core 0. The same task pinned to core 1 takes 45% to 48% less time:

| Clip | Core 0 | Core 1 |
| ---- | ------ | ------ |
| 64kbps | 3.6s, 0.120 (8.4x) | 1.9s, 0.062 (16.2x) |
| 128kbps | 4.3s, 0.142 (7.0x) | 2.3s, 0.076 (13.1x) |
| 320kbps | 4.9s, 0.162 (6.2x) | 2.7s, 0.089 (11.2x) |

ESP-IDF maps the first 2 MB of PSRAM through core 0's cache whichever core reads it, so on core 1 the decoder's data and its code no longer compete for one cache. The gain depends on two things that hold in this benchmark: the decoder's memory is in those first 2 MB, and core 0 is idle, leaving its cache to the decoder. An application whose core 0 is mostly idle can gain from decoding on core 1. To repeat the core 1 runs, pin the task to core 1 in `main/decode_benchmark.cpp` and build with `DECODE_BENCH_MAX_CONCURRENT_TASKS=1`.

#### ESP32 without PSRAM (240 MHz, 40 MHz DIO flash)

The same ESP32 (rev v1.0) with PSRAM disabled and flash at 40 MHz in DIO mode, a common setup for plain ESP32 modules. Decoder state and the PCM buffer are in internal RAM (27,660 bytes per stream). To build it, add these settings in a file of their own and list it after the example's defaults:

```text
CONFIG_SPIRAM=n
CONFIG_ESPTOOLPY_FLASHFREQ_40M=y
CONFIG_ESPTOOLPY_FLASHFREQ_80M=n
```

```bash
idf.py -B build/esp32-nopsram -DSDKCONFIG=build/esp32-nopsram/sdkconfig "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.esp32;/path/to/nopsram.defaults" set-target esp32 build
```

**MP3 64kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.7s | 0.055 (18.2x) | Single task on one core |
| 2 | 1.7s | 0.055 (18.0x) | One task per core, ~36x combined |
| 3 | 3.3s | ~0.109 (9.2x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 3.3s | ~0.109 (9.1x) | Two tasks per core |

**MP3 128kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 2.1s | 0.069 (14.5x) | Single task on one core |
| 2 | 2.1s | 0.070 (14.4x) | One task per core, ~29x combined |
| 3 | 4.1s | ~0.136 (7.3x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 4.1s | ~0.137 (7.3x) | Two tasks per core |

**MP3 320kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 2.5s | 0.084 (11.9x) | Single task on one core |
| 2 | 2.6s | 0.086 (11.6x) | One task per core, ~23x combined |
| 3 | 5.0s | ~0.167 (6.0x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 5.0s | ~0.167 (6.0x) | Two tasks per core |

With nothing in PSRAM the ESP32 decodes 1.9x to 2.2x faster than with it, and two streams (one per core) take only 1-2% more wall-clock time than one, since there is no shared PSRAM bus.

### Code placement on the original ESP32

On the original ESP32, one small cache per core holds code and read-only data from flash, and data from PSRAM. The decoder's busiest code and its ~12 KB of lookup tables (Huffman tables, the dequantizer's power table, the synthesis window) share that cache with the rest of the firmware, so where the linker happens to put them changes the decode time by itself. A change elsewhere in the application, such as another component, another ESP-IDF version or a different log level, moves the decoder in flash and can make it noticeably faster or slower with no change to its code.

In a test app on the ESP32 above (no PSRAM, 40 MHz DIO flash), shifting the unchanged decoder by 0 to 2 KB in flash changed the decode time by up to 7% for a 128 kbps stereo file and up to 31% for a 64 kbps 22.05 kHz mono file. With the whole library in IRAM, out of the cache's way, the variation was gone. Even the slowest layout used under 5% of one core for the mono file, so this matters for throughput comparisons, not for keeping up with playback.

With the decoder in PSRAM the effect is larger, and where its memory lands matters too. On the same ESP32 (80 MHz flash and PSRAM, core 0), the start of each stereo clip was decoded with the code shifted in 8 steps of 2 KB and the decoder's memory in 8 steps of 2 KB. The median over the memory positions varied with the code position by 24% at 64 kbps, 19% at 128 kbps and 13% at 320 kbps. Single combinations took up to twice as long as the fastest. Averaged over all 64 combinations, 0.7.0 is about 5% slower than 0.6.2 (2% to 4% by the median).

Two consequences when comparing builds on the original ESP32:

- Reflashing the same image repeats its timing to within 0.1%, so one build per version cannot tell a decoder change from a layout change. Differences of several percent between two firmware images (up to about 7% for stereo without PSRAM, 25% with it, and far more for low-rate mono streams) can be layout alone.
- To compare two decoder versions, build each several times with the code shifted, for example by adding a padding function of varying size to the application, and compare the averages. Or measure with the library in IRAM, which takes away the cache but costs about 37 KB of IRAM.

The ESP32-S3 and ESP32-P4 numbers above also come from single builds. Their layout sensitivity has not been measured here, so read small differences between their builds with the same care.

## Concurrent Decoding

This example runs multiple independent decoder instances in parallel. Each FreeRTOS task:

- Creates its own `Mp3Decoder` instance (lazy-initialized on first `decode()` call)
- Allocates its own PCM output buffer on the heap (not the stack)
- Is pinned to a specific core (alternating 0, 1, 0, 1)
- Decodes independently without interference

All tasks decode simultaneously with correct results, confirming that separate instances do not interfere. A single instance is still not thread-safe: never share one across tasks. To decode multiple streams at once, give each task its own decoder.

## Regenerating Test Audio

The included test audio uses a public domain recording. To regenerate or use different audio, write the new clips over the ones in `main/`; the build embeds them as they are:

```bash
# Download source (e.g., Beethoven Symphony No. 3 from Musopen on Archive.org)
curl -L -o source.flac "https://..."

# Extract 30 seconds starting at 1:00

# MP3 at 64kbps
ffmpeg -i source.flac -ss 60 -t 30 -c:a libmp3lame -b:a 64k main/clip_64k.mp3

# MP3 at 128kbps
ffmpeg -i source.flac -ss 60 -t 30 -c:a libmp3lame -b:a 128k main/clip_128k.mp3

# MP3 at 320kbps
ffmpeg -i source.flac -ss 60 -t 30 -c:a libmp3lame -b:a 320k main/clip_320k.mp3
```

Keep clips ~30 seconds to fit in flash.

## Memory Usage

| Type | Size | Notes |
| ---- | ---- | ----- |
| Flash (audio only) | ~1.9MB | ~235KB (64k) + ~470KB (128k) + ~1174KB (320k) |
| Task stack | ~5KB each | Per FreeRTOS task (`5192` bytes); PCM buffer is heap-allocated separately |
| PCM output buffer | 4.5KB each | Heap-allocated per task (`MP3_MIN_OUTPUT_BUFFER_BYTES` = 4608 bytes) |
| Decoder state | ~21KB | Allocated on first `decode()` call; PSRAM preferred by default |
| Decoder footprint | 27660 bytes per stream | Decoder state + internal input buffer + PCM buffer combined. The benchmark logs this per single-task run as "Decoder footprint"; it lands entirely in PSRAM under the default configuration (internal: 0) |

With concurrent tasks the footprint is roughly Nx the single-stream number (about 111KB for 4 tasks), plus a ~5KB stack per task. Per-iteration the benchmark also logs the low-water marks (`Min free heap/internal/PSRAM ever`), which capture the trough during the peak-concurrency phase even after every task has exited.

## Troubleshooting

| Problem | Solution |
| ------- | -------- |
| Watchdog timeout | Disabled by default in `sdkconfig.defaults`; re-check if customizing |
| Stack overflow | PCM buffer must be heap-allocated, not on the FreeRTOS stack |
| Allocation failures | Check PSRAM is enabled; reduce concurrent task count |

## Technical Details

**Test Audio**: Beethoven Symphony No. 3 "Eroica", Op. 55, 30s extract starting at 1:00.

- Performer: Czech National Symphony Orchestra
- Source: [Musopen Collection](https://archive.org/details/MusopenCollectionAsFlac) on Archive.org
- License: Public Domain
- Formats: MP3 64kbps, 128kbps, 320kbps, all 48kHz stereo

**Timing**: Uses `esp_timer_get_time()` for microsecond precision. Only measures `decoder.decode()` calls that produce samples.
