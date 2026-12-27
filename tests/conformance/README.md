# microMP3 ISO conformance

Decodes the standard ISO/IEC 11172-4 and 13818-4 Layer I, II and III
conformance bitstreams with `Mp3Decoder` and compares the PCM against the
reference output that ships with each vector, sample for sample. Verifies that the fixed-point
decoder reproduces the reference audio to the accuracy the standard defines.

## Measurements

For each vector the harness decodes the whole `.bit` stream, then compares the
interleaved S16LE output against the raw `.pcm` reference over the full overlap:

- **PSNR** = `10*log10(32767^2 / MSE)`, the mean-squared sample error as a
  signal-to-noise ratio in dB. The RMS half of the accuracy criterion.
- **max |diff|**, the largest absolute difference between a decoded and a
  reference sample, in 16-bit LSBs. The peak half.
- **bias**, the mean signed difference (decoded minus reference) in LSBs, with
  the sum and sample count behind it (`diffsum`, `n`).

## Gate

ISO/IEC 11172-4 defines decoder **"full accuracy"** against one signal, a
20 Hz-10 kHz sine sweep at -20 dB FS, with two bounds on the difference from the
reference:

- **RMS bound:** difference RMS below `2^-15/sqrt(12)` (~0.29 LSB at 16-bit,
  ~101 dB PSNR).
- **Peak bound:** max |diff| at most `2^-14` of full scale = **2 LSB** at 16-bit.

That sweep is not in this set. Every gated vector still meets both the ~101 dB
RMS bound and the 2 LSB peak: Layer III lands at ~104.9-108.5 dB (110.9 for the
one-frame tag vectors), Layers I and II at ~105.1-111 dB (118 for `l2-fl14`), and
all but one (`l3-test45`, 2 LSB) peak at 1 LSB.

The gate's PSNR floor is **96 dB** (minimp3's threshold), below the full-accuracy
~101 dB to leave room for a deliberate trade; it stays well above the standard's
"limited accuracy" tier (`2^-11/sqrt(12)`, ~4.6 LSB,
~77 dB). The peak bound is held at the full-accuracy 2 LSB for every vector.

The gate also bounds the **mean error over all gated vectors together** at
**+/-0.02 LSB**. ISO defines no such bound. It is here because a one-directional
error, such as a truncating product left uncompensated, is easy to bring back
and costs several dB against these 16-bit references while still clearing the
96 dB floor: the polyphase window's uncompensated truncation measured -0.066
LSB, the decoder now measures -0.006. Single vectors are not bias-gated, since
some are one frame long and their mean is mostly noise.

Thresholds are overridable (`MIN_PSNR`, `MAX_DIFF`, `MAX_BIAS` environment
variables; `--min-psnr` / `--max-diff` on the `conformance` binary). CI runs the
defaults. They sit below what the decoder achieves on purpose: a change that
trades accuracy for speed can pass by lowering one, and that lowering then shows
in the diff as a deliberate decision. Output is never compared against fixed
hashes.

## Vectors

The reference vectors are not committed here. `run_conformance.sh` fetches them
from [lieff/minimp3](https://github.com/lieff/minimp3) via a sparse,
blob-filtered checkout of just its `vectors/` directory, pinned to a fixed
commit (`MINIMP3_REF` in the script) for reproducibility. They land in
`vectors/` (gitignored). The set covers MPEG-1, MPEG-2, and MPEG-2.5 Layer III
across the sample rates, channel modes, and block types in the ISO suites;
MPEG-1 Layer I (`l1-*`) and MPEG-1 and MPEG-2 LSF Layer II (`l2-*`); the
`ILL2_*`/`ILL4_*` Layer II set, which includes MPEG-2 multichannel streams
(decoded as their backward-compatible stereo mix), over-allocated frames,
scalefactor 63, and Layer I and III streams; plus minimp3's non-standard and
adversarial additions.

Some vectors are decoded and reported but excluded from the gate, because they
test robustness rather than accuracy:

- `*sideinfo*`: corrupt side information; the decoder must stay alive and
  resynchronize, not match a reference.
- `l2-nonstandard-free_format`: free-format Layer II, made from `l2-fl10` by
  zeroing each header's bitrate index without updating its CRC. Every frame
  fails its CRC and is muted; minimp3, which made the reference, checks no
  CRCs. Its audio is intact: a build patched to skip the CRC check matches
  at 105.6 dB.
- `*vbrtag-oob-read`: adversarial out-of-bounds-read regression vector
  (`NODATA`).

`ILL2_overalloc2` is skipped by the gate because its reference is empty: it is
a lone Layer II frame followed by junk bytes, which minimp3 will not sync on.
This decoder gives no audio for it either, since a stream's first header is
accepted only when the next frame's header (or the end of the input) confirms
it.

`ILL2_wrongcrc` and `ILL4_wrongcrc` decode normally: their wrong CRC is the
MPEG-2 multichannel extension's, inside the ancillary data a stereo decoder
skips, and the base frame's CRC is valid.

`l2-nonstandard-test32-size` is gated: one frame's bit allocation claims more
bits than the frame holds. The decoder drops that frame as corrupt
(`MP3_DECODE_ERROR`, `errs=1`) and restarts the filterbank, as the reference
decoder does, and the rest matches at offset 0.

Two vectors that decode with a frame offset are not excluded; the decode is
correct and the harness accounts for the offset:

- `l3-he_mode` switches mono<->stereo mid-stream. The harness honors the
  decoder's `MP3_STREAM_INFO_CHANGED` signal and emits each section in its
  native channel layout, matching the reference.
- `l3-sin1k0db` (plain) has a reference pre-trimmed by two lead-in frames, and
  the plain vector carries no gapless metadata, so the decoder emits those two
  frames. The harness aligns with a +/-2-frame search and scores the
  best-aligned PSNR. Its LAME-tagged twin aligns at offset 0 once gapless
  trimming removes the same two frames.

## Running

```sh
cd tests/conformance
./run_conformance.sh
```

The script fetches the vectors (once; cached in `vectors/` afterward), builds
the harness, decodes every vector, and prints one line each plus a final gate
verdict. Each line reports the decoded/reference sizes, recoverable frame-skip
count, the offset-0 metrics, the best-aligned metrics, and the bias at the best
alignment:

```text
VECTOR                         RESULT
l3-compl.bit    rate=48000 ch=1 dec/ch=248832 ref/ch=248832 errs=0 | PSNR@0=106.45 maxdiff@0=1 | off=0 PSNR=106.45 maxdiff=1 | bias=-0.0033 diffsum=-811 n=248832 | PASS
...
Mean error over all gated vectors: -0.0066 LSB (7687484 samples, limit +/-0.02)
RESULT: all 69 gated Layer I/II/III vectors >= 96 dB PSNR and <= 2 LSB peak; mean error -0.0066 LSB within +/-0.02
```

`PASS`/`FAIL` is per the gate above. `NODATA` marks a stream this decoder does
not meaningfully decode (output overlaps the reference for less than half its
samples). It fails a gated vector, so a regression that stops a layer from
decoding cannot pass; only the excluded vectors above may report it.

## Partial output

`run_conformance.sh --partial` checks decoding into output buffers smaller than
an MP3 frame instead of accuracy. It builds the `partial` tool with
AddressSanitizer and UndefinedBehaviorSanitizer (into `build-partial/`) and,
for every vector, decodes with buffers of 1 frame (the minimum), 7, 32 (one
polyphase synthesis time step), 33, 100, 441 (10 ms at 44.1 kHz) and 1 and 32
frames short of an MP3 frame, plus a 33-frame buffer fed 37 input bytes at a
time. Each must be byte-identical to the decode with a whole-frame buffer, fed
the same way. It also decodes with a call with no input after every chunk, as
a caller that polls for output while its input arrives does: whole-frame and
33-frame buffers fed 37 bytes at a time and a whole-frame buffer fed 5 bytes at
a time, each byte-identical to the unpolled decode fed the same chunks. Every
decode drains the last frame's pending output with a null input.

A stereo vector is also decoded to mono, which must be the mean of the stereo
decode's channels to within rounding. Vectors that change their format are left
out of this.

With `MICRO_MP3_LAYER12=OFF` in the environment it builds without Layer I and
II decoding (into `build-partial-l3only/`) and allows every Layer I and II
vector to give no audio. `MICRO_MP3_FREE_FORMAT=OFF` does the same for free
format (`-nofree`); both off is the library's default configuration.

```text
VECTOR                                       RESULT
l3-compl.bit                                 samples=248832 spf=1152 | PASS
l3-nonstandard-id3v2-only.bit                | EMPTY
...
RESULT: all 73 compared Layer I/II/III vectors byte-identical with small output buffers (10 skipped: no audio or rejected)
```

`EMPTY` (the whole-frame decode produced no audio) and `REJECTED` (it returned
a fatal decoder error) are skipped for the vectors expected to give no audio
(`EXPECT_EMPTY_RE` in the script: metadata-only and adversarial streams, among
them `l3-nonstandard-big-iscf`, junk dense with free-format header patterns that
never line up for a run of frames, and `ILL2_overalloc2`), and fail any other
vector. Anything else that does not end in `PASS`, including a crash, a
sanitizer report, a timeout or any nonzero exit, fails the run, and so does a
run in which no vector was compared.

## Diagnostics

If a gated vector drops below the threshold, `analyze` reports where the error
lives instead of scoring it. Same inputs, comparison fixed at offset 0:

```sh
./build/analyze vectors/l3-compl.bit vectors/l3-compl.pcm
```

Per channel it reports a `|diff|` histogram, mean error bucketed by signal
amplitude (error that grows with magnitude indicates the `|is|^(4/3)`
requantization path), an error-vs-signal power spectrum in bands (band-localized
error indicates the filterbank, broadband indicates requantization), and a
per-frame PSNR distribution (systematic vs sporadic). Diagnostic only; not part
of the gate.

## CI

The `conformance` job in `.github/workflows/ci.yml` runs the gate on every push,
and the `conformance-partial` job runs the partial-output check with all
optional decoding, without Layer I and II, and in the default configuration.
It caches the ~3 MB vector set keyed on the pinned `MINIMP3_REF` commit (read
from the script so the key cannot drift from what gets checked out), so only a
ref bump re-fetches.

## Links

- [lieff/minimp3](https://github.com/lieff/minimp3): source of the vectors and
  the 96 dB PSNR gate this harness mirrors;
  [its `vectors/` directory](https://github.com/lieff/minimp3/tree/master/vectors)
  holds the `.bit` streams and `.pcm` references.
- [ISO/IEC 11172-4:1995](https://www.iso.org/standard/22691.html): MPEG-1
  compliance testing; defines the "full accuracy" RMS and peak bounds.
- [ISO/IEC 13818-4:2004](https://www.iso.org/standard/40092.html): MPEG-2
  conformance testing (source of the `M2L3_*` vectors).
- [Underbit: MPEG audio decoder compliance](https://www.underbit.com/resources/mpeg/audio/compliance/)
 : freely available summary of the Annex A full- and limited-accuracy bounds
  quoted above.

The ISO catalog pages above describe the standards but the documents themselves
are paywalled. The minimp3 repository is the practical, freely available source
for both the bitstreams and the references.
