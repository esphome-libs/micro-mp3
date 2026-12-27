#!/usr/bin/env bash
# Generate the MP3 fixtures used by the unit tests in this directory.
#
# The generated files are checked into data/ so the tests run without any
# encoder installed; rerun this script only when the fixture set needs to
# change. Each stereo fixture carries a distinct tone per channel so a
# channel-swap regression is detectable, and the set spans MPEG1/2/2.5,
# mono/stereo, CBR/VBR, Xing-present/absent, free format, and Layer II to
# exercise the wrapper's distinct frame paths. No common encoder writes Layer I; the Layer I
# tests build their frames in the test itself.
#
# Requires: ffmpeg with libmp3lame (tone generation + MP3 encoding; its native
# mp2 encoder makes the Layer II fixtures) and the lame CLI (only it exposes -p
# CRC protection and --freeformat, for the crc and free-format fixtures).

set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
cd "$here"

if ! command -v ffmpeg >/dev/null 2>&1; then
    echo "error: ffmpeg not on PATH" >&2
    exit 1
fi
if ! ffmpeg -hide_banner -encoders 2>/dev/null | grep -q libmp3lame; then
    echo "error: ffmpeg has no libmp3lame encoder" >&2
    exit 1
fi
if ! command -v lame >/dev/null 2>&1; then
    echo "error: lame not on PATH (needed for the CRC and free-format fixtures)" >&2
    exit 1
fi

mkdir -p data

# ID3 tags are stripped from every fixture (-id3v2_version 0 disables the
# ID3v2 tag, -write_id3v1 0 the ID3v1 trailer) so each file starts at the
# first MP3 frame (or the Xing/Info header frame). This keeps the framing tests
# free of container noise; ID3v2 skipping is covered separately by prepending a
# synthetic tag in the test itself.
NO_ID3=(-id3v2_version 0 -write_id3v1 0)

# Encode a mono tone. Args: out rate freq dur [extra ffmpeg args...]
gen_mono() {
    local out=$1 rate=$2 freq=$3 dur=$4
    shift 4
    ffmpeg -hide_banner -loglevel error -y \
        -f lavfi -i "sine=frequency=$freq:sample_rate=$rate:duration=$dur" \
        -c:a libmp3lame "${NO_ID3[@]}" "$@" "data/$out"
}

# Encode a stereo tone with a distinct frequency in each channel. Args:
# out rate freq_l freq_r dur [extra ffmpeg args...]
gen_stereo() {
    local out=$1 rate=$2 fl=$3 fr=$4 dur=$5
    shift 5
    ffmpeg -hide_banner -loglevel error -y \
        -f lavfi -i "sine=frequency=$fl:sample_rate=$rate:duration=$dur" \
        -f lavfi -i "sine=frequency=$fr:sample_rate=$rate:duration=$dur" \
        -filter_complex "[0:a][1:a]join=inputs=2:channel_layout=stereo[a]" \
        -map "[a]" -c:a libmp3lame "${NO_ID3[@]}" "$@" "data/$out"
}

# MPEG1 stereo CBR with the default Info/Xing header frame. Primary workhorse.
gen_stereo sine_stereo_44100.mp3 44100 500 1700 2 -b:a 128k

# MPEG1 mono CBR (mono side-info size differs from stereo).
gen_mono sine_mono_44100.mp3 44100 600 1.5 -b:a 128k

# MPEG2 stereo CBR (version 2, 576 samples/frame; distinct rate for reset-reuse).
gen_stereo sine_stereo_22050.mp3 22050 400 1500 1.5 -b:a 96k

# MPEG2.5 mono CBR (version 2.5, lowest sample rate).
gen_mono sine_mono_8000.mp3 8000 800 1.5 -b:a 32k

# MPEG2 mono at 8 kbps: 24-byte audio frames, the smallest valid Layer III
# frame.
gen_mono sine_mono_24000_8kbps.mp3 24000 440 1.5 -b:a 8k

# MPEG1 stereo VBR (Xing header with a frame count -> arms gapless end trim).
gen_stereo sine_stereo_44100_vbr.mp3 44100 500 1700 2 -q:a 4

# MPEG1 stereo CBR with the Xing/Info header suppressed (no gapless trimming).
gen_stereo sine_stereo_44100_noxing.mp3 44100 500 1700 2 -b:a 128k -write_xing 0

# MPEG1 mono CBR with CRC protection (lame -p): every frame carries a CRC-16
# over the header and side info, exercising the CRC check. ffmpeg's
# libmp3lame wrapper does not expose protection, so encode via the lame CLI.
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "sine=frequency=600:sample_rate=44100:duration=1.5" \
    data/crc_tmp.wav
lame --quiet -p -b 128 data/crc_tmp.wav data/sine_mono_44100_crc.mp3
rm -f data/crc_tmp.wav

# MPEG2 stereo with CRCs that ends on an 8 kbps frame: 24 bytes, only one of
# them after the side information.
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "anoisesrc=r=24000:a=0.3:seed=1:d=1" -af atrim=end_sample=2400 \
    -ac 2 -c:a pcm_s16le data/crc_tmp.wav
lame --quiet --preset 64 -p data/crc_tmp.wav data/noise_stereo_24000_crc.mp3
rm -f data/crc_tmp.wav

# Clicks at different times in each channel. In dual channel mode lame picks the
# block types of each channel on its own, so many granules mix long and short
# blocks. The other one is all mid/side stereo with a side channel.
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "aevalsrc='0.8*lt(mod(t,0.11),0.0008)+0.1*sin(2*PI*500*t)|0.3*sin(2*PI*1700*t)+0.5*lt(mod(t+0.03,0.17),0.0006)':s=44100:d=0.7" \
    -c:a pcm_s16le data/clicks_tmp.wav
lame --quiet -m d -b 128 data/clicks_tmp.wav data/clicks_dual_44100.mp3
lame --quiet -m f -b 128 data/clicks_tmp.wav data/clicks_midside_44100.mp3
rm -f data/clicks_tmp.wav

# Free format (bitrate index 0, the frame length is not in the header), lame
# --freeformat at bitrates no table holds. MPEG1 stereo at 150 kbps: 489- and
# 490-byte frames (padding), with a free-format Info/LAME frame. MPEG2 mono at
# 40 kbps: 130- and 131-byte frames, too short for lame to write an Info frame.
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "sine=frequency=500:sample_rate=44100:duration=2" \
    -f lavfi -i "sine=frequency=1700:sample_rate=44100:duration=2" \
    -filter_complex "[0:a][1:a]join=inputs=2:channel_layout=stereo[a]" \
    -map "[a]" data/free_tmp.wav
lame --quiet --freeformat -b 150 --noreplaygain data/free_tmp.wav data/sine_stereo_44100_free.mp3
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "sine=frequency=440:sample_rate=22050:duration=1.5" \
    data/free_tmp.wav
lame --quiet --freeformat -b 40 --noreplaygain data/free_tmp.wav data/sine_mono_22050_free.mp3
# MPEG1 mono at 16 kbps, below the lowest bitrate MPEG1 Layer III's table
# holds (32): 52- and 53-byte frames, no Info frame
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "sine=frequency=600:sample_rate=44100:duration=1.5" \
    data/free_tmp.wav
lame --quiet --freeformat -b 16 --resample 44.1 --noreplaygain data/free_tmp.wav data/sine_mono_44100_free16.mp3
# Above the highest bitrate in the table (320), up to the highest lame writes:
# 2880-byte frames at 640 kbps and 32 kHz, about the longest the decoder takes
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "sine=frequency=500:sample_rate=32000:duration=1" \
    -f lavfi -i "sine=frequency=1700:sample_rate=32000:duration=1" \
    -filter_complex "[0:a][1:a]join=inputs=2:channel_layout=stereo[a]" \
    -map "[a]" data/free_tmp.wav
lame --quiet --freeformat -b 640 --noreplaygain data/free_tmp.wav data/sine_stereo_32000_free640.mp3
rm -f data/free_tmp.wav

# Layer II (ffmpeg's native mp2 encoder; no Xing/Info frame, no gapless data).
# MPEG1 stereo, and MPEG2 LSF mono (1152 samples per frame at both).
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "sine=frequency=500:sample_rate=44100:duration=2" \
    -f lavfi -i "sine=frequency=1700:sample_rate=44100:duration=2" \
    -filter_complex "[0:a][1:a]join=inputs=2:channel_layout=stereo[a]" \
    -map "[a]" -c:a mp2 -b:a 192k -f mp2 data/sine_stereo_44100_l2.mp2
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "sine=frequency=440:sample_rate=24000:duration=1.5" \
    -c:a mp2 -b:a 48k -f mp2 data/sine_mono_24000_l2.mp2
# MPEG1 stereo at 64 kbps (32 per channel): the low-rate allocation table B.2c.
ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "sine=frequency=500:sample_rate=44100:duration=2" \
    -f lavfi -i "sine=frequency=1700:sample_rate=44100:duration=2" \
    -filter_complex "[0:a][1:a]join=inputs=2:channel_layout=stereo[a]" \
    -map "[a]" -c:a mp2 -b:a 64k -f mp2 data/sine_stereo_44100_l2_64k.mp2

echo "[test-data] generated:"
ls -l data/*.mp3 data/*.mp2
