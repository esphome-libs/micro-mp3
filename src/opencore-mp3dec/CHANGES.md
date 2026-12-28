# Changes from Upstream OpenCore MP3 Decoder

Source: OpenCore project, `refs/heads/main`, `codecs_v2/audio/mp3/dec`
(<https://android.googlesource.com/platform/external/opencore/+/refs/heads/main/codecs_v2/audio/mp3/dec/>).
The original source is not vendored in this repo; to review this fork's changes,
diff against the upstream tree linked above.

## Modified Files

### Resumable synthesis: `pvmp3_framedecoder.cpp` / `.h`, `pvmp3_poly_phase_synthesis.cpp` / `.h`, `s_tmp3dec_file.h`, `pvmp3decoder_api.h`

Upstream's `pvmp3_framedecoder()` wrote a whole MP3 frame of PCM in one call,
so the output buffer had to hold the frame (4608 bytes for MPEG-1 stereo). The
fork lets the caller take a frame in pieces of any size, down to one sample per
channel, without decoding anything twice. Synthesis runs in polyphase time
steps (32 samples per channel each):

1. `pvmp3_poly_phase_synthesis()` is split into
   `pvmp3_poly_phase_synthesis_start()` (the equalizer, which copies the granule
   from `work_buf_int32` into `circ_buffer`), `pvmp3_poly_phase_synthesis_steps()`
   (time steps `[first, last)`, each a DCT-32 and a window) and
   `pvmp3_poly_phase_synthesis_finish()` (the 480-value history copy).
   Each step's DCT runs in place on its own 32 entries of `circ_buffer`, and the
   window reads only that step and older ones, so output can stop after any
   step and resume at the next with nothing saved but the step index. The
   steps function runs one step per iteration (upstream ran two). Its cursor
   runs one 32-entry block above the step it synthesizes, so an 18-step
   granule's loop ends at `&circ_buffer[0]`;
   upstream's cursor ended at `&circ_buffer[-32]`, a pointer before the array
   (undefined behavior even though it was never dereferenced).
2. `pvmp3_framedecoder()` decodes the frame up to the synthesis filterbank and
   writes no PCM. In each granule, every channel runs reorder, alias reduction
   and the IMDCT; granule 0 also runs its equalizer. Granule 1 (MPEG-1 only) is
   decoded in the same call and waits in `work_buf_int32`, which granule 0's
   equalizer has freed, because its own equalizer overwrites the part of
   `circ_buffer` that granule 0's steps still read. All bitstream reading,
   `inputBufferUsedLength`, CRC and ancillary-data handling therefore stay in
   the call that consumes the frame, and nothing refers to the caller's input
   afterwards (main data is already copied into `mainDataBuffer`). The frame
   is then pending: `synthGranulesLeft`, `synthStep` and `synthEqualizer` in
   `tmp3dec_file` record where its output resumes and the equalizer granule 1
   uses. `pvmp3_resetDecoder()` clears them.
3. The new `pvmp3_synthesize(pMem, pOutBuffer, maxSteps)` writes up to
   `maxSteps` pending time steps, for every channel, and returns how many it
   wrote. At the end of granule 0 it keeps the history and runs granule 1's
   equalizer.
4. The output size check in `pvmp3_framedecoder()` requires room for one
   sample per channel instead of the whole frame; `outputFrameSize` still
   returns the frame's PCM size, now pending. `pOutputBuffer` is removed from
   `tPVMP3DecoderExternal`, since `pvmp3_synthesize()` takes the output
   pointer.
5. A caller with room for less than a whole time step synthesizes the step
   into `pvmp3_stepBuffer()` and copies it out in pieces. That buffer
   (`stepBuffer`, one step for both channels, 128 bytes) shares a union with
   `Scratch_mem` in `tmp3dec_file`, so it costs no memory: `Scratch_mem` holds
   data only inside one `pvmp3_framedecoder()` call, and a frame's output is
   always written out before the next frame is decoded.

One difference from upstream is on the last error path in
`pvmp3_framedecoder()` (`inputBufferUsedLength > inputBufferCurrentLength`,
checked after the DSP has run). Upstream had already synthesized the frame,
advancing the filterbank history, before discarding its PCM; the fork leaves
nothing pending there, so the history is not advanced. The path is
unreachable with the wrapper (the ancillary-data skip, which now covers
free-format frames too, keeps `usedBits` within the predicted frame size, which
never exceeds the buffer), and it is memory-safe either way.

The arithmetic is unchanged, only reordered: the per-channel work no longer
interleaves with the other channel's synthesis. A frame written in one piece is
bit-identical to upstream's order, with every equalizer preset, and so is one
written in pieces.

The new order also makes the original ESP32 faster. Its cache is small and
shared by code fetched from flash and data in PSRAM. Upstream alternated the
IMDCT and the synthesis filterbank for each granule and channel (eight
alternating phases per MPEG-1 stereo frame), so each phase evicted the other's
code and data. Now the IMDCT runs for every granule and channel first, and
synthesis runs all its steps afterwards. Measured with cycle counters on an
ESP32 (rev v1.0, 64 kbps stereo), synthesis takes 20% less time per frame and
the IMDCT 28% less; the DSP code itself is unchanged. The ESP32-S3 (separate
instruction and data caches, 32 KB and 64 KB as the decode benchmark
configures them) and the ESP32-P4 (separate L1 caches backed by a 128 KB L2)
show no such gain.

### Free format: `pvmp3decoder_api.h`, `pvmp3_dec_defs.h`, `pvmp3_decode_header.cpp` / `.h`, `pvmp3_framedecoder.cpp`, `pvmp3_get_main_data_size.cpp`, `pvmp3_layer12.cpp` / `.h`

Upstream rejects free format (bitrate index 0) in `pvmp3_decode_header()` with
`UNSUPPORTED_FREE_BITRATE`: the header gives no bitrate, so no frame length.
A build with `MICRO_MP3_FREE_FORMAT` (off by default) decodes it when the
caller supplies the length, which the wrapper measures from the header after
the frame. Without it, `IS_FREE_FORMAT()` in `pvmp3_dec_defs.h` is always false,
`pvmp3_decode_header()` rejects free format as upstream does, and the rest of
this section's code folds away:

- `tPVMP3DecoderExternal` has a new input, `freeFormatFrameLength`: the
  length in bytes, padding included, of a free-format frame at the start of
  the input. It is ignored for any other bitrate index. `mp3Header` has a new
  field, `free_frame_length`, which `pvmp3_decode_header()` zeroes and
  `pvmp3_framedecoder()` sets from it. A length above
  `BUFSIZE - 512` for Layer III (whose main data and the 511-byte bit
  reservoir share the `BUFSIZE` main-data ring), or above `BUFSIZE - 4` for
  Layers I and II (unpacked into the same buffer, and read up to one word past
  the frame), is rejected like a missing one: upstream never saw a length
  above the bitrate table's, and an unbounded one would overrun the ring in
  `fillMainDataBuf()`.
- `pvmp3_decode_header()` no longer rejects bitrate index 0 (index 15 and the
  reserved sample rate still are). `pvmp3_framedecoder()` rejects a
  free-format frame with `UNSUPPORTED_FREE_BITRATE` right after the header
  when `freeFormatFrameLength` is 0, so a caller that does not set it sees
  upstream's behavior.
- `pvmp3_get_main_data_size()` takes a free-format frame's length from
  `free_frame_length` in place of the bitrate table. The rest is unchanged:
  `predicted_frame_size` is the frame's length, and the side information,
  header and CRC come off it for the main data.
- `pvmp3_framedecoder()` skips a free-format frame's ancillary data too.
  Upstream skipped it only for other frames (`if (info->bitrate_index > 0)`,
  "if not free-format"), as it had no frame length to skip to. (For the
  wrapper's callers this changes nothing: `fillMainDataBuf()` has already moved
  to the end of the frame.)
- The reported bitrate (`bitRate`) of a free-format frame comes from its
  length without the padding slot, rounded to the nearest kbps, by the new
  `pvmp3_free_format_bitrate()` in `pvmp3_decode_header.cpp`.
- Layers I and II: `pvmp3_layer12_frame_length()` returns `free_frame_length`
  for a free-format frame. The Layer II bit allocation table (ISO/IEC 11172-3
  Table B.2), which otherwise follows the bitrate per channel, is always the
  high-rate one in MPEG-1 free format: B.2a at 48 kHz, B.2b at 44.1 and 32 kHz.
  TwoLAME writes it so, and libmad and minimp3 read it so. The free-format
  Layer II conformance vector decodes at 105.6 dB (its CRCs are stale, so it is
  checked with the CRC off; see `tests/conformance/`), but its bitrate selects
  the same table either way.

`BUFSIZE` is 4096 in such a build (see `pvmp3_dec_defs.h` below): the wrapper
measures Layer III frames of up to 2882 bytes, enough for 640 kbps at 32 kHz. The bitrate
calculation's product still fits 32 bits at that length.

### `pvmp3_framedecoder.cpp`

A side-info bounds guard in `pvmp3_framedecoder()`, a fix in the muted-frame
recovery path, two fixes in `fillMainDataBuf()`, and a full state clear in
`pvmp3_InitDecoder()`:

1. Before `pvmp3_get_side_info()` runs, the frame is rejected (with
   `NO_ENOUGH_MAIN_DATA_ERROR`) unless the input buffer can hold the 4-byte
   header, the optional 2-byte CRC, and the full side information. The downstream
   completeness check (`predicted_frame_size` vs `inputBufferCurrentLength`)
   runs only *after* the side info is parsed, so it cannot guard that read.
   `getNbits()` also prefetches 4 bytes whatever it needs, up to 3 bytes past
   the side information. A valid frame can leave less than that after it: with
   a CRC, an 8 kbps MPEG2 stereo frame at 24 kHz is 24 bytes, `4 + 2 + 17 = 23`
   of them header, CRC and side information. On the zero-copy direct path the
   buffer is bounded to exactly the frame, so the side information of frames
   that short is read from a copy on the stack with zeros after it. Found by
   libFuzzer + ASan.
2. In `fillMainDataBuf()`, the input-side read is clamped to
   `inputBufferCurrentLength - offset`. Upstream bounds-checks only against
   `BUFSIZE` (8192; 2048 in this fork, see below), which assumes the caller
   supplies a `BUFSIZE`-byte circular buffer. The wrapper instead passes a
   caller-owned slice or the internal buffer, so `BUFSIZE`
   overcommits and malformed side-info can drive `offset + temp` past the
   allocation. Out-of-range data now produces a downstream parse error,
   reported as `MP3_DECODE_ERROR`. With that clamp in place, and the wrapper
   never setting `inputBufferCurrentLength` above `MP3_INPUT_BUFFER_SIZE` (or a
   single Layer III frame), `offset + temp < BUFSIZE` always holds, so upstream's
   branch that treated the *input* buffer as circular (wrapping reads at
   `BUFSIZE`) was dead and wrong for a flat slice; it is removed, leaving the
   single linear read.
3. The wrap path in `fillMainDataBuf()` (taken when the main-data ring wraps at
   `BUFSIZE`) is two bulk `pv_memcpy` calls, one per side of the wrap. Upstream's
   unrolled two-at-a-time loop pre-read a byte before the loop and re-read one at
   the end of every iteration, reading one byte past `temp`; the split copy
   reads exactly `temp` bytes. The `pv_memcpy` rewrites in (2) and (3) leave the
   `fillDataBuf()` single-byte ring-write helper with no callers, so it is
   removed.
4. The muted-frame recovery path (taken on reservoir underflow,
   `bytes_to_discard < 0`, or a CRC mismatch with `crcEnabled`) also clears the
   IMDCT overlap-add history. Upstream cleared the working buffers and the
   polyphase circular-buffer history but left `overlap[]` holding the previous
   frame's tail, so a "muted" frame still emitted stale audio through its
   first granule and the next real frame overlap-added against wrong history;
   the two effects stacked into a transient louder than the surrounding
   signal. With the overlap cleared, the muted frame is exact silence and the
   next frame fades in from clean filterbank state. The ungated
   `l3-nonstandard-compl-sideinfo-*` conformance vectors improve with this
   change; the gated set is unaffected.
5. `pvmp3_InitDecoder()` zeroes the whole `tmp3dec_file` before setting it up,
   as AOSP's copy of this decoder does. Upstream cleared only `num_channels`,
   `mainDataStream.offset` and `mainDataBuffer` itself, then relied on
   `pvmp3_resetDecoder()` for the per-channel history, leaving the rest of the
   state as the allocation left it (the wrapper allocates it with plain
   `malloc`). No read of an uninitialized field is known; AddressSanitizer
   cannot see one, which is why this is a blanket clear rather than a targeted
   fix. It runs once per stream (on the first `decode()` and on `reset()`),
   not per frame, and decoded output is unchanged.

### `pvmp3_dec_defs.h`

`BUFSIZE` is reduced from 8192 to 2048, and its comment is rewritten. `BUFSIZE`
is the size of the bit-reservoir ring buffer (`mainDataBuffer[BUFSIZE]`), which
holds one frame's main data plus up to 511 bytes back-referenced via
`main_data_begin`. The live window is therefore at most `1441 + 511 = 1952`
bytes, so the ring only needs the next power of two above that. Upstream's 8192
was 4x larger than required (its comment also misdescribed it as the size of the
biggest MP3 frame, which is wrong: the largest compressed frame is 1441 bytes
and 4608 is the decoded PCM output size). 2048 is the smallest power of two that
covers 1952 with ~96 bytes of slack, saving 6 KB per decoder instance. It also
clears the second `BUFSIZE` floor: pvmp3 reuses `BUFSIZE` as the wrap modulus
for input-buffer reads, so it must stay strictly greater than
`MP3_INPUT_BUFFER_SIZE` (1792 since Layer II support; 1536 before), with room
for the bit reader's 3-byte prefetch, for that mask to remain a no-op (the case
the bound check in `fillMainDataBuf()` handles; `mp3_decoder.cpp` asserts
`MP3_INPUT_BUFFER_SIZE + 4 <= BUFSIZE`). 2048 satisfies both constraints and
is the floor. The smaller ring only makes `mainDataStream.offset` wrap more
often, splitting `fillMainDataBuf()`'s single `pv_memcpy` into two at the wrap;
decoded output is unchanged. With `MICRO_MP3_FREE_FORMAT` it is 4096: a
free-format frame of 2882 bytes plus the 511 makes the window 3393 bytes, and
`MP3_INPUT_BUFFER_SIZE` is 2920.

### `pvmp3_decode_header.cpp`

Two changes, besides free format (see that entry):

1. Rejects `bitrate_index == 15` (reserved/invalid per the MP3 spec), in the
   guard upstream used to reject free format (`bitrate_index == 0`), which the
   fork now decodes. The `mp3_bitrate` table is `int16[3][15]`, so index 15 is
   an out-of-bounds read; upstream accepted the reserved index and the read
   surfaced in `pvmp3_get_main_data_size()`.
2. The "header complete" floor is lowered from `SYNC_WORD_LNGTH + 21` (32 bytes)
   to 5. The 32-byte floor rejected every valid frame shorter than 32 bytes; the
   smallest Layer III frame is 24 bytes (8 kbps MPEG2 at 24 kHz; 22.05 kHz gives
   26), so low-bitrate mono streams such as speech and TTS had all frames skipped
   and decoded to silence. Five is the minimum the header parse can read (its
   `getNbits(21)` prefetch touches byte 4) and stays below the smallest valid
   frame. The wrapper only calls the decoder with a complete frame buffered, and
   `pvmp3_framedecoder()` then guards the reads this floor no longer covers: a
   side-info bounds check (see that file's entry) before `pvmp3_get_side_info()`,
   and the `predicted_frame_size` vs `inputBufferCurrentLength` check before any
   main-data read.

### `pvmp3_huffman_parsing.cpp`, `pvmp3_tables.cpp`: Huffman decoding

The Huffman stage is rewritten. The decoded values and the bits consumed are the
same for any input, valid or not.

1. The tables (`huffTable_*`) are multi-level lookup tables in one common
   format, described in `pvmp3_tables.cpp`. Upstream's tables held only the
   leaves, and one function per table (`pvmp3_decode_huff_cw.cpp`, removed)
   turned the bits into an index with a cascade of compares, called through a
   pointer for every codeword. The new tables were generated by running every
   bit pattern through upstream's functions, so patterns that are not codewords
   decode as they did. Together they are slightly smaller than before.
2. The reader keeps two 32-bit words of the main-data ring and a bit position
   in local variables. One 32-bit window serves a codeword and its signs, or the
   linbits and signs of a pair. Upstream loaded two to four bytes and updated
   `usedBits` in memory for every codeword and every sign. On Xtensa the byte
   swap and the two-word shift are a few inline instructions that GCC does not
   emit by itself; every other target uses the equivalent C beside them.
3. In the big-values loop one test catches every rare case (a codeword longer
   than the first level, a value with linbits). The rest is straight-line code.
4. The table parameters are a constant array instead of `ht[]` in
   `tmp3dec_file`, which `pvmp3_InitDecoder()` filled in.

`mainDataBuffer` has to be 4-byte aligned for the word reads; a static assertion
checks it.

Two fixes to upstream's code carry over:

1. The scale-factor band-index lookups in the long-block branch are clamped to
   the 23-entry `mp3_sfBandIndex[].l[]` table. `region0_count` (4 bits) and
   `region1_count` (3 bits) can combine to index up to 24, past the table end.
2. A count1 quad is decoded only when its four lines fit in `is[576]`. Upstream's
   last decode only required `i < 576`, allowing `i == 574` to write
   `is[576..577]` one `int32` past `work_buf_int32[576]` into the adjacent
   `circ_buffer`.

### `pvmp3_dequantize_sample.cpp`

The function is restructured into runs of lines that share a gain: a scalefactor
band, or one window of a short band. Upstream worked out the band, the window and
the gain again for every line of a short block, and had four copies of the loop
for long ones.

A run takes the quantized values below 16, nearly all of them, from a table of
`x^(4/3) * 2^(k/4)` (`pow_4_3_small`) with one rounded shift. Upstream computed
every value as `x * cbrt(x) * 2^(k/4)` with three 64-bit products and held the
result in Q12 in between, which left small values about 13 significant bits. The
table holds them in Q25, so this is also more accurate: the worst conformance
vector, a full-scale noise signal whose lines are nearly all non-zero, gains
about 5 dB. Values up to 512 use the cube-root table with two Q32 products, and
larger ones go through `power_1_third()` as before.

Three fixes to upstream's code carry over:

1. Scaling up saturates instead of wrapping (`sat_shift_left()`). `global_gain`
   is an 8-bit side-info field with no reserved values, so a raw value near 255
   with zero scalefactors is a legal encoding and yields a left shift of over 20
   bits. Upstream's plain shift then overflowed for nearly any non-zero value and
   fed wrapped values into the IMDCT (a loud glitch instead of clipped-loud
   audio). Never triggered by sane encoder output.
2. The window index of a short band cannot leave 0..2: the windows are a loop.
   Upstream derived it from a fixed-point product that could exceed 2 on
   malformed input and read out of bounds.
3. The long region of a mixed block ends at `l[6]` or `l[8]` rather than at a
   hardcoded 36 lines. They differ for MPEG-2.5 at 8 kHz, where it is 72.

As in upstream, the first band of a mixed block gets no scalefactor.

### `pvmp3_reorder.cpp`

Two fixes:

1. The short-block reorder start uses `mp3_sfBandIndex[sfreq].s[3] * 3` instead
   of the hardcoded 36 (the short-region start). For MPEG-2.5 at 8 kHz the short
   region starts at 72, so the reorder de-interleaved from the middle of the
   long region. The expression is 36 for every other configuration.
2. A guard returns early when a mixed block decoded no short-region coefficients
   (`used_freq_lines <= src_line`). Without it the loop reads the stale tail of
   `work_buf_int32[]` and propagates previous-frame values into the IMDCT.
   Reachable only on streams that flag a mixed block with an empty short region.

### `pvmp3_mpeg2_stereo_proc.cpp`

The MPEG-2/2.5 intensity-bound selection uses `sb < mp3_sfBandIndex[sfreq].l[6]`
instead of the hardcoded `sb < 36`. Both branches already use `l[6]` for the
long region, so only the selection was wrong; for MPEG-2.5 at 8 kHz an intensity
boundary in lines 36..71 took the wrong branch. The expression is 36 for every
other LSF configuration. The MPEG-1 path lives in `pvmp3_stereo_proc.cpp` and is
unaffected (its hardcoded 36 is correct for MPEG-1's two-subband mixed blocks).

In a mixed block with only short band 12 in intensity mode, the test for that case
compares `sfbTemp` with 12, as the branch for pure short blocks does. Upstream
compared it with `sfb`, which the search loop before it leaves at 2 or less, so
band 12's position was not set and what was left in the scratch buffer decided how
the band was processed.

### `pvmp3_equalizer.cpp`

The non-flat (preset) branch of `pvmp3_equalizer()` advances `band += 2` instead
of `band += 3`. Each outer iteration processes two consecutive bands, so the
stride must be 2, as in the flat branch. With stride 3, bands 2, 5, 8, 11, 14,
and 17 were never written and kept stale prior-frame data, producing glitchy
output on every non-flat preset reachable through `set_equalizer()`. In bounds;
the symptom was audibly wrong output.

The flat branch copies six time slots per pass, written so that one base register
reaches all six destinations on Xtensa.

### `pvmp3_imdct_synth.cpp` / `.h`, `s_tmp3dec_chan.h`: silent subbands

Subbands above the last one with input output their overlap and leave none
behind. Upstream copied and cleared the overlap of every such band up to 32.
`overlap_bands` in `tmp3dec_chan` now records how many bands can hold a non-zero
overlap, and the work stops there: above it the overlap is already zero, and so
is the output, since `pvmp3_dequantize_sample()` clears the lines it does not
write. Everything that clears `overlap` resets the count.

The window tables hold the four coefficients that `pvmp3_mdct_18()` applies to one
sum next to each other, with the signs it needs. Upstream had them in time order,
with the first six doubled and some of the signs folded in.

### `pvmp3_mdct_18.cpp`

Rewritten with the same algorithm. Every product is now one Q32 product. Upstream
needed Q27 and Q28 (64-bit) products for the factors above 1; such a factor is
split into an integer, applied with shifts and adds, and a fraction below 0.5,
which needs no more headroom than its own result. So are the factors between 0.5
and 1 that upstream applied at full width; the others multiply the doubled input,
as upstream did. The headroom is upstream's; the integer part is added in uint32,
because it can wrap when the product itself fits. The transform works in a local
buffer and uses each sum where it is computed; upstream reordered the terms in
place and stored the unwindowed overlap before loading it back.

### `pvmp3_dct_6.cpp`

Uses the Q32 helper instead of the Q30 one. A factor above 0.5 in magnitude is
split into 1 or -1 plus a fraction, as in `pvmp3_mdct_18.cpp`, so the input is not
doubled and the headroom stays as it was. The Q32 helper truncates where the Q30
one rounds, so the lowest bits of a result can differ.

### `pvmp3_dct_16.cpp` / `.h`, `pvmp3_poly_phase_synthesis.cpp`

`pvmp3_split()` and `pvmp3_merge_in_place_N32()` moved to
`pvmp3_poly_phase_synthesis.cpp`, their only caller, and are inlined there.
`pvmp3_split()` is unrolled, and its factors above 1 are split as in
`pvmp3_mdct_18.cpp`.

### `pvmp3_seek_synch.cpp`

Two fixes in `pvmp3_header_sync()`, plus removal of a dead function (see Removed
Functions):

1. A 1-byte overread is fixed. The sync-scan loop ended on
   `usedBits < availableBits`, but its body calls `getUpTo9bits()`, which reads
   two bytes (`pBuffer[offset]` and `pBuffer[offset+1]`). The guard is now
   `usedBits + 16 <= availableBits`. The wrapper pre-validates sync at offset 0,
   so the scan is not currently reached; the fix hardens pvmp3 itself.
2. A byte-alignment typo is corrected. Upstream rounded with
   `usedBits = (usedBits + 7) & 8`, which keeps only bit 3 (yielding 0 or 8)
   rather than rounding up to a multiple of 8. Corrected to `& ~7u`. This is a
   logic error, not a memory-safety issue.

`pvmp3_header_sync()` stays; it is reached through `pvmp3_decode_header.cpp`. The
removed `pvmp3_frame_synch()` also carried a `bitrate_index == 15` guard, now
moot because that indexing site is gone; the equivalent check at the live parse
site remains in `pvmp3_decode_header.cpp`.

### `pvmp3_normalize.cpp`

`pvmp3_normalize()` returns `__builtin_clz(x) - 1`, replacing the manual
if/else-and-switch leading-zero count. The intrinsic is equivalent and compiles
to a native `CLZ` instruction on ARM and Xtensa.

### `pvmp3_mpeg2_get_scale_data.cpp`

`new_slen[4]` is zero-initialized at declaration. Both scalefac-compress decode
branches use an `if`/`else-if` chain with no final `else`, so GCC's
`-Wmaybe-uninitialized` flags the later `if (new_slen[i])` read and fails the
xtensa-esp32s3 build under `-Werror`. The unset paths are unreachable here
(`scalefac_compress` is a 9-bit field on the LSF path, so one arm always runs),
and a zero entry routes to the same else branch that writes zeros.

### `s_tmp3dec_file.h`, `pvmp3_reorder.cpp`, `pvmp3_reorder.h`

`Scratch_mem` is enlarged from `int32[168]` to `int32[198]` to fix an
out-of-bounds write in `pvmp3_reorder()`. The reorder loop copies a short
block's three windows into `Scratch_mem[0 .. 3*sfb_lines-1]`. Size 168 covers
only the 44.1 kHz table (widest short band `192-136 = 56`, times 3 = 168). For
MPEG-1 48 kHz the widest short band is `192-126 = 66`, so the loop writes
`Scratch_mem[0..197]`, 30 `int32` past the buffer into the next channel's
`overlap[]` history, and the trailing `pv_memcpy` over-reads by the same amount.
Triggered by any MPEG-1 48 kHz short-block granule with `used_freq_lines > 378`,
which is common. 198 is the largest size any of the nine sample-rate tables
needs.

### `pv_mp3dec_fxd_op.h`

The fixed-point multiply and multiply-accumulate helpers round to nearest (add
half an LSB before the shift) instead of truncating. Truncation biases every
product low by up to 1 LSB. The bias accumulates on dense, full-spectrum content:
peak sample error reaches 5 LSB, and the worst measured vector (a stereo noise
signal) sits about 3.5 dB in PSNR below a reference. Rounding caps the peak at
1 LSB and recovers that loss.

The three Q32 helpers (`fxp_mul32_Q32`, `fxp_mac32_Q32`, `fxp_msb32_Q32`) stay
truncating on purpose. Their `(int64)a * b >> 32` form compiles to a single
Xtensa `mulsh`; a rounding term would force a full 64-bit multiply and roughly
double decode time. The other helpers already use a full 64-bit multiply, so
rounding them is near-free (about 2% at 128 kbps, 4% at 320 kbps). Q32 feeds the
synthesis filterbank, which dominates decode time and whose final output shift
already rounds, so leaving it truncating keeps the speed and still clears the ISO
limited-accuracy bound with wide margin. The polyphase window, where most of the
Q32 products are, cancels their average bias for free with its starting sums
(see `pvmp3_polyphase_filter_window.cpp` below).

### `pvmp3_dct_16.cpp`, `pvmp3_dct_9.cpp`, `pvmp3_mdct_18.cpp`, `pvmp3_polyphase_filter_window.cpp` / `.h`, `pvmp3_normalize.h`: platform code

Changed by stripping the `#if defined(PV_ARM_*)` inline-assembly guards,
leaving the C path each file already compiled. See "Platform-specific back-ends
and build files" under Removed Files for the rationale. The two transforms with
other changes have their own entries above. The window file has two further
changes: the truncation compensation below and the Xtensa dispatch
(see `pvmp3_polyphase_filter_window_xtensa.S`).

### `pvmp3_polyphase_filter_window.cpp`: truncation compensation

Each window output is a sum of `fxp_mac32_Q32` and `fxp_msb32_Q32` terms
started at `0x20`, the rounding half of the final `>> 6`. The Q32 helpers
truncate: `fxp_mac32_Q32` adds `floor(a*b)`, which averages half a unit low, and
`fxp_msb32_Q32` subtracts it, adding a ceiling that averages half a unit high.
Per output, each sum of the j loop takes 12 floors and 4 ceilings (-4 units of
the 64 that make an output LSB), the j = 0 `sum1` 16 floors, one of whose
coefficients is zero so the product is exact (-7.5), and the j = 0 `sum2`
8 floors (-4). The sums now start at `0x24`, `0x28` and `0x24`, adding those
back (`0x28` overshoots the -7.5 by half a unit, on output sample 0 only). The instructions are unchanged; only the constants differ (on RISC-V the
j = 0 setup loads two constants instead of copying one, 2 bytes more code).

Upstream's starting value left the whole decoder's output 1/16 LSB low on
average. That is far too small to hear, but against the ISO references, which
are also rounded to 16 bits, it moved enough samples across a rounding step to
cost 4.4 dB on the median vector (0.5 dB on full-scale noise, up to 8.2 dB):
with this change alone, Layer III conformance PSNR rose from 101.4-102.2 dB to
104.3-108.2 dB and every vector's peak error fell to 1 LSB (see
`tests/conformance/README.md` for current figures). Measured inside the
window against the exact 64-bit sums, the bias was the same on every signal
tried (music at three bitrates, full-scale and -40 dB noise, a sweep, a chord,
1 kHz at -60 and -90 dB, clicks, a fade, silence), and against ffmpeg's float
decoder the mean output error fell from -0.068 to about -0.003 LSB on all of
them. The conformance run now gates this mean error (`MAX_BIAS`, +/-0.02 LSB
over all gated vectors).

### `pvmp3_getbits.h`

The bit-buffer readers `getNbits`, `getUpTo9bits` and `getUpTo17bits` are defined
here as `static inline`, previously out-of-line in the now-removed
`pvmp3_getbits.cpp`. They are small leaf functions; inlining folds the shift
amounts from the constant `neededBits`. Decoded output is unchanged. `get1bit` is
gone: only the Huffman decoder used it, and that has its own reader now.
`window_peek()`, the 32-bit window that reader and the Layer I and II decoder
share, lives here too.

### `pvmp3_crc.cpp`

`calculate_crc()` XORs the data into a register at once and then divides bit by
bit in a local variable. Upstream compared each data bit with the CRC's top bit
and updated the CRC through the pointer. The result is the same.

### `pvmp3_audio_type_defs.h`, `mp3_mem_funcs.h`

Drop the dependency on PacketVideo's external OSCL library, which is not part of
the decoder directory. `pvmp3_audio_type_defs.h` defines the fixed-width type
aliases (`int8`..`uint64`, via `<stdint.h>`) and `OSCL_UNUSED_ARG` directly,
replacing `#include "oscl_base.h"`. `mp3_mem_funcs.h` expands its `pv_mem*`
macros to the C library `memset` / `memcpy` / `memmove` / `memcmp` (via
`<string.h>`), replacing the `oscl_mem*` aliases from `#include "oscl_mem.h"`.

## Added Files

### `pvmp3_layer12.cpp` / `.h`: Layer I and II decoding

Upstream decodes Layer III only and rejects every other layer with
`UNSUPPORTED_LAYER`. The fork adds MPEG-1 and MPEG-2 (LSF) Layers I and II
(ISO/IEC 11172-3 and 13818-3), built only with `MICRO_MP3_LAYER12` (Kconfig
`CONFIG_MICRO_MP3_LAYER12`, off by default). Without it, `pvmp3_layer12.cpp`
compiles to nothing and `pvmp3_framedecoder()` rejects any layer but III right
after the header, as upstream did. MPEG 2.5 defines Layer III only, so its Layer I
and II headers stay unsupported, as does the reserved layer. Free format
(bitrate index 0) is handled as in Layer III (see the free format entry).

Neither layer has Huffman coding, a bit reservoir or an MDCT: decoding is bit
allocation, scalefactors and requantization, then the same polyphase synthesis
Layer III uses. The new code writes subband samples into `work_buf_int32` in
the layout the Layer III IMDCT leaves (`[sb * 18 + t]`), so the equalizer and
the resumable synthesis are shared:

- A Layer II frame (1152 samples per channel, MPEG-1 and LSF alike) is two
  18-step blocks, handled exactly like an MPEG-1 Layer III frame's two
  granules: the first block is equalized into `circ_buffer` during decode, the
  second waits in `work_buf_int32`.
- A Layer I frame (384 samples) is one block of 12 steps, which land in the step
  slots next to the history; the other six slots are neither written nor read.

A frame's bit allocation does not change within it, so one subband's codes lie
at a constant bit distance from one granule (Layer I: time step) to the next.
The samples are therefore decoded one subband and channel at a time, not in
bitstream order: everything that depends on the subband is set up once per
block, and the output runs along consecutive words. For this the frame is first
copied, as 32-bit words, into the Layer III bit reservoir (`frameWords` in
`tmp3dec_file`, a union with `mainDataBuffer`); see below for the main data in
it. Layer II has one loop for each way three codes can lie in the bitstream:
grouped in one codeword, or separate with all three or only two in one 32-bit
window.

Requantization: an n-level code k is the value `(2k - (n - 1)) / n`, times a
scalefactor `2^(1 - i/3)`. It is computed as `k * 2^-32 * mul + bias`, with the
code as a 32-bit fraction, so each sample is the high word of one 32 x 32-bit
product and an add. An ungrouped code is such a fraction where it lies, at the
top of a bit window; a grouped codeword is split with multiplications by a
32-bit reciprocal of n instead of divisions. `mul` and `bias` are formed once
per subband and scalefactor, from a Q31 mantissa of `2^(-(i % 3)/3)` and a Q32
reciprocal of n, in the filterbank's input format (1.0 = 2^24). The product is
truncated, half a unit low on average; `bias` is half a unit high to match. This
is a fixed-point approximation, within about 1/360 of a PCM LSB of exact; the ISO
vectors land at 105.1 dB PSNR or better with a 1 LSB peak error. Scalefactor
index 63, which the standard leaves undefined, extends the series (2^-20,
silence).

Codes outside a quantizer's n levels are illegal: an all-ones code, or a
grouped codeword above `n^3 - 1`, whose third code can reach 12 for the
9-level class. They are clamped to the top level, so every subband sample stays
below 2.0 in magnitude. Unclamped, a crafted stream reached 3.56 and overflowed
int32 in the synthesis DCT, whose worst intermediate has a gain of about 50.7
over its inputs (overflow from about 2.52 with the worst sign pattern).

The frame must be complete before anything after the header, CRC word included,
is read. Reading stays inside the buffer the frame is copied to, and the
fields' total length is compared with the frame's before any sample is decoded.
A frame whose fields need more bits than it holds (over-allocation), or a Layer
I frame with the forbidden allocation 15, is dropped: `SIDE_INFO_ERROR`
(reported as `MP3_DECODE_ERROR`), nothing output, and the filterbank history
cleared. When `crcEnabled` is set, a CRC mismatch (Layer I: header and bit
allocation; Layer II: header, bit allocation and scalefactor selection)
silences the frame and clears the history, as the Layer III path does.
Ancillary data, and any MPEG-2 multichannel extension in it, is skipped, so a
multichannel Layer II stream decodes as its backward-compatible stereo mix.

### `pvmp3_downmix.h`: output channel count

The caller can ask for mono or stereo output whatever the stream has
(`outputChannels` in `pvmp3decoder_api.h`; 0 keeps the stream's count). Upstream
has no such option.

- **Stereo to mono**, (left + right) / 2, is mixed in `pvmp3_framedecoder()`
  after the stereo processing and before the filterbanks. They are linear, so
  this equals mixing the PCM, with one channel to transform. Each value is
  halved before the sum, which cannot overflow then.
- A granule whose channels differ in block type needs both IMDCTs. Its lines are
  halved first, and the two outputs and overlaps are added up after them. The
  right channel goes through its IMDCT two subbands at a time, with a zero overlap
  in `Scratch_mem`, so it needs none of its own (`pvmp3_downmix_imdct()`).
- A decoder made for mono output is allocated without the right channel's overlap
  and synthesis history: `pvmp3_decoderMemRequirements()` takes the output channel
  count, and `perChan` is now the last member of `tmp3dec_file`, in a union with
  the shorter mono layout. `historyChannels` counts the channels with a history,
  and `pvmp3_channel_lines()` gives a channel's lines in either layout.
  `used_freq_lines` moved from `tmp3dec_chan` to a local.
- In mid/side stereo without intensity stereo, mono is the mid channel divided by
  sqrt(2). The side channel's Huffman data is skipped (`part2_3_length` bits),
  and `global_gain` less 2 gives the factor. This needs matching block types. The
  side channel's scalefactors are still read, as a later granule that needs that
  channel may take them over (scfsi).
- Layers I and II are mixed in the subband domain (`pvmp3_layer12.cpp`).
- **Mono to stereo** is a copy of the synthesized samples in
  `pvmp3_synthesize()`. When the stream turns from mono to stereo, the right
  channel takes over the left one's filterbank history, which is what it output.
  `monoHistory` and `monoOverlap` say whether the synthesis history and the
  Layer III overlap come from mono; only a frame that is output sets them.
- `tmp3dec_file` also has `synthChannels`, the channels run through the synthesis
  filterbank, and `outputChannels`, those written.

### Layer I and II support in existing files

`pvmp3_framedecoder.cpp`, `pvmp3_poly_phase_synthesis.cpp` / `.h`,
`pvmp3_equalizer.cpp` / `.h`, `s_tmp3dec_file.h`:

- `pvmp3_framedecoder()` rejects unsupported layers right after the header
  (layers 1-3 are decoded; MPEG 2.5: layer 3 only), so upstream's final
  `UNSUPPORTED_LAYER` branch is removed. For a Layer I or II frame it returns
  `UNSUPPORTED_FREE_BITRATE` (free format with no length given) or
  `NO_ENOUGH_MAIN_DATA_ERROR` (frame incomplete) before reading the CRC word,
  dispatches to
  `pvmp3_decode_layer1()` / `pvmp3_decode_layer2()`, and reports the layer's
  bitrate table. `outputFrameSize` is `blocks * 32 * blockSteps` per channel.
  The pending output is described by a new `synthBlockSteps` (18, or 12 for
  Layer I) alongside `synthGranulesLeft` (now counting blocks);
  `pvmp3_resetDecoder()` sets it to 18.
- Layer I and II frames leave the IMDCT overlap, the reservoir's position and
  the last 512 bytes written to it as they were; the last are held in
  `Scratch_mem` while the frame occupies the reservoir. A Layer III frame refers
  to at most 511 bytes of earlier main data, so in a stream that switches from
  Layer III to Layer I or II and back, the first Layer III frame continues from
  that state, as across any Layer III splice; memory safety does not depend on
  it.
- `pvmp3_equalizer()` and `pvmp3_poly_phase_synthesis_start()` take the block's
  step count and copy only that many steps.
- `pvmp3_synthesize()` uses `synthBlockSteps` in place of the constant
  `FILTERBANK_BANDS`.
- `pvmp3_poly_phase_synthesis_finish()` takes the block's step count and keeps
  the 480 values above its last step as history, copied from
  `&circ_buffer[576 - 32 * blockSteps]`. For 18 steps that is upstream's
  `&circ_buffer[0]`, so Layer III output is byte-identical. The copy uses only
  `memcpy`, as GCC compiled upstream's constant-address `memmove`: the 18-step
  copy does not overlap, and Layer I's 12-step copy, which does, runs as two
  non-overlapping copies, top part first. A variable-source `memmove` for every
  block cost 364 us per frame on the ESP32-S3, whose ROM `memmove` copies one
  byte at a time (about 20% of the decode at 128 kbps), and about 9% of the
  decode on the original ESP32; the ESP32-P4 was unaffected.

### `pvmp3_polyphase_filter_window_xtensa.S` / `.h`: Xtensa polyphase window

The polyphase synthesis window is the decoder's largest single cost. On Xtensa
cores with `MULSH`, `CLAMPS`, zero-overhead loops and the density option
(ESP32, ESP32-S3), a hand-scheduled assembly version of `pvmp3_polyphase_filter_window()` replaces
the C one; the header decides, and `pvmp3_polyphase_filter_window.cpp` compiles
its C body only when the assembly does not build (every other target, including
the ESP32-S2, which has no loop option). Defining `MICRO_MP3_NO_ASM` for every
language forces the C version.

ESP32s before revision 3 can lose a store to PSRAM. In builds that support them
(`CONFIG_SPIRAM_CACHE_WORKAROUND`), ESP-IDF compiles C and C++ with
`-mfix-esp32-psram-cache-issue`, so GCC fences such stores, but nothing does that
for hand-written assembly. The assembly therefore has a `STORE_BARRIER` after
every store, a `MEMW` in those builds and nothing in all others. The C version
is no safer: GCC protects its output stores with the same `MEMW`.

The arithmetic is the C version's: each product is `MULSH` (the high word of
the 64-bit product, as `fxp_mac32_Q32()` computes it), the sums are int32
starting at the C version's values (`0x24`, and `0x28` for the j = 0 `sum1`,
folded into the `addi` that takes each sum's first product), and each output is
`CLAMPS(sum >> 6, 15)`. Only the order
the products are added in differs, which wrapping integer addition makes
irrelevant, so the output is bit-identical. The C build spills one of the two
sums to the stack and reloads coefficients; the assembly keeps both sums, all
pointers and five temporaries in registers and orders the instructions so none
waits on a load or a multiply. On an ESP32-S3 at 240 MHz the window drops from
2395 to 1794 cycles per call, and decoding a 30 s 48 kHz stereo clip is 8% to
12% faster (320 kbps to 64 kbps). The host tests never build it; CI runs
`tests/xtensa_window` under QEMU (ESP32, ESP32-S3, and ESP32 with the PSRAM
workaround), which checks it against the C version. QEMU does not emulate the
PSRAM bug, so for the workaround build it also checks in the disassembly that a
`MEMW` follows every store.

### `symbol_prefix.h`: `mmp3_` symbol prefix

Renames every external function and table of the fork to `mmp3_*`, so the
decoder links into one binary with other OpenCore copies such as Espressif's
`esp_audio_codec`. `pvmp3_audio_type_defs.h` and
`pvmp3_polyphase_filter_window_xtensa.h` include it, so no build flag is needed.
The sources keep their upstream names (as does this document); map files and
backtraces show the prefixed ones. The `symbol_prefix` test fails on a symbol
missing from the header.

## Removed Files

### `pvmp3_decoder.cpp`, `pvmp3_decoder.h`

Depend on OSCL headers that are not present, and duplicate functionality already
provided by `pvmp3_framedecoder.cpp`. Their only use was the now-removed
`pvmp3_frame_synch()` call site.

### `mp3_decoder_selection.h`

Defined only `NEW_PV_MP3_DECODER`, which is never referenced; the header was
never included.

### `pvmp3_getbits.cpp`

Held the bit-buffer readers, now `static inline` in `pvmp3_getbits.h`.

### `pvmp3_huffman_decoding.cpp`, `pvmp3_decode_huff_cw.cpp` / `.h`, `s_huffcodetab.h`

Held the per-codeword decoders, the per-table index computation and the table
descriptor. `pvmp3_huffman_parsing.cpp` does all of it now, and
`pv_mp3_huffman.h` only declares `pvmp3_huffman_parsing()`.

### Platform-specific back-ends and build files

The decoder shipped three hand-tuned fixed-point back-ends
(`pv_mp3dec_fxd_op_arm.h`, `pv_mp3dec_fxd_op_arm_gcc.h`,
`pv_mp3dec_fxd_op_msc_evc.h`), ARMv4/v5 and Windows Mobile assembly under
`asm/`, and PacketVideo's build fragments (`make/` and `Android.mk`). All of it
is gated on `PV_ARM_*` macros this fork never defines, so only the C path ever
compiled. The variant headers, `asm/`, `make/`, and `Android.mk` are deleted.
The C-equivalent routines (from `pv_mp3dec_fxd_op_c_equivalent.h`) are folded
into the dispatcher `pv_mp3dec_fxd_op.h`, which no longer selects on platform;
the `C_EQUIVALENT` define is gone. The `#if defined(PV_ARM_*)` assembly guards
are stripped from `pvmp3_dct_16.cpp`, `pvmp3_dct_9.cpp`, `pvmp3_mdct_18.cpp`,
`pvmp3_polyphase_filter_window.cpp` / `.h`, and `pvmp3_normalize.cpp` / `.h`.
Decoded output is byte-for-byte identical. The removed assembly is in the
upstream tree linked at the top of this file.

### `pvmp3_polyphase_filter_window.h`

Beyond the assembly-guard stripping noted above, `saturate16()` uses the Xtensa
`CLAMPS` instruction on Xtensa targets. `CLAMPS rd, rs, 15` saturates a signed
value to `[-2^15, 2^15-1]` in one instruction, the same range the generic branch
produces, so the decoded output is unchanged. The generic branch is kept under
`#else` for other targets. This replaces a branch on the per-output-sample path with
a single instruction.

## Removed Functions

Functions with no callers in any build configuration.

### `pvmp3_frame_synch()` (`pvmp3_seek_synch.cpp` / `.h`)

The sync-and-validate entry point. Its only caller was the removed
`pvmp3_decoder.cpp`; the live decode path uses `pvmp3_framedecoder()` and reaches
`pvmp3_header_sync()` through `pvmp3_decode_header.cpp`. Removing it also dropped
the now-unused `s_tmp3dec_file.h`, `pv_mp3dec_fxd_op.h`, and `pvmp3_tables.h`
includes from `pvmp3_seek_synch.cpp`.

### `fxp_mul32_Q26()`

A Q26 fixed-point multiply helper with no callers in any DSP routine. It was
dropped from `pv_mp3dec_fxd_op.h` when the C-equivalent code was folded in, and
went away with the three deleted platform-variant headers.

### `fxp_mul32_Q27()`, `fxp_mac32_Q30()`, `mp3_shortwindBandWidths`

Unused since `pvmp3_mdct_18.cpp`, `pvmp3_dct_16.cpp`, `pvmp3_dct_6.cpp` and
`pvmp3_dequantize_sample.cpp` changed as described above.
