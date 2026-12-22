#!/usr/bin/env bash
# Fetch the minimp3 ISO conformance vectors (never committed here), build the
# comparison harness, and decode every standard Layer I, II and III vector,
# comparing PCM against the reference. Prototype: see conformance.cpp for the metric details.
#
# Vectors are pulled from lieff/minimp3 via a sparse checkout of just the
# vectors/ directory into ./vectors (gitignored), pinned to a fixed commit
# (MINIMP3_REF) so results are reproducible and the CI cache key is stable.
#
# With --partial, runs the partial-output check instead of the accuracy gate:
# each vector is decoded with output buffers smaller than an MP3 frame, under
# AddressSanitizer and UndefinedBehaviorSanitizer, and must match the
# whole-frame decode byte for byte (see partial.cpp). MICRO_MP3_LAYER12=OFF
# and MICRO_MP3_FREE_FORMAT=OFF in the environment build that check without
# Layer I and II or free-format decoding (both off is the library's default
# configuration), where every such vector must be rejected.
set -euo pipefail

MODE="gate"
if [ "${1:-}" = "--partial" ]; then
    MODE="partial"
elif [ $# -gt 0 ]; then
    echo "usage: $0 [--partial]" >&2
    exit 2
fi

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$HERE"

MINIMP3_REPO="${MINIMP3_REPO:-https://github.com/lieff/minimp3.git}"
# Pinned minimp3 commit. Bump deliberately (and the CI cache key follows it).
MINIMP3_REF="${MINIMP3_REF:-7b590fdcfa5a79c033e76eacc05d0c3e4c79f536}"
VECTORS_DIR="$HERE/vectors"

# --- fetch vectors (sparse, blob-filtered, pinned commit) ----------------------
# Re-fetch unless BOTH .bit and .pcm files are present, not just when the dir is
# empty: a half-populated vectors/ (e.g. .pcm pruned but .bit kept, or vice
# versa) would otherwise skip the fetch and let the run below silently skip the
# vectors whose reference went missing. Requiring both repairs a partial cache.
# No --depth so the pinned commit is checkoutable; --filter=blob:none keeps the
# clone lean.
if [ -z "$(ls "$VECTORS_DIR"/*.bit 2>/dev/null)" ] || [ -z "$(ls "$VECTORS_DIR"/*.pcm 2>/dev/null)" ]; then
    echo ">> fetching conformance vectors from $MINIMP3_REPO @ ${MINIMP3_REF}"
    tmp="$(mktemp -d)"
    trap 'rm -rf "$tmp"' EXIT  # clean up even if a clone/checkout below fails early
    git clone --filter=blob:none --sparse "$MINIMP3_REPO" "$tmp/minimp3"
    git -C "$tmp/minimp3" sparse-checkout set vectors
    git -C "$tmp/minimp3" checkout --quiet "$MINIMP3_REF"
    mkdir -p "$VECTORS_DIR"
    cp "$tmp/minimp3"/vectors/*.bit "$tmp/minimp3"/vectors/*.pcm "$VECTORS_DIR"/
    echo ">> fetched $(ls "$VECTORS_DIR"/*.bit | wc -l | tr -d ' ') bitstreams"
fi

JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"

# --- partial-output check --------------------------------------------------------
if [ "$MODE" = "partial" ]; then
    LAYER12="${MICRO_MP3_LAYER12:-ON}"
    FREE_FORMAT="${MICRO_MP3_FREE_FORMAT:-ON}"
    PARTIAL_BUILD="build-partial"
    [ "$LAYER12" = "ON" ] || PARTIAL_BUILD="$PARTIAL_BUILD-l3only"
    [ "$FREE_FORMAT" = "ON" ] || PARTIAL_BUILD="$PARTIAL_BUILD-nofree"
    cmake -B "$PARTIAL_BUILD" -DENABLE_SANITIZERS=ON -DENABLE_WERROR=ON \
        -DMICRO_MP3_LAYER12="$LAYER12" -DMICRO_MP3_FREE_FORMAT="$FREE_FORMAT" >/dev/null
    cmake --build "$PARTIAL_BUILD" -j"$JOBS" >/dev/null

    # A hung decode fails the vector instead of stalling the run
    TIMEOUT=()
    if command -v timeout >/dev/null 2>&1; then
        TIMEOUT=(timeout 600)
    elif command -v gtimeout >/dev/null 2>&1; then
        TIMEOUT=(gtimeout 600)
    fi

    # Only a clean decoder rejection (REJECTED) or a stream with no audio (EMPTY)
    # is skipped, and only for the vectors listed here, which are expected to
    # give no audio: metadata-only and adversarial streams (among them
    # l3-nonstandard-big-iscf, junk dense with free-format header patterns that
    # never line up for a run of frames), and a lone Layer II frame followed by
    # junk. Any other vector that comes out EMPTY or REJECTED
    # fails, so a decoder that stops producing audio for a whole layer cannot
    # pass. A crash, a sanitizer report, a timeout or any other nonzero exit
    # fails the vector, whatever it printed.
    EXPECT_EMPTY_RE='big-iscf|id3v2-only|sideinfo-size|nonstandard-small|vbrtag-(corrupted|empty|noframes|only|oob-read)|ILL2_overalloc2'
    if [ "$LAYER12" != "ON" ]; then
        # Without Layer I and II decoding their vectors give no audio
        EXPECT_EMPTY_RE="$EXPECT_EMPTY_RE|^l1-|^l2-|^ILL2_|^ILL4_"
    fi
    if [ "$FREE_FORMAT" != "ON" ]; then
        # Nor do the free-format ones without free-format decoding
        EXPECT_EMPTY_RE="$EXPECT_EMPTY_RE|fl1_fl2_ff|free_format|he_free"
    fi
    fail=0
    passed=0
    skipped=0
    echo
    printf '%-44s %s\n' "VECTOR" "RESULT"
    for b in "$VECTORS_DIR"/l1-*.bit "$VECTORS_DIR"/l2-*.bit "$VECTORS_DIR"/l3-*.bit "$VECTORS_DIR"/M2L3_*.bit \
         "$VECTORS_DIR"/ILL2_*.bit "$VECTORS_DIR"/ILL4_*.bit; do
        [ -e "$b" ] || continue
        name="$(basename "$b")"
        status=0
        line="$(${TIMEOUT[@]+"${TIMEOUT[@]}"} "./$PARTIAL_BUILD/partial" "$b" 2>&1)" || status=$?
        echo "$line"
        if [ "$status" -ne 0 ]; then
            echo "$name: exited with status $status | FAIL"
            fail=1
            continue
        fi
        case "$line" in
            *" | PASS") passed=$((passed + 1)) ;;
            *" | EMPTY" | *" | REJECTED")
                if echo "$name" | grep -qE "$EXPECT_EMPTY_RE"; then
                    skipped=$((skipped + 1))
                else
                    echo "$name: no audio, but audio was expected | FAIL"
                    fail=1
                fi
                ;;
            *)
                echo "$name: unexpected output | FAIL"
                fail=1
                ;;
        esac
    done

    echo
    # Guard against a vacuous pass: a run that compared nothing fails
    if [ "$passed" -eq 0 ]; then
        echo "RESULT: no vector was compared (vectors/ missing, or every decode was skipped)"
        exit 1
    fi
    if [ "$fail" -ne 0 ]; then
        echo "RESULT: partial-output check FAILED"
        exit 1
    fi
    echo "RESULT: all ${passed} compared Layer I/II/III vectors byte-identical with small output buffers (${skipped} skipped: no audio or rejected)"
    exit 0
fi

# --- build harness -------------------------------------------------------------
cmake -B build >/dev/null
cmake --build build -j"$JOBS" >/dev/null

# --- run -----------------------------------------------------------------------
# Accuracy gate, modeled on ISO/IEC 11172-4 "full accuracy", which has two parts:
#   - an RMS bound: difference RMS < 2^-15/sqrt(12) (~0.29 LSB at 16-bit, ~101 dB
#     PSNR). We check it as PSNR with a 96 dB threshold (minimp3's gate): looser
#     than full accuracy but far tighter than "limited accuracy" (2^-11/sqrt(12),
#     ~4.6 LSB, ~77 dB).
#   - a peak bound: max |diff| <= 2^-14 of full scale = 2 LSB at 16-bit. Enforced
#     via --max-diff so a vector must satisfy BOTH bounds to pass.
# OpenCore is fixed-point yet meets both: standard Layer III vectors land at
# ~105-108 dB and Layer I and II vectors at ~105-111 dB, all with max_diff 1
# except l3-test45 at 2.
MIN_PSNR="${MIN_PSNR:-96}"
MAX_DIFF="${MAX_DIFF:-2}"

# Bias gate: the mean signed error (decoded - reference) over every gated
# vector's samples together must stay within +/-MAX_BIAS LSB. A one-directional
# error, such as truncating products without compensating, is cheap to bring
# back by accident and costs several dB on these 16-bit references, yet can stay
# well above the PSNR floor. The decoder measures about -0.007 LSB; the
# polyphase window without its truncation compensation measured -0.066.
MAX_BIAS="${MAX_BIAS:-0.02}"

# Vectors excluded from the accuracy gate, with the reason:
#   *sideinfo*          -- intentionally malformed (robustness, not accuracy)
#   l2-nonstandard-free_format
#                       -- l2-fl10 with every header's bitrate index set to 0
#                          (free format) and the CRC words left as they were.
#                          The CRC covers the bitrate index, so every frame
#                          fails it and is muted, as a CRC-protected frame is;
#                          the reference (minimp3) checks no CRCs. A build
#                          patched to skip the CRC check matches at 105.6 dB.
#   *vbrtag-oob-read    -- adversarial OOB regression vector (NODATA)
#
# ILL2_overalloc2 has an empty reference (a lone Layer II frame followed by junk
# bytes, which minimp3 will not sync on) and is skipped by the empty-reference
# check below. micro_mp3 gives no audio for it either: a Layer I/II header must
# be confirmed by the next frame's header, and junk follows this one.
#
# l2-nonstandard-test32-size is NOT excluded: one frame's bit allocation claims
# more bits than the frame holds. The decoder drops that frame as corrupt
# (MP3_DECODE_ERROR) and restarts the filterbank, as the reference decoder does.
#
# l3-he_mode (mid-stream mono<->stereo) is NOT excluded: the harness honors the
# decoder's MP3_STREAM_INFO_CHANGED signal and keeps decoding, emitting each
# section in its native channel layout, so it matches the ISO reference exactly
# (107.3 dB at off=0).
#
# l3-he_free (free-format Layer III) is NOT excluded: free-format frames are
# measured from the next header and decode like any other. Its reference stops
# a frame short of the stream's end, so the decode is one frame longer.
#
# l2-nonstandard-fl1_fl2_ff is NOT excluded: three free-format Layer I frames at
# 32 kHz, then free-format Layer I frames at 44.1 kHz. The decoder reports the
# sample rate change and decodes both; the reference holds only the 44.1 kHz
# frames, which the harness finds within the decode by its alignment search (an
# exact match). The 32 kHz frames are compared against nothing.
#
# l3-sin1k0db (plain) is NOT excluded: micro_mp3 decodes it bit-exactly, but its
# ISO reference is pre-trimmed by 2 frames and the plain vector carries no
# gapless metadata, so the decoder emits 2 untrimmed lead-in frames and the
# harness aligns via its +/-2-frame search (106.0 dB at off=+2 frames). The
# LAME-tagged twin of the same audio aligns at offset 0 once gapless trimming
# removes those frames.
EXCLUDE_RE='sideinfo|nonstandard-free_format|vbrtag-oob-read'

fail=0
gated=0
bias_sum=0
bias_n=0
echo
printf '%-44s %s\n' "VECTOR" "RESULT"
for b in "$VECTORS_DIR"/l1-*.bit "$VECTORS_DIR"/l2-*.bit "$VECTORS_DIR"/l3-*.bit "$VECTORS_DIR"/M2L3_*.bit \
         "$VECTORS_DIR"/ILL2_*.bit "$VECTORS_DIR"/ILL4_*.bit; do
    [ -e "$b" ] || continue
    p="${b%.bit}.pcm"
    [ -s "$p" ] || continue
    name="$(basename "$b")"
    line="$(./build/conformance "$b" "$p" --min-psnr "$MIN_PSNR" --max-diff "$MAX_DIFF")" || true
    echo "$line"
    if echo "$name" | grep -qE "$EXCLUDE_RE"; then
        continue  # known-divergent / out-of-scope; not gated
    fi
    gated=$((gated + 1))
    # Accumulate the signed error for the bias gate. A NODATA line may add a
    # partial overlap; it fails the gate anyway.
    ds="$(echo "$line" | sed -n 's/.* diffsum=\(-\{0,1\}[0-9]*\) n=\([0-9]*\) .*/\1/p')"
    dn="$(echo "$line" | sed -n 's/.* diffsum=\(-\{0,1\}[0-9]*\) n=\([0-9]*\) .*/\2/p')"
    if [ -n "$ds" ] && [ -n "$dn" ]; then
        bias_sum=$((bias_sum + ds))
        bias_n=$((bias_n + dn))
    fi
    # NODATA (the decode covers less than half the reference) fails a gated
    # vector too: a decoder that stops producing audio must not pass
    case "$line" in
        *" | PASS") ;;
        *) fail=1 ;;
    esac
done

echo
# Guard against a vacuous pass: an empty or .bit-less vectors/ would otherwise
# fall through the loop and report success without testing anything.
if [ "$gated" -eq 0 ]; then
    echo "RESULT: no gated vectors were tested (vectors/ missing or has no .bit files)"
    exit 1
fi
if [ "$bias_n" -eq 0 ]; then
    echo "RESULT: no samples were compared for the bias gate"
    exit 1
fi
bias="$(awk -v s="$bias_sum" -v n="$bias_n" 'BEGIN { printf "%+.4f", s / n }')"
bias_ok="$(awk -v s="$bias_sum" -v n="$bias_n" -v m="$MAX_BIAS" \
    'BEGIN { b = s / n; if (b < 0) b = -b; print (b <= m) ? 1 : 0 }')"
echo "Mean error over all gated vectors: ${bias} LSB (${bias_n} samples, limit +/-${MAX_BIAS})"
if [ "$fail" -ne 0 ]; then
    echo "RESULT: conformance gate FAILED (>=1 gated vector below ${MIN_PSNR} dB, over ${MAX_DIFF} LSB peak, or without enough decoded audio)"
    exit 1
fi
if [ "$bias_ok" -ne 1 ]; then
    echo "RESULT: conformance gate FAILED (mean error ${bias} LSB is outside +/-${MAX_BIAS} LSB)"
    exit 1
fi
echo "RESULT: all ${gated} gated Layer I/II/III vectors >= ${MIN_PSNR} dB PSNR and <= ${MAX_DIFF} LSB peak; mean error ${bias} LSB within +/-${MAX_BIAS}"
