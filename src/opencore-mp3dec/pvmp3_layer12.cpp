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
#include "pvmp3_crc.h"
#include "pvmp3_decode_header.h"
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
 * are illegal and clamped to the top level (l12_level()); unclamped, they reach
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
 * Bounded MSB-first bit reader over one frame. Unlike getNbits() it never
 * reads past the frame: a read that would run off the end returns zeros and
 * sets overrun. An over-allocated frame (its fields claim more bits than the
 * frame holds) is corrupt, and the caller drops it.
 */
typedef struct
{
    const uint8 *data;
    uint32      pos;     /* bit position */
    uint32      end;     /* bit length */
    bool        overrun; /* a read ran past the end */
} l2_bits;

static inline uint32 l2_get(l2_bits *br, uint32 n)
{
    uint32 value = 0;

    if (br->pos + n > br->end)
    {
        br->pos     = br->end;
        br->overrun = true;
        return 0;
    }

    while (n > 0)
    {
        uint32 byte  = br->pos >> 3;
        uint32 off   = br->pos & 7;
        uint32 avail = 8 - off;
        uint32 take  = (n < avail) ? n : avail;
        uint32 bits  = ((uint32)br->data[byte] >> (avail - take)) & ((1u << take) - 1);

        value    = (value << take) | bits;
        br->pos += take;
        n       -= take;
    }

    return value;
}

/* Bit allocation table for the frame (ISO/IEC 11172-3 Table B.2 selection) */
static int32 l2_select_table(const mp3Header *info, int32 num_channels)
{
    if (info->version_x != MPEG_1)
    {
        return 4;
    }

    /*
     * The table follows the bitrate per channel. A free-format frame's bitrate
     * is not in the bitrate table; it comes from the frame's length.
     */
    int32 rate = (info->bitrate_index == 0) ? pvmp3_free_format_bitrate(info) :
                 l12_bitrate[1][0][info->bitrate_index];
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
 * n-level quantizer is the value (2k - (n-1)) / n, times the scalefactor. The
 * decoder splits it into the integer level 2k - (n-1), from the bitstream, and
 * scalefactor / n, formed once per subband and scalefactor (l12_scale).
 */

/* scalefactor / n in Q(L12_SAMPLE_Q): mul * 2^-shift, mul in [2^30, 2^31) */
typedef struct
{
    int32 mul;
    int32 shift;
} l12_scale_t;

/* Level 2k - (n-1) of code k, with codes outside the n levels clamped */
static inline int32 l12_level(uint32 code, uint32 levels)
{
    if (code >= levels)
    {
        code = levels - 1;
    }
    return 2 * (int32)code - ((int32)levels - 1);
}

/* level * scale, rounded: one 32x32 -> 64-bit multiply */
static inline int32 l12_apply(int32 level, l12_scale_t scale)
{
    int64 v = (int64)level * scale.mul;
    return (int32)((v + ((int64)1 << (scale.shift - 1))) >> scale.shift);
}

static inline l12_scale_t l12_scale(uint32 levels_inv, uint32 sf_index)
{
    /*
     * mant (Q31) * inv_levels (Q32) is (sf / n) * 2^(sf_index/3) / 2 in Q63,
     * so sf / n = prod * 2^-(62 + sf_index/3), and in Q(L12_SAMPLE_Q) it is
     * prod * 2^-(62 - L12_SAMPLE_Q + sf_index/3). Normalize prod to 31 bits
     * for the multiplier: prod is in [2^46, 2^62) for every level count, so
     * the shift is in [7, 43].
     */
    uint64 prod = (uint64)l2_sf_mant[sf_index % 3] * levels_inv;
    int32 drop = 0;
    while ((prod >> drop) >= ((uint64)1 << 31))
    {
        drop++;
    }
    uint64 mul = (drop > 0) ? ((prod + ((uint64)1 << (drop - 1))) >> drop) : prod;
    if (mul >= ((uint64)1 << 31))
    {
        /* rounding carried into bit 31 */
        mul >>= 1;
        drop++;
    }
    l12_scale_t scale;
    scale.mul   = (int32)mul;
    scale.shift = (62 - L12_SAMPLE_Q) + (int32)(sf_index / 3) - drop;
    return scale;
}

/*
 * Read the levels of three samples of one subband (Layer II): one grouped
 * codeword, or three separate codes
 */
static inline void l2_read_levels(l2_bits *br,
                                  const l2_quant_class *qc,
                                  int32 level[3])
{
    if (qc->group)
    {
        uint32 c = l2_get(br, qc->bits);
        level[0] = l12_level(c % qc->levels, qc->levels);
        c /= qc->levels;
        level[1] = l12_level(c % qc->levels, qc->levels);
        c /= qc->levels;
        level[2] = l12_level(c, qc->levels);
    }
    else
    {
        level[0] = l12_level(l2_get(br, qc->bits), qc->levels);
        level[1] = l12_level(l2_get(br, qc->bits), qc->levels);
        level[2] = l12_level(l2_get(br, qc->bits), qc->levels);
    }
}

/*
 * Set up a bit reader over the frame that starts with the header just read
 * (and its CRC word), positioned after them, and set frame_end to the input
 * byte just past the frame. Fails if the frame has no fixed length or is not
 * all present.
 */
static ERROR_CODE l12_begin(tmp3dec_file *pVars, const mp3Header *info,
                            l2_bits *br, uint32 *frame_end)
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

    br->data    = pVars->inputStream.pBuffer + frame_start;
    br->pos     = header_bits;
    br->end     = (uint32)frame_length << 3;
    br->overrun = false;
    *frame_end  = frame_start + (uint32)frame_length;
    return NO_DECODING_ERROR;
}

/*
 * Finish a frame: drop it if its fields ran past its end, silence it on a CRC
 * mismatch, and move the input past it (skipping ancillary data and any
 * multichannel extension).
 */
static ERROR_CODE l12_end(tmp3dec_file *pVars, const l2_bits *br,
                          uint32 frame_end, bool mute)
{
    if (br->overrun)
    {
        /*
         * The frame's fields need more bits than it holds. Drop it: nothing
         * is output, and the filterbank restarts from silence so the next
         * frame does not overlap with this one's partial samples.
         */
        for (int32 ch = 0; ch < CHAN; ch++)
        {
            tmp3dec_chan *pCh = &pVars->perChan[ch];
            pv_memset(pCh->circ_buffer, 0, sizeof(pCh->circ_buffer));
        }
        return SIDE_INFO_ERROR;
    }

    if (mute)
    {
        /*
         * CRC mismatch: the frame's allocation and scalefactors cannot be
         * trusted. Output silence and clear the filterbank history, as the
         * Layer III path does for a bad frame.
         */
        for (int32 ch = 0; ch < CHAN; ch++)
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
    if (info->bitrate_index == 0)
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

    l2_bits br;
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

    uint8 allocation[CHAN][32];
    uint8 scfsi[CHAN][32];
    uint8 scalefactor[CHAN][32][3];

    pv_memset(allocation, 0, sizeof(allocation));

    /*
     * Bit allocation and scalefactor selection info; the CRC covers both
     */
    for (int32 sb = 0; sb < sblimit; sb++)
    {
        uint32 nbal = l2_alloc[table->cls[sb]].nbal;
        if (sb < bound)
        {
            for (int32 ch = 0; ch < nch; ch++)
            {
                allocation[ch][sb] = (uint8)l2_get(&br, nbal);
                calculate_crc(allocation[ch][sb], nbal, &computed_crc);
            }
        }
        else
        {
            allocation[0][sb] = (uint8)l2_get(&br, nbal);
            allocation[1][sb] = allocation[0][sb];
            calculate_crc(allocation[0][sb], nbal, &computed_crc);
        }
    }

    for (int32 sb = 0; sb < sblimit; sb++)
    {
        for (int32 ch = 0; ch < nch; ch++)
        {
            if (allocation[ch][sb])
            {
                scfsi[ch][sb] = (uint8)l2_get(&br, 2);
                calculate_crc(scfsi[ch][sb], 2, &computed_crc);
            }
        }
    }

    bool mute = info->error_protection && pExt->crcEnabled &&
                ((computed_crc & 0xFFFF) != (sent_crc & 0xFFFF));

    /*
     * Scalefactors: up to three per subband, one for each third of the frame
     * (4 granules), shared as scfsi selects
     */
    for (int32 sb = 0; sb < sblimit; sb++)
    {
        for (int32 ch = 0; ch < nch; ch++)
        {
            if (!allocation[ch][sb])
            {
                continue;
            }
            uint8 *sf = scalefactor[ch][sb];
            switch (scfsi[ch][sb])
            {
                case 0:
                    sf[0] = (uint8)l2_get(&br, 6);
                    sf[1] = (uint8)l2_get(&br, 6);
                    sf[2] = (uint8)l2_get(&br, 6);
                    break;
                case 1:
                    sf[0] = (uint8)l2_get(&br, 6);
                    sf[1] = sf[0];
                    sf[2] = (uint8)l2_get(&br, 6);
                    break;
                case 2:
                    sf[0] = (uint8)l2_get(&br, 6);
                    sf[1] = sf[0];
                    sf[2] = sf[0];
                    break;
                default: /* 3 */
                    sf[0] = (uint8)l2_get(&br, 6);
                    sf[1] = (uint8)l2_get(&br, 6);
                    sf[2] = sf[1];
                    break;
            }
        }
    }

    /*
     * Samples: 12 granules of 3 steps. Granules 0-5 fill the first 18-step
     * block, 6-11 the second.
     */
    l12_scale_t scale[CHAN][32];
    int32 level[3];

    for (int32 gr = 0; gr < 12; gr++)
    {
        int32 t = (gr % 6) * 3;   /* first step of the granule within its block */

        if (gr == 6)
        {
            /*
             * First block complete: equalize it into circ_buffer, which frees
             * work_buf_int32 for the second block (as for Layer III granule 0)
             */
            for (int32 ch = 0; ch < nch; ch++)
            {
                pvmp3_poly_phase_synthesis_start(&pVars->perChan[ch],
                                                 pExt->equalizerType);
            }
        }

        if ((gr & 3) == 0)
        {
            /* new scalefactor for each third of the frame */
            int32 part = gr >> 2;
            for (int32 sb = 0; sb < sblimit; sb++)
            {
                for (int32 ch = 0; ch < nch; ch++)
                {
                    if (allocation[ch][sb])
                    {
                        const l2_quant_class *qc =
                            &l2_qc[l2_alloc_qc[l2_alloc[table->cls[sb]].row][allocation[ch][sb] - 1]];
                        scale[ch][sb] = l12_scale(qc->inv_levels, scalefactor[ch][sb][part]);
                    }
                }
            }
        }

        for (int32 sb = 0; sb < sblimit; sb++)
        {
            const uint8 *row = l2_alloc_qc[l2_alloc[table->cls[sb]].row];

            if (sb < bound)
            {
                for (int32 ch = 0; ch < nch; ch++)
                {
                    int32 *out = &pVars->perChan[ch].work_buf_int32[sb * L12_BLOCK_STEPS + t];
                    if (allocation[ch][sb])
                    {
                        l2_read_levels(&br, &l2_qc[row[allocation[ch][sb] - 1]], level);
                        out[0] = l12_apply(level[0], scale[ch][sb]);
                        out[1] = l12_apply(level[1], scale[ch][sb]);
                        out[2] = l12_apply(level[2], scale[ch][sb]);
                    }
                    else
                    {
                        out[0] = out[1] = out[2] = 0;
                    }
                }
            }
            else
            {
                /* one sample set, scaled by each channel's own scalefactor */
                if (allocation[0][sb])
                {
                    l2_read_levels(&br, &l2_qc[row[allocation[0][sb] - 1]], level);
                }
                for (int32 ch = 0; ch < nch; ch++)
                {
                    int32 *out = &pVars->perChan[ch].work_buf_int32[sb * L12_BLOCK_STEPS + t];
                    for (int32 s = 0; s < 3; s++)
                    {
                        out[s] = allocation[0][sb] ? l12_apply(level[s], scale[ch][sb]) : 0;
                    }
                }
            }
        }

        for (int32 sb = sblimit; sb < SUBBANDS_NUMBER; sb++)
        {
            for (int32 ch = 0; ch < nch; ch++)
            {
                int32 *out = &pVars->perChan[ch].work_buf_int32[sb * L12_BLOCK_STEPS + t];
                out[0] = out[1] = out[2] = 0;
            }
        }
    }

    return l12_end(pVars, &br, frame_end, mute);
}



ERROR_CODE pvmp3_decode_layer1(tPVMP3DecoderExternal *pExt,
                               tmp3dec_file          *pVars,
                               const mp3Header       *info,
                               uint32                computed_crc,
                               uint32                sent_crc)
{
    int32 nch = pVars->num_channels;

    l2_bits br;
    uint32 frame_end;
    ERROR_CODE err = l12_begin(pVars, info, &br, &frame_end);
    if (err != NO_DECODING_ERROR)
    {
        return err;
    }

    /* Subbands at and above bound share one allocation and sample set (intensity stereo) */
    int32 bound = (info->mode == MPG_MD_JOINT_STEREO) ? (4 + (info->mode_ext << 2)) : 32;

    uint8 allocation[CHAN][32];
    uint8 scalefactor[CHAN][32];

    /*
     * Bit allocation, 4 bits per subband; the CRC covers it. Allocation n
     * codes each sample in n + 1 bits; 15 is forbidden.
     */
    bool bad_allocation = false;
    for (int32 sb = 0; sb < SUBBANDS_NUMBER; sb++)
    {
        int32 count = (sb < bound) ? nch : 1;
        for (int32 ch = 0; ch < count; ch++)
        {
            allocation[ch][sb] = (uint8)l2_get(&br, 4);
            calculate_crc(allocation[ch][sb], 4, &computed_crc);
            bad_allocation |= (allocation[ch][sb] == 15);
        }
        if (sb >= bound)
        {
            allocation[1][sb] = allocation[0][sb];
        }
    }

    if (bad_allocation)
    {
        /* Corrupt frame: drop it like an over-allocated one */
        br.overrun = true;
        return l12_end(pVars, &br, frame_end, false);
    }

    bool mute = info->error_protection && pExt->crcEnabled &&
                ((computed_crc & 0xFFFF) != (sent_crc & 0xFFFF));

    for (int32 sb = 0; sb < SUBBANDS_NUMBER; sb++)
    {
        for (int32 ch = 0; ch < nch; ch++)
        {
            if (allocation[ch][sb])
            {
                scalefactor[ch][sb] = (uint8)l2_get(&br, 6);
            }
        }
    }

    /*
     * An allocation of n codes each sample in nb = n + 1 bits, a (2^nb - 1)-
     * level quantizer with the same levels as a Layer II class: 3 levels is
     * l2_qc[0], 7 is [2], and 2^k - 1 for k >= 4 is [k]. Layer I never groups
     * samples, so each is read in nb bits.
     */
    l12_scale_t scale[CHAN][32];
    uint32 levels[CHAN][32];
    for (int32 sb = 0; sb < SUBBANDS_NUMBER; sb++)
    {
        for (int32 ch = 0; ch < nch; ch++)
        {
            int32 a = allocation[ch][sb];
            if (a)
            {
                int32 nb = a + 1;
                const l2_quant_class *q = &l2_qc[(nb == 2) ? 0 : (nb == 3) ? 2 : nb];
                levels[ch][sb] = q->levels;
                scale[ch][sb]  = l12_scale(q->inv_levels, scalefactor[ch][sb]);
            }
        }
    }

    /* Samples: 12 time steps, one block, in the first 12 step slots */
    for (int32 t = 0; t < 12; t++)
    {
        for (int32 sb = 0; sb < SUBBANDS_NUMBER; sb++)
        {
            if (sb < bound)
            {
                for (int32 ch = 0; ch < nch; ch++)
                {
                    int32 value = 0;
                    if (allocation[ch][sb])
                    {
                        uint32 code = l2_get(&br, allocation[ch][sb] + 1u);
                        value = l12_apply(l12_level(code, levels[ch][sb]), scale[ch][sb]);
                    }
                    pVars->perChan[ch].work_buf_int32[sb * L12_BLOCK_STEPS + t] = value;
                }
            }
            else
            {
                /* one sample, scaled by each channel's own scalefactor */
                int32 level = 0;
                if (allocation[0][sb])
                {
                    uint32 code = l2_get(&br, allocation[0][sb] + 1u);
                    level = l12_level(code, levels[0][sb]);
                }
                for (int32 ch = 0; ch < nch; ch++)
                {
                    int32 value = 0;
                    if (allocation[0][sb])
                    {
                        value = l12_apply(level, scale[ch][sb]);
                    }
                    pVars->perChan[ch].work_buf_int32[sb * L12_BLOCK_STEPS + t] = value;
                }
            }
        }
    }

    /*
     * Equalize the block into circ_buffer. The equalizer copies all 18 step
     * slots; slots 12-17 land below the 12 real steps, where the synthesis
     * never reads (see pvmp3_poly_phase_synthesis_finish()). Zero them first
     * so the equalizer never reads stale or uninitialized work_buf_int32.
     */
    for (int32 ch = 0; ch < nch; ch++)
    {
        int32 *work = pVars->perChan[ch].work_buf_int32;
        for (int32 sb = 0; sb < SUBBANDS_NUMBER; sb++)
        {
            pv_memset((void*)&work[sb * L12_BLOCK_STEPS + 12],
                      0,
                      (L12_BLOCK_STEPS - 12) * sizeof(work[0]));
        }
        pvmp3_poly_phase_synthesis_start(&pVars->perChan[ch], pExt->equalizerType);
    }

    return l12_end(pVars, &br, frame_end, mute);
}

#endif /* MICRO_MP3_LAYER12 */
