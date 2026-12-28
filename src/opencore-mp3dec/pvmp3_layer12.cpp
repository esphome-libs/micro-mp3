/*
 * microMP3 ADDITION: MPEG audio Layer I and II decoding (ISO/IEC 11172-3 and the
 * ISO/IEC 13818-3 low sampling frequency extension). Not part of upstream
 * OpenCore, which decodes Layer III only.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either
 * express or implied.
 * See the License for the specific language governing permissions
 * and limitations under the License.
 */

/*
 * A Layer I frame carries 384 samples per channel as 12 time steps of 32
 * subband samples, each subband with one scalefactor and a fixed sample size.
 * A Layer II frame carries 1152 samples per channel as 36 time steps of 32
 * subband samples: 12 groups ("granules" in the standard's Layer II sense) of
 * 3 steps. There is no Huffman coding, bit reservoir or MDCT; each subband
 * sample is a uniformly quantized code scaled by a per-subband scalefactor, so
 * decoding is bit allocation, scalefactors and requantization, followed by the
 * same polyphase synthesis filterbank Layer III uses.
 *
 * The output of this file is the filterbank input, in the layout the Layer III
 * IMDCT leaves it in: work_buf_int32[sb * 18 + t] for one 18-step block. A
 * Layer II frame is two such blocks, which pvmp3_synthesize() handles exactly
 * like an MPEG-1 Layer III frame's two granules. A Layer I frame fills the
 * first 12 steps of one block.
 */

#include "pvmp3_layer12.h"
#include <stddef.h>

#include "pvmp3_crc.h"
#include "pvmp3_decode_header.h"
#include "pvmp3_downmix.h"
#include "pvmp3_getbits.h"
#include "pvmp3_poly_phase_synthesis.h"
#include "pvmp3_tables.h"
#include "mp3_mem_funcs.h"

/* Built only with MICRO_MP3_LAYER12 (Kconfig CONFIG_MICRO_MP3_LAYER12) */
#ifdef MICRO_MP3_LAYER12

/*----------------------------------------------------------------------------
; DEFINES
----------------------------------------------------------------------------*/

/*
 * Fixed-point format of the filterbank input: a subband sample of 1.0 (full
 * scale) is 1 << L12_SAMPLE_Q, the scale at which the filterbank maps a
 * full-scale subband signal to full-scale PCM (calibrated against the ISO
 * conformance references).
 *
 * Headroom: every subband sample stays below 2.0 in magnitude (scalefactor <=
 * 2.0 times a requantized value of at most (n-1)/n < 1). Codes outside a
 * quantizer's n levels (an all-ones code, or a grouped codeword above n^3 - 1)
 * are illegal and clamped to the top level when dequantized; unclamped, they reach
 * 16/9 * 2.0 = 3.56. The DCT-32 in the synthesis filterbank has an
 * intermediate whose gain over its inputs is about 50.7, so it overflows int32
 * once subband samples reach about 2.52 with the worst sign pattern: 2.0 keeps
 * every Layer I and II stream, legal or not, about 20% below that.
 */
#define L12_SAMPLE_Q        24

/* Steps per synthesis block (one Layer III granule) */
#define L12_BLOCK_STEPS     FILTERBANK_BANDS

/*----------------------------------------------------------------------------
; LOCAL STORE/BUFFER/POINTER DEFINITIONS
----------------------------------------------------------------------------*/

/* Layer I and II bitrates, kbps, by [layer - 1][MPEG-1 / MPEG-2 LSF][bitrate_index] */
static const int16 l12_bitrate[2][2][15] =
{
    {
        {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448},
        {0, 32, 48, 56,  64,  80,  96, 112, 128, 144, 160, 176, 192, 224, 256}
    },
    {
        {0, 32, 48, 56,  64,  80,  96, 112, 128, 160, 192, 224, 256, 320, 384},
        {0,  8, 16, 24,  32,  40,  48,  56,  64,  80,  96, 112, 128, 144, 160}
    }
};

/*
 * Quantization classes (ISO/IEC 11172-3 Table B.4): number of levels, bits per
 * sample if three samples are grouped into one codeword (0 = not grouped), and
 * bits per codeword. inv_levels is round(2^32 / levels).
 */
typedef struct
{
    uint32 levels;
    uint8  group;
    uint8  bits;
    uint32 inv_levels;
} l2_quant_class;

static const l2_quant_class l2_qc[17] =
{
    {    3, 2,  5, 0x55555555u },
    {    5, 3,  7, 0x33333333u },
    {    7, 0,  3, 0x24924925u },
    {    9, 4, 10, 0x1C71C71Cu },
    {   15, 0,  4, 0x11111111u },
    {   31, 0,  5, 0x08421084u },
    {   63, 0,  6, 0x04104104u },
    {  127, 0,  7, 0x02040810u },
    {  255, 0,  8, 0x01010101u },
    {  511, 0,  9, 0x00804020u },
    { 1023, 0, 10, 0x00401004u },
    { 2047, 0, 11, 0x00200401u },
    { 4095, 0, 12, 0x00100100u },
    { 8191, 0, 13, 0x00080040u },
    {16383, 0, 14, 0x00040010u },
    {32767, 0, 15, 0x00020004u },
    {65535, 0, 16, 0x00010001u }
};

/*
 * Bit allocation classes: allocation field width, and the row of l2_alloc_qc
 * that maps a nonzero allocation to its quantization class.
 */
typedef struct
{
    uint8 nbal;
    uint8 row;
} l2_alloc_class;

static const l2_alloc_class l2_alloc[8] =
{
    {2, 0}, {2, 3}, {3, 3}, {3, 1}, {4, 2}, {4, 3}, {4, 4}, {4, 5}
};

/* Quantization class (l2_qc index) for allocation 1..15, by row */
static const uint8 l2_alloc_qc[6][15] =
{
    {0, 1, 16},
    {0, 1,  2, 3, 4, 5, 16},
    {0, 1,  2, 3, 4, 5,  6, 7,  8,  9, 10, 11, 12, 13, 14},
    {0, 1,  3, 4, 5, 6,  7, 8,  9, 10, 11, 12, 13, 14, 15},
    {0, 1,  2, 3, 4, 5,  6, 7,  8,  9, 10, 11, 12, 13, 16},
    {0, 2,  4, 5, 6, 7,  8, 9, 10, 11, 12, 13, 14, 15, 16}
};

/*
 * Bit allocation tables: number of coded subbands (sblimit) and the
 * l2_alloc class of each subband.
 *   0: ISO/IEC 11172-3 Table B.2a (high rate, 27 subbands)
 *   1: Table B.2b (high rate, 30 subbands)
 *   2: Table B.2c (low rate, 8 subbands)
 *   3: Table B.2d (low rate, 12 subbands)
 *   4: ISO/IEC 13818-3 Table B.1 (low sampling frequencies)
 */
typedef struct
{
    uint8 sblimit;
    uint8 cls[30];
} l2_alloc_table;

static const l2_alloc_table l2_tables[5] =
{
    {27, {7, 7, 7, 6, 6, 6, 6, 6, 6, 6, 6, 3, 3, 3, 3, 3,
          3, 3, 3, 3, 3, 3, 3, 0, 0, 0, 0}},
    {30, {7, 7, 7, 6, 6, 6, 6, 6, 6, 6, 6, 3, 3, 3, 3, 3,
          3, 3, 3, 3, 3, 3, 3, 0, 0, 0, 0, 0, 0, 0}},
    { 8, {5, 5, 2, 2, 2, 2, 2, 2}},
    {12, {5, 5, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2}},
    {30, {4, 4, 4, 4, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1,
          1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1}}
};

/*
 * Scalefactor n is 2^(1 - n/3) (Table B.1). Stored as the mantissa
 * 2^(-(n%3)/3) in Q31 and applied with a shift of n/3. Index 63 is not a legal
 * scalefactor; it extends the series (2^-20), which is silence.
 */
static const uint32 l2_sf_mant[3] = {0x80000000u, 0x6597FA95u, 0x50A28BE6u};

/*----------------------------------------------------------------------------
; LOCAL FUNCTION DEFINITIONS
----------------------------------------------------------------------------*/

/*
 * A word loaded from the bitstream, with its first byte on top. Written out
 * because __builtin_bswap32() is a library call on RISC-V; where the CPU has a
 * short byte swap, GCC and Clang recognize it.
 */
static inline uint32 l12_big_endian(uint32 v)
{
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
    return v;
#else
    return (v << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | (v >> 24);
#endif
}

/* High word of an unsigned product: one instruction */
static inline uint32 umul_high(uint32 a, uint32 b)
{
    return (uint32)(((uint64)a * b) >> 32);
}

/*
 * Bit reader over one frame, unpacked into 32-bit words (l12_begin()). It does
 * not check the frame's end: the fields before the samples take at most 190
 * bytes, well inside the buffer, and the caller then checks that they and the
 * samples end inside the frame. An over-allocated frame (its fields claim more
 * bits than the frame holds) is corrupt, and the caller drops it.
 */
typedef struct
{
    const uint32 *words;
    uint32       pos;    /* bit position */
    uint32       end;    /* bit length of the frame */
} l12_bits;

/* The 32 bits from bit position pos on, first bit on top */
MP3_GETBITS_INLINE uint32 l12_window(const uint32 *words, uint32 pos)
{
    const uint32 *p = &words[pos >> 5];
    return window_peek(p[0], p[1], pos);
}

/* Read n bits, 1 to 32 */
MP3_GETBITS_INLINE uint32 l12_get(l12_bits *br, uint32 n)
{
    uint32 value = l12_window(br->words, br->pos) >> (32 - n);
    br->pos += n;
    return value;
}

/* Bit allocation table for the frame (ISO/IEC 11172-3 Table B.2 selection) */
static int32 l2_select_table(const mp3Header *info, int32 num_channels)
{
    if (info->version_x != MPEG_1)
    {
        return 4;
    }

#ifdef MICRO_MP3_FREE_FORMAT
    /*
     * Free format uses the high-rate table whatever its frame length gives
     * (Table B.2a at 48 kHz, B.2b at 44.1 and 32 kHz), as TwoLAME writes it
     * and libmad and minimp3 read it
     */
    if (IS_FREE_FORMAT(info))
    {
        return (info->sampling_frequency == 1) ? 0 : 1;
    }
#endif

    /* The table follows the bitrate per channel */
    int32 rate = l12_bitrate[1][0][info->bitrate_index];
    if (num_channels == 2)
    {
        rate >>= 1;
    }

    if (rate <= 48)
    {
        /* 32 kHz uses the wider low-rate table */
        return (info->sampling_frequency == 2) ? 3 : 2;
    }
    if (rate <= 80)
    {
        return 0;
    }
    /* Above 80 kbps per channel, 48 kHz needs only 27 subbands */
    return (info->sampling_frequency == 1) ? 0 : 1;
}

/*
 * Requantization (ISO/IEC 11172-3 2.4.3.3.5 and 2.4.3.2): a code k of an
 * n-level quantizer is the value (2k - (n-1)) / n, times the scalefactor sf.
 * It is formed as
 *
 *     k * 2^-32 * mul + bias,   bias = -sf * (n-1) / n
 *
 * from the code as a 32-bit fraction, which costs no shift: an ungrouped code
 * of b bits is k * 2^(32-b), as it lies at the top of a bit window (n + 1 is
 * 2^b, so mul is 2 * sf * (n+1) / n), and a grouped code is multiplied by
 * 2^32 / n (mul is 2 * sf). A sample is then the high word of one 32 x 32-bit
 * product and an add. The product's truncation is half a unit low on average;
 * bias is half a unit high.
 */
typedef struct
{
    uint32 mul;
    int32  bias;
} l12_scale_t;

static inline l12_scale_t l12_scale(const l2_quant_class *qc, uint32 grouped, uint32 sf_index)
{
    /* sf / 2 in Q31, and that divided by n */
    uint32 half_sf   = l2_sf_mant[sf_index % 3] >> (sf_index / 3);
    uint32 half_sf_n = umul_high(half_sf, qc->inv_levels);

    /* mul is 2 * sf (grouped) or 2 * sf * (n+1) / n, at most 5.4 in Q(L12_SAMPLE_Q) */
    uint32 mul = grouped ? half_sf : half_sf + half_sf_n;
    l12_scale_t scale;
    scale.mul  = (mul >> (29 - L12_SAMPLE_Q)) + ((mul >> (28 - L12_SAMPLE_Q)) & 1);
    scale.bias = -(int32)((half_sf - half_sf_n) >> (30 - L12_SAMPLE_Q));
    return scale;
}

/* Value of the code at the top of a bit window; an all-ones code is clamped to the top level */
static inline int32 l12_sample(uint32 window, uint32 mask, uint32 mul, int32 bias)
{
    uint32 code = window & mask;
    if (code > (mask << 1))
    {
        code = mask << 1;
    }
    return (int32)umul_high(code, mul) + bias;
}

/* How a Layer II granule's three codes lie in the bitstream */
enum l2_layout
{
    L2_GROUPED,  /* one codeword of 5, 7 or 10 bits */
    L2_NARROW,   /* three codes of up to 10 bits: one bit window holds them all */
    L2_WIDE      /* three codes of up to 16 bits: one window holds two */
};

/*
 * Layer II: the samples of one subband and channel in one 18-step block, six
 * granules of three steps. A frame's bit allocation does not change, so a
 * subband's codes lie `stride` bits apart from one granule to the next. The
 * first `granules` granules use scale[0], the rest scale[1].
 */
MP3_GETBITS_INLINE void l2_dequantize(l2_layout layout, int32 *out, const uint32 *words,
                                      uint32 pos, uint32 stride, const l2_quant_class *qc,
                                      const l12_scale_t *scale, int32 granules)
{
    uint32 bits   = qc->bits;
    uint32 mask   = 0xFFFFFFFFu << (32 - bits);
    uint32 inv    = qc->inv_levels + 1;
    uint32 levels = qc->levels;

    for (int32 part = 0; part < 2; part++)
    {
        uint32 mul  = scale[part].mul;
        int32  bias = scale[part].bias;
        int32  left = granules;
        do
        {
            uint32 w = l12_window(words, pos);
            if (layout == L2_GROUPED)
            {
                /*
                 * The codeword is k0 + n * k1 + n^2 * k2. inv is 2^32 / n, rounded
                 * up: the high word of a product with it is the quotient, and
                 * k * inv is k / n as a 32-bit fraction. Only the last code can be
                 * out of range.
                 */
                uint32 c0 = w >> (32 - bits);
                uint32 c1 = umul_high(c0, inv);
                uint32 k2 = umul_high(c1, inv);
                uint32 k0 = c0 - c1 * levels;
                uint32 k1 = c1 - k2 * levels;
                if (k2 > levels - 1)
                {
                    k2 = levels - 1;
                }
                out[0] = (int32)umul_high(k0 * inv, mul) + bias;
                out[1] = (int32)umul_high(k1 * inv, mul) + bias;
                out[2] = (int32)umul_high(k2 * inv, mul) + bias;
            }
            else
            {
                out[0] = l12_sample(w, mask, mul, bias);
                w <<= bits;
                out[1] = l12_sample(w, mask, mul, bias);
                w = (layout == L2_NARROW) ? w << bits : l12_window(words, pos + 2 * bits);
                out[2] = l12_sample(w, mask, mul, bias);
            }
            pos += stride;
            out += 3;
        }
        while (--left);
        granules = 6 - granules;
    }
}

/* One copy of the loop per layout, so that each keeps its values in registers */
static MP3_NOINLINE void l2_dequantize_grouped(int32 *out, const uint32 *words, uint32 pos,
                                               uint32 stride, const l2_quant_class *qc,
                                               const l12_scale_t *scale, int32 granules)
{
    l2_dequantize(L2_GROUPED, out, words, pos, stride, qc, scale, granules);
}

static MP3_NOINLINE void l2_dequantize_narrow(int32 *out, const uint32 *words, uint32 pos,
                                              uint32 stride, const l2_quant_class *qc,
                                              const l12_scale_t *scale, int32 granules)
{
    l2_dequantize(L2_NARROW, out, words, pos, stride, qc, scale, granules);
}

static MP3_NOINLINE void l2_dequantize_wide(int32 *out, const uint32 *words, uint32 pos,
                                            uint32 stride, const l2_quant_class *qc,
                                            const l12_scale_t *scale, int32 granules)
{
    l2_dequantize(L2_WIDE, out, words, pos, stride, qc, scale, granules);
}

/* Layer I: the 12 samples of one subband and channel, `stride` bits apart */
static MP3_NOINLINE void l1_dequantize(int32 *out, const uint32 *words, uint32 pos, uint32 stride,
                                       uint32 bits, l12_scale_t scale)
{
    uint32 mask = 0xFFFFFFFFu << (32 - bits);
    for (int32 t = 0; t < 12; t += 4)
    {
        out[0] = l12_sample(l12_window(words, pos), mask, scale.mul, scale.bias);
        pos += stride;
        out[1] = l12_sample(l12_window(words, pos), mask, scale.mul, scale.bias);
        pos += stride;
        out[2] = l12_sample(l12_window(words, pos), mask, scale.mul, scale.bias);
        pos += stride;
        out[3] = l12_sample(l12_window(words, pos), mask, scale.mul, scale.bias);
        pos += stride;
        out += 4;
    }
}

/* CRC over the bits [first, last) of the frame */
static void l12_crc(const uint32 *words, uint32 first, uint32 last, uint32 *crc)
{
    while (first < last)
    {
        uint32 n = (last - first < 16) ? last - first : 16;
        calculate_crc(l12_window(words, first) >> (32 - n), n, crc);
        first += n;
    }
}

/* Main data a Layer III frame can refer back to: main_data_begin is at most 511 bytes */
#define L12_KEPT_BYTES      512

/* The largest frame (Layer II, 384 kbps, 32 kHz, padded), and the word a window can read past it */
static_assert(BUFSIZE >= 1729 + 3 + 4, "the bit reservoir must hold a Layer II frame");
static_assert(sizeof(((tmp3dec_file *)0)->Scratch_mem) >= L12_KEPT_BYTES,
              "Scratch_mem must hold the live part of the reservoir");

/*
 * A Layer I or II frame is unpacked into the Layer III bit reservoir, to save
 * the RAM of a separate buffer. The part of the reservoir that the next Layer
 * III frame may still refer to, the last bytes written to the ring, waits in
 * Scratch_mem meanwhile. So an intact Layer III stream that resumes after Layer
 * I or II frames finds all its main data. (A corrupt one that reads past its main
 * data finds other garbage than it would have.) l12_begin() saves it, l12_drop()
 * and l12_end() put it back.
 */
static void l12_save_reservoir(tmp3dec_file *pVars)
{
    uint8 *kept  = (uint8 *)pVars->Scratch_mem;
    uint32 start = module(pVars->mainDataStream.offset - L12_KEPT_BYTES, BUFSIZE);
    uint32 first = (BUFSIZE - start < L12_KEPT_BYTES) ? BUFSIZE - start : L12_KEPT_BYTES;
    pv_memcpy(kept, &pVars->mainDataBuffer[start], first);
    pv_memcpy(kept + first, pVars->mainDataBuffer, L12_KEPT_BYTES - first);
}

static void l12_restore_reservoir(tmp3dec_file *pVars)
{
    const uint8 *kept = (const uint8 *)pVars->Scratch_mem;
    uint32 start = module(pVars->mainDataStream.offset - L12_KEPT_BYTES, BUFSIZE);
    uint32 first = (BUFSIZE - start < L12_KEPT_BYTES) ? BUFSIZE - start : L12_KEPT_BYTES;
    pv_memcpy(&pVars->mainDataBuffer[start], kept, first);
    pv_memcpy(pVars->mainDataBuffer, kept + first, L12_KEPT_BYTES - first);
}

/*
 * Unpack the frame that starts with the header just read (and its CRC word),
 * set up a bit reader positioned after them, and set frame_end to the input
 * byte just past the frame. Fails if the frame has no fixed length or is not
 * all present; the reservoir is then untouched.
 */
static ERROR_CODE l12_begin(tmp3dec_file *pVars, const mp3Header *info,
                            l12_bits *br, uint32 *frame_end)
{
    int32 frame_length = pvmp3_layer12_frame_length(info);
    if (frame_length <= 0)
    {
        return UNSUPPORTED_FREE_BITRATE;
    }

    uint32 header_bits = 32 + (info->error_protection ? 16 : 0);
    uint32 frame_start = (pVars->inputStream.usedBits - header_bits) >> 3;

    if (frame_start + (uint32)frame_length > pVars->inputStream.inputBufferCurrentLength)
    {
        return NO_ENOUGH_MAIN_DATA_ERROR;
    }

    l12_save_reservoir(pVars);

    /* The first stream byte belongs on top of each word */
    uint32 *words = pVars->frameWords;
    pv_memcpy(words, pVars->inputStream.pBuffer + frame_start, (uint32)frame_length);
    for (int32 i = 0; i < (frame_length + 3) >> 2; i++)
    {
        words[i] = l12_big_endian(words[i]);
    }

    br->words  = words;
    br->pos    = header_bits;
    br->end    = (uint32)frame_length << 3;
    *frame_end = frame_start + (uint32)frame_length;
    return NO_DECODING_ERROR;
}

/*
 * Drop a frame whose fields need more bits than it holds: nothing is output,
 * and the filterbank restarts from silence.
 */
static ERROR_CODE l12_drop(tmp3dec_file *pVars)
{
    l12_restore_reservoir(pVars);

    for (int32 ch = 0; ch < pVars->historyChannels; ch++)
    {
        tmp3dec_chan *pCh = &pVars->perChan[ch];
        pv_memset(pCh->circ_buffer, 0, sizeof(pCh->circ_buffer));
    }
    return SIDE_INFO_ERROR;
}

/*
 * Finish a frame: silence it on a CRC mismatch, and move the input past it
 * (skipping ancillary data and any multichannel extension).
 */
static ERROR_CODE l12_end(tmp3dec_file *pVars, uint32 frame_end, bool mute)
{
    l12_restore_reservoir(pVars);

    if (mute)
    {
        /*
         * CRC mismatch: the frame's allocation and scalefactors cannot be
         * trusted. Output silence and clear the filterbank history, as the
         * Layer III path does for a bad frame.
         */
        for (int32 ch = 0; ch < pVars->historyChannels; ch++)
        {
            tmp3dec_chan *pCh = &pVars->perChan[ch];
            pv_memset(pCh->circ_buffer, 0, sizeof(pCh->circ_buffer));
            pv_memset(pCh->work_buf_int32, 0, sizeof(pCh->work_buf_int32));
        }
    }

    pVars->inputStream.usedBits = frame_end << 3;
    return NO_DECODING_ERROR;
}

/*----------------------------------------------------------------------------
; FUNCTION CODE
----------------------------------------------------------------------------*/

int32 pvmp3_layer12_bitrate(int32 layer, int32 version_x, int32 bitrate_index)
{
    if ((layer != 1 && layer != 2) || version_x == MPEG_2_5 ||
            bitrate_index <= 0 || bitrate_index >= 15)
    {
        return 0;
    }
    return l12_bitrate[layer - 1][(version_x == MPEG_1) ? 0 : 1][bitrate_index];
}


int32 pvmp3_layer12_frame_length(const mp3Header *info)
{
    /* microMP3: a free-format frame's length came from the caller */
    if (IS_FREE_FORMAT(info))
    {
        return (info->free_frame_length > 0) ? info->free_frame_length : 0;
    }

    int32 bitrate = pvmp3_layer12_bitrate(info->layer_description, info->version_x,
                                          info->bitrate_index);
    if (bitrate == 0 || info->sampling_frequency > 2)
    {
        return 0;
    }
    int32 sample_rate = mp3_s_freq[info->version_x][info->sampling_frequency];
    if (info->layer_description == 1)
    {
        /* 384 samples per frame, in 4-byte slots: 12 slots per kbps-per-kHz */
        return ((12000 * bitrate) / sample_rate + info->padding) << 2;
    }
    /* 1152 samples per frame: 144 bytes per kbps-per-kHz, MPEG-1 and LSF alike */
    return (144000 * bitrate) / sample_rate + info->padding;
}


ERROR_CODE pvmp3_decode_layer2(tPVMP3DecoderExternal *pExt,
                               tmp3dec_file          *pVars,
                               const mp3Header       *info,
                               uint32                computed_crc,
                               uint32                sent_crc)
{
    int32 nch = pVars->num_channels;

    l12_bits br;
    uint32 frame_end;
    ERROR_CODE err = l12_begin(pVars, info, &br, &frame_end);
    if (err != NO_DECODING_ERROR)
    {
        return err;
    }

    const l2_alloc_table *table = &l2_tables[l2_select_table(info, nch)];
    int32 sblimit = table->sblimit;

    /* Subbands at and above bound share one allocation and sample set (intensity stereo) */
    int32 bound = (info->mode == MPG_MD_JOINT_STEREO) ? (4 + (info->mode_ext << 2)) : 32;
    if (bound > sblimit)
    {
        bound = sblimit;
    }

    const l2_quant_class *quant[CHAN][32];   /* NULL: nothing allocated */
    uint8 scfsi[CHAN][32];
    uint8 scalefactor[CHAN][32][3];
    uint32 stride = 0;                       /* bits of one granule, all subbands */
    int32 used = 0;                          /* subbands up to the last allocated one */

    /*
     * Bit allocation and scalefactor selection info; the CRC covers both
     */
    uint32 crc_start = br.pos;
    for (int32 sb = 0; sb < sblimit; sb++)
    {
        const l2_alloc_class *cls = &l2_alloc[table->cls[sb]];
        int32 count = (sb < bound) ? nch : 1;
        for (int32 ch = 0; ch < count; ch++)
        {
            uint32 allocation = l12_get(&br, cls->nbal);
            const l2_quant_class *qc = NULL;
            if (allocation)
            {
                qc = &l2_qc[l2_alloc_qc[cls->row][allocation - 1]];
                stride += qc->group ? qc->bits : 3u * qc->bits;
                used = sb + 1;
            }
            quant[ch][sb] = qc;
        }
        if (sb >= bound)
        {
            quant[1][sb] = quant[0][sb];
        }
    }

    for (int32 sb = 0; sb < used; sb++)
    {
        for (int32 ch = 0; ch < nch; ch++)
        {
            if (quant[ch][sb])
            {
                scfsi[ch][sb] = (uint8)l12_get(&br, 2);
            }
        }
    }

    bool mute = false;
    if (info->error_protection && pExt->crcEnabled)
    {
        l12_crc(br.words, crc_start, br.pos, &computed_crc);
        mute = ((computed_crc & 0xFFFF) != (sent_crc & 0xFFFF));
    }

    /*
     * Scalefactors: up to three per subband, one for each third of the frame
     * (4 granules), shared as scfsi selects
     */
    for (int32 sb = 0; sb < used; sb++)
    {
        for (int32 ch = 0; ch < nch; ch++)
        {
            if (!quant[ch][sb])
            {
                continue;
            }
            uint8 *sf    = scalefactor[ch][sb];
            uint32 share = scfsi[ch][sb];
            uint8 first  = (uint8)l12_get(&br, 6);
            uint8 second = first;
            uint8 third  = first;
            if (share == 0 || share == 3)
            {
                second = (uint8)l12_get(&br, 6);
                third  = second;
            }
            if (share < 2)
            {
                third = (uint8)l12_get(&br, 6);
            }
            sf[0] = first;
            sf[1] = second;
            sf[2] = third;
        }
    }

    if (br.pos + 12 * stride > br.end)
    {
        return l12_drop(pVars);
    }

    /*
     * Samples: 12 granules of 3 steps. Granules 0-5 fill the first 18-step
     * block, 6-11 the second.
     */
    for (int32 block = 0; block < 2; block++)
    {
        uint32 pos = br.pos;
        br.pos += 6 * stride;

        for (int32 sb = 0; sb < used; sb++)
        {
            for (int32 ch = 0; ch < nch; ch++)
            {
                int32 *out = &pvmp3_channel_lines(pVars, ch)[sb * L12_BLOCK_STEPS];
                const l2_quant_class *qc = quant[ch][sb];
                if (!qc)
                {
                    pv_memset(out, 0, L12_BLOCK_STEPS * sizeof(*out));
                    continue;
                }

                /* The scalefactor changes after granules 3 and 7 */
                const uint8 *sf = &scalefactor[ch][sb][block];
                l12_scale_t scale[2];
                scale[0] = l12_scale(qc, qc->group, sf[0]);
                scale[1] = (sf[1] == sf[0]) ? scale[0] : l12_scale(qc, qc->group, sf[1]);
                int32 granules = block ? 2 : 4;
                if (qc->group)
                {
                    l2_dequantize_grouped(out, br.words, pos, stride, qc, scale, granules);
                }
                else if (qc->bits <= 10)
                {
                    l2_dequantize_narrow(out, br.words, pos, stride, qc, scale, granules);
                }
                else
                {
                    l2_dequantize_wide(out, br.words, pos, stride, qc, scale, granules);
                }

                /* Above bound, both channels scale the same codes */
                if (sb < bound || ch == nch - 1)
                {
                    pos += qc->group ? qc->bits : 3u * qc->bits;
                }
            }
        }

        if (pVars->synthChannels < nch)
        {
            pvmp3_downmix(pvmp3_channel_lines(pVars, 0), pvmp3_channel_lines(pVars, 1),
                          used * L12_BLOCK_STEPS);
        }

        for (int32 ch = 0; ch < pVars->synthChannels; ch++)
        {
            pv_memset(&pvmp3_channel_lines(pVars, ch)[used * L12_BLOCK_STEPS],
                      0,
                      (SUBBANDS_NUMBER - used) * L12_BLOCK_STEPS * sizeof(int32));
            if (block == 0)
            {
                /*
                 * First block complete: equalize it into circ_buffer, which frees
                 * work_buf_int32 for the second block (as for Layer III granule 0)
                 */
                pvmp3_poly_phase_synthesis_start(&pVars->perChan[ch], pExt->equalizerType,
                                                 L12_BLOCK_STEPS);
            }
        }
    }

    return l12_end(pVars, frame_end, mute);
}


ERROR_CODE pvmp3_decode_layer1(tPVMP3DecoderExternal *pExt,
                               tmp3dec_file          *pVars,
                               const mp3Header       *info,
                               uint32                computed_crc,
                               uint32                sent_crc)
{
    int32 nch = pVars->num_channels;

    l12_bits br;
    uint32 frame_end;
    ERROR_CODE err = l12_begin(pVars, info, &br, &frame_end);
    if (err != NO_DECODING_ERROR)
    {
        return err;
    }

    /* Subbands at and above bound share one allocation and sample set (intensity stereo) */
    int32 bound = (info->mode == MPG_MD_JOINT_STEREO) ? (4 + (info->mode_ext << 2)) : 32;

    uint8 bits[CHAN][32];                    /* bits per sample, 0: nothing allocated */
    uint8 scalefactor[CHAN][32];
    uint32 stride = 0;                       /* bits of one time step, all subbands */

    /*
     * Bit allocation, 4 bits per subband; the CRC covers it. Allocation n
     * codes each sample in n + 1 bits; 15 is forbidden.
     */
    uint32 crc_start = br.pos;
    for (int32 sb = 0; sb < SUBBANDS_NUMBER; sb++)
    {
        int32 count = (sb < bound) ? nch : 1;
        for (int32 ch = 0; ch < count; ch++)
        {
            uint32 allocation = l12_get(&br, 4);
            if (allocation == 15)
            {
                /* Corrupt frame: drop it like an over-allocated one */
                return l12_drop(pVars);
            }
            bits[ch][sb] = (uint8)(allocation ? allocation + 1 : 0);
            stride += bits[ch][sb];
        }
        if (sb >= bound)
        {
            bits[1][sb] = bits[0][sb];
        }
    }

    bool mute = false;
    if (info->error_protection && pExt->crcEnabled)
    {
        l12_crc(br.words, crc_start, br.pos, &computed_crc);
        mute = ((computed_crc & 0xFFFF) != (sent_crc & 0xFFFF));
    }

    for (int32 sb = 0; sb < SUBBANDS_NUMBER; sb++)
    {
        for (int32 ch = 0; ch < nch; ch++)
        {
            if (bits[ch][sb])
            {
                scalefactor[ch][sb] = (uint8)l12_get(&br, 6);
            }
        }
    }

    if (br.pos + 12 * stride > br.end)
    {
        return l12_drop(pVars);
    }

    /*
     * Samples: 12 time steps, one block, in the first 12 step slots
     */
    uint32 pos = br.pos;
    for (int32 sb = 0; sb < SUBBANDS_NUMBER; sb++)
    {
        for (int32 ch = 0; ch < nch; ch++)
        {
            int32 *out = &pvmp3_channel_lines(pVars, ch)[sb * L12_BLOCK_STEPS];
            uint32 nb = bits[ch][sb];
            if (!nb)
            {
                pv_memset(out, 0, 12 * sizeof(*out));
                continue;
            }

            /*
             * nb bits are a (2^nb - 1)-level quantizer with the same levels as
             * a Layer II class: 3 levels is l2_qc[0], 7 is [2], and 2^k - 1 for
             * k >= 4 is [k]. Layer I never groups samples.
             */
            const l2_quant_class *qc = &l2_qc[(nb == 2) ? 0 : (nb == 3) ? 2 : nb];
            l1_dequantize(out, br.words, pos, stride, nb, l12_scale(qc, 0, scalefactor[ch][sb]));

            /* Above bound, both channels scale the same codes */
            if (sb < bound || ch == nch - 1)
            {
                pos += nb;
            }
        }
    }

    if (pVars->synthChannels < nch)
    {
        pvmp3_downmix(pvmp3_channel_lines(pVars, 0), pvmp3_channel_lines(pVars, 1),
                      SUBBANDS_NUMBER * L12_BLOCK_STEPS);
    }

    for (int32 ch = 0; ch < pVars->synthChannels; ch++)
    {
        pvmp3_poly_phase_synthesis_start(&pVars->perChan[ch], pExt->equalizerType, 12);
    }

    return l12_end(pVars, frame_end, mute);
}

#endif /* MICRO_MP3_LAYER12 */
