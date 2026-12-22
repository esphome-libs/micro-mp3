/* ------------------------------------------------------------------
 * Copyright (C) 1998-2009 PacketVideo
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
 * -------------------------------------------------------------------
 */

/*
------------------------------------------------------------------------------

   PacketVideo Corp.
   MP3 Decoder Library

   Filename: pvmp3_huffman_decoding.cpp

 Funtions:
    pvmp3_huffman_quad_decoding
    pvmp3_huffman_pair_decoding
    pvmp3_huffman_pair_decoding_linbits

     Date: 09/21/2007

------------------------------------------------------------------------------
 REVISION HISTORY


 Description:

------------------------------------------------------------------------------
 INPUT AND OUTPUT DEFINITIONS

 Inputs:
    int32 is[],
    granuleInfo  *grInfo,    information for the given channel and granule
    tmp3dec_file   *pVars,   decoder state structure
    int32 part2_start,       index to beginning of part 2 data
    mp3Header *info          mp3 header info

 Outputs:
    int32 is[],              uncompressed data

  Return:
     non zero frequency lines

------------------------------------------------------------------------------
 FUNCTION DESCRIPTION

   These functions are used to decode huffman codewords from the input
   bitstream using combined binary search and look-up table approach.

------------------------------------------------------------------------------
 REQUIREMENTS


------------------------------------------------------------------------------
 REFERENCES
 [1] ISO MPEG Audio Subgroup Software Simulation Group (1996)
     ISO 13818-3 MPEG-2 Audio Decoder - Lower Sampling Frequency Extension


------------------------------------------------------------------------------
 PSEUDO-CODE

------------------------------------------------------------------------------
*/


/*----------------------------------------------------------------------------
; INCLUDES
----------------------------------------------------------------------------*/
#include "pv_mp3_huffman.h"
#include "pvmp3_getbits.h"
#include "s_mp3bits.h"
#include "mp3_mem_funcs.h"
#include "pvmp3_tables.h"
#include <stddef.h>


/*----------------------------------------------------------------------------
; MACROS
; Define module specific macros here
----------------------------------------------------------------------------*/


/*----------------------------------------------------------------------------
; DEFINES
; Include all pre-processor statements here. Include conditional
; compile variables also.
----------------------------------------------------------------------------*/


/*----------------------------------------------------------------------------
; LOCAL FUNCTION DEFINITIONS
; Function Prototype declaration
----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------
; LOCAL STORE/BUFFER/POINTER DEFINITIONS
; Variable declaration - defined here and used outside this module
----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------
; EXTERNAL FUNCTION REFERENCES
; Declare functions defined elsewhere and referenced in this module
----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------
; EXTERNAL GLOBAL STORE/BUFFER/POINTER REFERENCES
; Declare variables used in this module but defined elsewhere
----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------
; FUNCTION CODE
----------------------------------------------------------------------------*/

/*
 * microMP3 CHANGE: upstream decoded each codeword through a function pointer
 * per table (pvmp3_decode_huff_cw.cpp) and read every codeword, sign and
 * linbits field byte by byte through tmp3Bits. Here the reader's state lives in
 * local variables, one 32-bit window serves a codeword and its signs, and all
 * tables share one lookup format (see pvmp3_tables.cpp). The decoded values and
 * the bits consumed are the same for any input, valid or not.
 */
typedef struct
{
    const uint16 *table;
    uint8 shift;                /* 32 - bits indexing the first level */
    uint8 linbits;
} huffDecoder;

/* Tables 0, 4 and 14 hold no codewords: every value is zero and takes no bits */
static const uint16 huffTable_none[2] = {0, 0};

static const huffDecoder huffDecoders[34] =
{
    {huffTable_none, 31, 0}, {huffTable_1, 29, 0},    {huffTable_2, 27, 0},
    {huffTable_3, 27, 0},    {huffTable_none, 31, 0}, {huffTable_5, 29, 0},
    {huffTable_6, 27, 0},    {huffTable_7, 27, 0},    {huffTable_8, 28, 0},
    {huffTable_9, 26, 0},    {huffTable_10, 28, 0},   {huffTable_11, 27, 0},
    {huffTable_12, 25, 0},   {huffTable_13, 28, 0},   {huffTable_none, 31, 0},
    {huffTable_15, 25, 0},   {huffTable_16, 26, 1},   {huffTable_16, 26, 2},
    {huffTable_16, 26, 3},   {huffTable_16, 26, 4},   {huffTable_16, 26, 6},
    {huffTable_16, 26, 8},   {huffTable_16, 26, 10},  {huffTable_16, 26, 13},
    {huffTable_24, 24, 4},   {huffTable_24, 24, 5},   {huffTable_24, 24, 6},
    {huffTable_24, 24, 7},   {huffTable_24, 24, 8},   {huffTable_24, 24, 9},
    {huffTable_24, 24, 11},  {huffTable_24, 24, 13},  {huffTable_32, 26, 0},
    {huffTable_33, 28, 0}
};

/* ring_word() loads whole words from the ring */
static_assert(offsetof(tmp3dec_file, mainDataBuffer) % 4 == 0, "mainDataBuffer must be 4-byte aligned");

/*
 * Reader over the main-data ring: hi and lo hold two consecutive 32-bit words
 * of the stream, and the next bit to read is bit `pos` of hi, counted from its
 * top (0..31). A window can be read at any time, and reading up to 32 bits
 * needs one refill afterwards.
 */
typedef struct
{
    const uint8 *ring;          /* BUFSIZE bytes, 4-byte aligned */
    uint32 word;                /* stream index of the word after lo */
    uint32 hi;
    uint32 lo;
    uint32 pos;
} bitWindow;

MP3_GETBITS_INLINE uint32 ring_word(const uint8 *ring, uint32 word)
{
    const uint8 *p = ring + module(word << 2, BUFSIZE);
#if defined(__GNUC__) && defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    uint32 v;
    __builtin_memcpy(&v, __builtin_assume_aligned(p, 4), 4);
#if defined(__XTENSA__)
    /* GCC calls __bswapsi2() at -Os; this is the sequence it inlines at -O2 */
    uint32 t;
    __asm__("ssai 8\n\tsrli %1, %0, 16\n\tsrc %1, %1, %0\n\tsrc %1, %1, %1\n\tsrc %0, %0, %1"
            : "+r"(v), "=&r"(t));
    return v;
#else
    return __builtin_bswap32(v);
#endif
#else
    return ((uint32)p[0] << 24) | ((uint32)p[1] << 16) | ((uint32)p[2] << 8) | p[3];
#endif
}

/* The next 32 bits: bits pos.. of hi, then the first ones of lo */
MP3_GETBITS_INLINE uint32 window_peek(uint32 hi, uint32 lo, uint32 pos)
{
#if defined(__XTENSA__)
    uint32 w;
    __asm__("ssl %3\n\tsrc %0, %1, %2" : "=r"(w) : "r"(hi), "r"(lo), "r"(pos));
    return w;
#else
    return (hi << pos) | ((lo >> 1) >> (31 - pos));
#endif
}

#define WINDOW_REFILL(ring, word, hi, lo, pos)  \
    if (MP3_RARE((pos) >= 32))                  \
    {                                           \
        (pos) -= 32;                            \
        (hi) = (lo);                            \
        (lo) = ring_word((ring), (word)++);     \
    }

/* Take a value's sign bit from the top of window w */
#define WINDOW_SIGN(v, w, pos)                  \
    {                                           \
        if ((int32)(w) < 0)                     \
        {                                       \
            (v) = -(v);                         \
        }                                       \
        (w) <<= 1;                              \
        (pos)++;                                \
    }

/* Follow the links of a codeword longer than the first level */
MP3_GETBITS_INLINE uint32 huffman_next_levels(const huffDecoder *h, uint32 entry, uint32 w)
{
    w <<= 32 - h->shift;
    do
    {
        uint32 bits = (entry >> 12) & 7;
        entry = h->table[(entry & 0xFFF) + (w >> (32 - bits))];
        w <<= bits;
    }
    while (entry & 0x8000);
    return entry;
}

/* One value of a pair with linbits: x or y, its linbits if 15, its sign */
MP3_GETBITS_INLINE int32 huffman_linbits_value(int32 v, uint32 linbits, uint32 *w, uint32 *pos)
{
    if (v == 15)
    {
        v += (int32)(*w >> (32 - linbits));
        *w <<= linbits;
        *pos += linbits;
    }
    if (v)
    {
        WINDOW_SIGN(v, *w, *pos);
    }
    return v;
}

/* Decode the big-values pairs in is[0..end) with table h */
static MP3_NOINLINE void huffman_decode_pairs(const huffDecoder *h, int32 *is, int32 *end,
                                              bitWindow *bits)
{
    const uint16 *table = h->table;
    uint32 shift = h->shift;
    uint32 hi = bits->hi;
    uint32 lo = bits->lo;
    uint32 pos = bits->pos;

    if (is >= end)
    {
        return;
    }

    do
    {
        uint32 w = window_peek(hi, lo, pos);
        uint32 entry = table[w >> shift];
        int32 x;
        int32 y;

        if (MP3_RARE(entry >= 0x2000))
        {
            if (entry & 0x8000)
            {
                entry = huffman_next_levels(h, entry, w);
            }
            if (entry & 0x2000)
            {
                /* at most 17 bits, then at most 2 * (13 + 1) */
                pos += (entry >> 8) & 0x1F;
                WINDOW_REFILL(bits->ring, bits->word, hi, lo, pos);
                w = window_peek(hi, lo, pos);
                is[0] = huffman_linbits_value((entry >> 4) & 0xF, h->linbits, &w, &pos);
                is[1] = huffman_linbits_value(entry & 0xF, h->linbits, &w, &pos);
                is += 2;
                WINDOW_REFILL(bits->ring, bits->word, hi, lo, pos);
                continue;
            }
        }

        /* at most 19 bits and two signs */
        w <<= entry >> 8;
        pos += entry >> 8;
        x = (entry >> 4) & 0xF;
        if (x)
        {
            WINDOW_SIGN(x, w, pos);
        }
        y = entry & 0xF;
        if (y)
        {
            WINDOW_SIGN(y, w, pos);
        }
        is[0] = x;
        is[1] = y;
        is += 2;
        WINDOW_REFILL(bits->ring, bits->word, hi, lo, pos);
    }
    while (is < end);

    bits->hi = hi;
    bits->lo = lo;
    bits->pos = pos;
}

/*
 * Decode count1 quads (values of -1, 0 and 1) from is[i] on, while bits are
 * left and a whole quad fits. Returns the index after the last quad; *bitsLeft
 * goes negative when the last one ran past the end of the granule's data.
 */
static MP3_NOINLINE int32 huffman_decode_quads(const huffDecoder *h, int32 *is, int32 i,
                                               int32 *bitsLeft, bitWindow *bits)
{
    const uint16 *table = h->table;
    uint32 shift = h->shift;
    uint32 hi = bits->hi;
    uint32 lo = bits->lo;
    uint32 pos = bits->pos;
    int32 left = *bitsLeft;
    int32 *out = &is[i];
    int32 *last = &is[FILTERBANK_BANDS*SUBBANDS_NUMBER - 4];

    while (left > 0 && out <= last)
    {
        uint32 w = window_peek(hi, lo, pos);
        uint32 entry = table[w >> shift];
        uint32 start = pos;
        int32 v = (entry >> 3) & 1;
        int32 u = (entry >> 2) & 1;
        int32 x = (entry >> 1) & 1;
        int32 y = entry & 1;

        w <<= entry >> 8;
        pos += entry >> 8;
        if (entry & 0xF)
        {
            if (v)
            {
                WINDOW_SIGN(v, w, pos);
            }
            if (u)
            {
                WINDOW_SIGN(u, w, pos);
            }
            if (x)
            {
                WINDOW_SIGN(x, w, pos);
            }
            if (y)
            {
                WINDOW_SIGN(y, w, pos);
            }
        }
        out[0] = v;
        out[1] = u;
        out[2] = x;
        out[3] = y;
        out += 4;
        left -= (int32)(pos - start);
        WINDOW_REFILL(bits->ring, bits->word, hi, lo, pos);
    }

    *bitsLeft = left;
    return (int32)(out - is);
}

int32 pvmp3_huffman_parsing(int32 is[SUBBANDS_NUMBER*FILTERBANK_BANDS],
                            granuleInfo *grInfo,
                            tmp3dec_file   *pVars,
                            int32 part2_start,
                            mp3Header *info)


{
    int32 i;
    int32 region1Start;
    int32 region2Start;
    int32 sfreq;
    uint32 grBits;
    int32 bitsLeft;
    bitWindow bits;

    tmp3Bits *pMainData = &pVars->mainDataStream;


    /*int32 bt = (*si).ch[ch].gr[gr].window_switching_flag && ((*si).ch[ch].gr[gr].block_type == 2);*/

    sfreq = info->sampling_frequency + info->version_x + (info->version_x << 1);

    /* Find region boundary for short block case. */


    if ((grInfo->window_switching_flag) && (grInfo->block_type == 2))
    {
        if (info->version_x == MPEG_1)
        {
            /* Region2. */
            region1Start = 12;
        }
        else
        {
            /* Region2. */
            i = grInfo->region0_count + 1;
            region1Start = mp3_sfBandIndex[sfreq].s[i/3];
        }

        region1Start += region1Start << 1;
        region2Start = 576; /* No Region2 for short block case. */
    }
    else
    {          /* Find region boundary for long block case. */
        /*
         * microMP3 FIX: clamp the scale factor band indices to the 23-entry
         * table. region0_count is 4 bits (0..15) and region1_count is 3 bits
         * (0..7) in the side-info bitstream, so i and i+region1_count+1 can
         * reach 16 and 24 respectively -- both out of bounds for
         * mp3_sfBandIndex[sfreq].l[23]. A spec-compliant stream never exceeds
         * 22, but an adversarial stream does, producing an out-of-bounds
         * read. Found by UBSan fuzzing.
         */
        i = grInfo->region0_count + 1;
        if (i > 22)
        {
            i = 22;
        }
        int32 r2i = (int32)i + (int32)grInfo->region1_count + 1;
        if (r2i > 22)
        {
            r2i = 22;
        }
        region1Start = mp3_sfBandIndex[sfreq].l[i];
        region2Start = mp3_sfBandIndex[sfreq].l[r2i];
    }

    /* Read bigvalues area. */


    if (grInfo->big_values > (FILTERBANK_BANDS*SUBBANDS_NUMBER >> 1))
    {
        grInfo->big_values = (FILTERBANK_BANDS * SUBBANDS_NUMBER >> 1);
    }

    int32 bigValuesEnd = (int32)(grInfo->big_values << 1);

    bits.ring = pMainData->pBuffer;
    bits.word = pMainData->usedBits >> 5;
    bits.pos  = pMainData->usedBits & 31;
    bits.hi   = ring_word(bits.ring, bits.word);
    bits.lo   = ring_word(bits.ring, bits.word + 1);
    bits.word += 2;

    /* big_values ends regions 1 and 2 early when it falls inside them */
    if (region1Start > bigValuesEnd)
    {
        region1Start = bigValuesEnd;
    }
    if (region2Start > bigValuesEnd)
    {
        region2Start = bigValuesEnd;
    }
    huffman_decode_pairs(&huffDecoders[grInfo->table_select[0]], is, &is[region1Start], &bits);
    huffman_decode_pairs(&huffDecoders[grInfo->table_select[1]], &is[region1Start], &is[region2Start], &bits);
    huffman_decode_pairs(&huffDecoders[grInfo->table_select[2]], &is[region2Start], &is[bigValuesEnd], &bits);

    /* Read count1 area. */
    grBits   = part2_start + grInfo->part2_3_length;
    bitsLeft = (int32)(grBits - (((bits.word - 2) << 5) + bits.pos));

    /*
     * microMP3 FIX: a quad is decoded only when all four of its lines fit in
     * is[576]. Upstream's last decode ran for any i < 576, so with i == 574
     * (big_values can leave i at an even non-multiple of 4) a malformed stream
     * wrote two values past work_buf_int32[] into the adjacent circ_buffer.
     */
    i = huffman_decode_quads(&huffDecoders[grInfo->count1table_select + 32], is, bigValuesEnd,
                             &bitsLeft, &bits);

    if (bitsLeft < 0)
    {
        i -= 4;

        if (i < 0 || i > FILTERBANK_BANDS*SUBBANDS_NUMBER - 4)
        {
            /* illegal parameters may cause invalid access, set i to 0 */
            i = 0;
        }

        is[i] = 0;
        is[(i+1)] = 0;
        is[(i+2)] = 0;
        is[(i+3)] = 0;

    }

    pMainData->usedBits = grBits;

    return (i);

}

