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
I (1230) DECODE_BENCH: === ESP32 MP3 Decode Benchmark ===
I (1230) DECODE_BENCH: Audio: 30s Beethoven Symphony No. 3 (from 1:00), 48kHz stereo
I (1240) DECODE_BENCH:   MP3 64kbps:  240744 bytes
I (1240) DECODE_BENCH:   MP3 128kbps: 481128 bytes
I (1250) DECODE_BENCH:   MP3 320kbps: 1202280 bytes
I (1250) DECODE_BENCH: Free heap: 17106868 bytes
I (1260) DECODE_BENCH: Free PSRAM: 16774632 bytes
I (1260) DECODE_BENCH: Free Internal: 332236 bytes
I (1270) DECODE_BENCH: Concurrent decode test: up to 4 independent tasks

I (1280) DECODE_BENCH: --- MP3 64kbps (48kHz stereo) - 1 concurrent task ---
I (1290) DECODE_BENCH: Task 0 starting MP3 decode on core 0...
I (2660) DECODE_BENCH: Task 0 finished (1369 ms)
I (2660) DECODE_BENCH: Task 0: Frame (us): min=1015 max=2052 avg=1090.0 sd=43.1 (n=1251)
I (2660) DECODE_BENCH: Task 0: Total: 1369 ms (setup: 0 ms, decode: 1368 ms), 30.0s audio, RTF: 0.046 (21.9x), decode RTF: 0.046 (21.9x), 48000 Hz, 2 ch, 64 kbps, core 0
I (2680) DECODE_BENCH: Task 0: Decoder footprint: 27660 bytes (internal: 0, PSRAM: 27660) (decoder state + PCM buffer)

...

I (11410) DECODE_BENCH: --- Summary (MP3 64kbps (48kHz stereo)) ---
I (11420) DECODE_BENCH:   1 task:     1374 ms
I (11420) DECODE_BENCH:   2 tasks:    1475 ms
I (11430) DECODE_BENCH:   3 tasks:    3072 ms
I (11430) DECODE_BENCH:   4 tasks:    3958 ms

...

I (38900) DECODE_BENCH: All decodes successful: YES
I (38910) DECODE_BENCH: Free heap: 17106560 bytes
I (38910) DECODE_BENCH: Min free heap ever:     16973104 bytes
I (38920) DECODE_BENCH: Min free internal ever: 309112 bytes
I (38920) DECODE_BENCH: Min free PSRAM ever:    16663992 bytes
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

The benchmark shows how performance scales with concurrent tasks. Each stream decodes on a single thread; concurrency comes from running independent decoder instances, one per task. The numbers below were measured on each board. All are for 0.7.0. Wall-clock is from the per-clip summary; per-task RTF is the slowest task in that run.

#### ESP32-S3 (240 MHz, octal PSRAM)

**MP3 64kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.4s | 0.046 (21.9x) | Single task on one core |
| 2 | 1.5s | 0.049 (20.4x) | One task per core |
| 3 | 3.1s | ~0.102 (9.8x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 4.0s | ~0.131 (7.6x) | Two tasks per core |

**MP3 128kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.7s | 0.056 (17.8x) | Single task on one core |
| 2 | 1.9s | 0.062 (16.3x) | One task per core |
| 3 | 3.8s | ~0.128 (7.8x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 4.9s | ~0.161 (6.2x) | Two tasks per core |

**MP3 320kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 2.0s | 0.067 (15.0x) | Single task on one core |
| 2 | 2.2s | 0.074 (13.5x) | One task per core |
| 3 | 4.7s | ~0.155 (6.4x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 5.8s | ~0.191 (5.2x) | Two tasks per core |

With 2 tasks (one per core), combined throughput nearly doubles while wall-clock time only grows ~7-11%. The 3- and 4-task cases are slower per task because tasks share a core: the contention shows up as large standard deviations and high max frame times. Higher bitrates cost more per frame, with 320kbps running roughly 45% slower per frame than 64kbps.

#### ESP32-P4 (360 MHz, hex PSRAM)

**MP3 64kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.0s | 0.034 (29.0x) | Single task on one core |
| 2 | 1.0s | 0.035 (28.7x) | One task per core, ~57x combined |
| 3 | 2.1s | ~0.069 (14.4x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 2.1s | ~0.070 (14.2x) | Two tasks per core |

**MP3 128kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.3s | 0.042 (23.6x) | Single task on one core |
| 2 | 1.3s | 0.043 (23.4x) | One task per core, ~47x combined |
| 3 | 2.6s | ~0.086 (11.7x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 2.8s | ~0.092 (10.8x) | Two tasks per core |

**MP3 320kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 1.5s | 0.052 (19.4x) | Single task on one core |
| 2 | 1.6s | 0.052 (19.2x) | One task per core, ~38x combined |
| 3 | 3.1s | ~0.105 (9.5x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 3.7s | ~0.124 (8.1x) | Two tasks per core |

The P4 decodes about 1.3x faster per stream than the S3 and scales nearly linearly to two tasks (one per core), where the second stream barely moves wall-clock time, before bus contention shows up at three and four.

#### ESP32 (240 MHz, quad PSRAM)

Measured on an ESP32 (rev v1.0) with flash at 80 MHz in DIO mode and PSRAM at 80 MHz, as `sdkconfig.defaults.esp32` sets.

The tables give the median of four builds of 0.7.0 that differ only in [where the decoder is in flash](#code-placement-on-the-original-esp32), 4 KB apart, with the range in parentheses.

This chip is older than revision 3, so the build needs ESP-IDF's PSRAM cache workaround, which is on by default. With it, the Xtensa polyphase window (`pvmp3_polyphase_filter_window_xtensa.S`) fences each of its stores, and GCC those of the C++ code. A build for revision 3 and later only (`CONFIG_ESP32_REV_MIN_3=y`) turns the workaround off and needs no fences.

ESP-IDF requires 80 MHz flash before it allows 80 MHz PSRAM (at 40 MHz flash, `CONFIG_SPIRAM_SPEED_80M` silently falls back to 40 MHz). Before using these clocks in an application, note that some ESP32-WROVER-B and -E batches run flash at 80 MHz but PSRAM only at 40 MHz, and fail at boot with "PSRAM chip not found or not supported". Set `CONFIG_SPIRAM_SPEED_40M=y` on those boards.

**MP3 64kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 4.0s (3.6s to 4.6s) | 0.134 (7.4x) | Single task on one core |
| 2 | 9.0s (8.7s to 9.6s) | ~0.300 (3.3x) | One task per core |
| 3 | 14.5s (14.3s to 15.3s) | ~0.484 (2.1x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 20.3s (20.2s to 21.7s) | ~0.677 (1.5x) | Two tasks per core |

**MP3 128kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 4.8s (4.4s to 5.3s) | 0.159 (6.3x) | Single task on one core |
| 2 | 10.5s (10.3s to 11.1s) | ~0.351 (2.8x) | One task per core |
| 3 | 16.6s (16.4s to 17.2s) | ~0.552 (1.8x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 23.4s (22.7s to 24.1s) | ~0.779 (1.3x) | Two tasks per core |

**MP3 320kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 5.6s (5.2s to 6.0s) | 0.185 (5.4x) | Single task on one core |
| 2 | 11.8s (11.7s to 12.2s) | ~0.393 (2.5x) | One task per core |
| 3 | 18.6s (18.5s to 18.8s) | ~0.621 (1.6x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 25.7s (25.5s to 26.1s) | ~0.858 (1.2x) | Two tasks per core |

A single MP3 stream decodes 5.4x to 7.4x faster than real-time on the ESP32 with PSRAM, depending on bitrate: its PSRAM is quad rather than octal, and one small cache per core serves both code from flash and data in PSRAM. Per-task time grows about 2.1x to 2.2x with two concurrent streams under PSRAM bus contention. Four streams still decode in real time at all three bitrates.

##### Core 0 and core 1

The single task in the tables above runs on core 0. The same task pinned to core 1 takes 49% to 52% less time:

| Clip | Core 0 | Core 1 |
| ---- | ------ | ------ |
| 64kbps | 4.0s (3.6s to 4.6s), 0.134 (7.4x) | 1.9s (1.8s to 2.1s), 0.064 (15.7x) |
| 128kbps | 4.8s (4.4s to 5.3s), 0.159 (6.3x) | 2.4s (2.3s to 2.6s), 0.080 (12.5x) |
| 320kbps | 5.6s (5.2s to 6.0s), 0.185 (5.4x) | 2.9s (2.7s to 3.0s), 0.095 (10.5x) |

ESP-IDF maps the first 2 MB of PSRAM through core 0's cache whichever core reads it, so on core 1 the decoder's data and its code no longer compete for one cache. The gain depends on two things that hold in this benchmark: the decoder's memory is in those first 2 MB, and core 0 is idle, leaving its cache to the decoder. An application whose core 0 is mostly idle can gain from decoding on core 1. To repeat the core 1 runs, pin the task to core 1 in `main/decode_benchmark.cpp` and build with `DECODE_BENCH_MAX_CONCURRENT_TASKS=1`.

#### ESP32 without PSRAM (240 MHz, 40 MHz DIO flash)

The same ESP32 (rev v1.0) with PSRAM disabled and flash at 40 MHz in DIO mode, a common setup for plain ESP32 modules. Decoder state and the PCM buffer are in internal RAM (27,660 bytes per stream). As above, the tables give the median and range of four builds. To build it, add these settings in a file of their own and list it after the example's defaults:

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
| 1 | 1.9s (1.7s to 2.0s) | 0.062 (16.1x) | Single task on one core |
| 2 | 1.9s (1.7s to 2.1s) | 0.065 (15.4x) | One task per core, ~31x combined |
| 3 | 3.8s (3.4s to 4.0s) | ~0.125 (8.0x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 3.8s (3.4s to 4.2s) | ~0.127 (7.9x) | Two tasks per core |

**MP3 128kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 2.3s (2.1s to 2.4s) | 0.077 (13.0x) | Single task on one core |
| 2 | 2.4s (2.2s to 2.5s) | 0.081 (12.4x) | One task per core, ~25x combined |
| 3 | 4.6s (4.2s to 4.8s) | ~0.155 (6.5x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 4.7s (4.2s to 4.9s) | ~0.157 (6.4x) | Two tasks per core |

**MP3 320kbps (48kHz stereo)**:

| Tasks | Wall-clock | Per-task RTF | Notes |
| ----- | ---------- | ------------ | ----- |
| 1 | 2.8s (2.7s to 2.9s) | 0.092 (10.8x) | Single task on one core |
| 2 | 2.9s (2.8s to 3.1s) | 0.097 (10.3x) | One task per core, ~21x combined |
| 3 | 5.5s (5.4s to 5.7s) | ~0.183 (5.5x) | Core 0 has 2 tasks, core 1 has 1 |
| 4 | 5.6s (5.4s to 5.8s) | ~0.186 (5.4x) | Two tasks per core |

With nothing in PSRAM the ESP32 decodes 2.0x to 2.2x faster than with it, and two streams (one per core) take only 4-5% more wall-clock time than one, since there is no shared PSRAM bus.

### Code placement on the original ESP32

On the original ESP32, one small cache per core holds code and read-only data from flash, and data from PSRAM. The decoder's busiest code and its ~12 KB of lookup tables (Huffman tables, the dequantizer's power table, the synthesis window) share that cache with the rest of the firmware, so where the linker happens to put them changes the decode time by itself. A change elsewhere in the application, such as another component, another ESP-IDF version or a different log level, moves the decoder in flash and can make it noticeably faster or slower with no change to its code.

In a test app on the ESP32 above (no PSRAM, 40 MHz DIO flash), shifting the unchanged decoder by 0 to 2 KB in flash changed the decode time by up to 7% for a 128 kbps stereo file and up to 31% for a 64 kbps 22.05 kHz mono file. With the whole library in IRAM, out of the cache's way, the variation was gone. Even the slowest layout used under 5% of one core for the mono file, so this matters for throughput comparisons, not for keeping up with playback.

With the decoder in PSRAM the effect is larger, and where its memory lands matters too. On the same ESP32 (80 MHz flash and PSRAM, core 0), the start of each stereo clip was decoded with the code shifted in 8 steps of 2 KB and the decoder's memory in 8 steps of 2 KB. The median over the memory positions varied with the code position by 24% at 64 kbps, 19% at 128 kbps and 13% at 320 kbps. Single combinations took up to twice as long as the fastest. Four builds of the whole benchmark, 4 KB apart, differed by up to 29% for a single stereo task with PSRAM and 17% without.

Averaged over all 64 combinations, 0.7.0 is about 5% slower than 0.6.2 (2% to 4% by the median).

Two consequences when comparing builds on the original ESP32:

- Reflashing the same image repeats its timing to within 0.1%, so one build per version cannot tell a decoder change from a layout change. Differences of several percent between two firmware images (up to about 17% for stereo without PSRAM, 29% with it, and more for low-rate mono streams) can be layout alone.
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
