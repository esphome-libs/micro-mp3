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

   Filename: pvmp3_dequantize_sample.cpp

   Functions:
      power_1_third
      pvmp3_dequantize_sample

     Date: 09/21/2007

------------------------------------------------------------------------------
 REVISION HISTORY


 Description:

------------------------------------------------------------------------------
 INPUT AND OUTPUT DEFINITIONS

power_1_third
int32 power_1_third( int32 xx)

Input
    int32           xx,                     int32 in the [0, 8192] range

 Returns

    int32           xx^(1/3)                int32 Q26 number representing
                                            the 1/3 power of the input

------------------------------------------------------------------------------
 INPUT AND OUTPUT DEFINITIONS

pvmp3_dequantize_sample

Input
    int32 is[SUBBANDS_NUMBER*FILTERBANK_BANDS],
    mp3ScaleFactors *scalefac,                 scale factor structure
    struct gr_info_s *gr_info,                 granule structure informatiom
    mp3Header *info                            mp3 header info

 Returns

    int32 is[SUBBANDS_NUMBER*FILTERBANK_BANDS], dequantize output as (.)^(4/3)

------------------------------------------------------------------------------
 FUNCTION DESCRIPTION

    dequantize sample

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

#include "pv_mp3dec_fxd_op.h"
#include "pvmp3_dec_defs.h"
#include "pvmp3_dequantize_sample.h"
#include "pvmp3_normalize.h"
#include "mp3_mem_funcs.h"
#include "pvmp3_tables.h"

/*----------------------------------------------------------------------------
; MACROS
; Define module specific macros here
----------------------------------------------------------------------------*/


/*----------------------------------------------------------------------------
; DEFINES
; Include all pre-processor statements here. Include conditional
; compile variables also.
----------------------------------------------------------------------------*/
#define Q30_fmt(a)(int32(double(0x40000000)*a))
#define Q29_fmt(a)(int32(double(0x20000000)*a))

/*----------------------------------------------------------------------------
; LOCAL FUNCTION DEFINITIONS
; Function Prototype declaration
----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------
; LOCAL STORE/BUFFER/POINTER DEFINITIONS
; Variable declaration - defined here and used outside this module
----------------------------------------------------------------------------*/
const int32 pretab[22] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 3, 3, 3, 2, 0};

const int32 pow_2_1_fourth[4] =
{
    Q30_fmt(1.0),                Q30_fmt(1.18920711500272),
    Q30_fmt(1.41421356237310),   Q30_fmt(1.68179283050743)
};

/* x^(4/3) * 2^(k/4) in Q25, for the quantized values x = 0..15 */
#define SMALL_VALUES 16
static const uint32 pow_4_3_small[4][SMALL_VALUES] =
{
    {
                 0u,   33554432u,   84551870u,  145181595u,
         213057363u,  286886358u,  365834696u,  449311235u,
         536870912u,  628164281u,  722908323u,  820868276u,
         921845669u, 1025670099u, 1132193366u, 1241285180u,
    },
    {
                 0u,   39903169u,  100549686u,  172650986u,
         253369332u,  341167298u,  435053224u,  534324118u,
         638450708u,  747017432u,  859687721u,  976182394u,
        1096265429u, 1219734179u, 1346412406u, 1476145168u,
    },
    {
                 0u,   47453133u,  119574402u,  205317781u,
         301308612u,  405718579u,  517368389u,  635422042u,
         759250125u,  888358445u, 1022346755u, 1160883049u,
        1303686648u, 1450516564u, 1601163213u, 1755442337u,
    },
    {
                 0u,   56431603u,  142198729u,  244165366u,
         358318345u,  482483420u,  615258169u,  755648414u,
         902905651u, 1056442184u, 1215782035u, 1380530381u,
        1550353437u, 1724964618u, 1904114686u, 2087584517u,
    },
};

const int32 two_cubic_roots[7] =
{
    Q29_fmt(0),                  Q29_fmt(1.25992104989487),
    Q29_fmt(1.58740105196820),   Q29_fmt(2.00000000000000),
    Q29_fmt(2.51984209978975),   Q29_fmt(3.17480210393640),
    Q29_fmt(3.99999999999999)
};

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
 * microMP3 FIX: saturating (x << shift) for the positive-gain scaling
 * branches. global_gain is decoded from an 8-bit side-info field with no
 * reserved values; its raw range maps to a final shift of up to 23 here
 * (raw 255 with zero scalefactors), while the scaled sample can hold up to
 * ~2^30 significant bits, so the plain shift wraps for essentially any
 * nonzero sample once the shift is large. Upstream guarded only the
 * negative-gain (right-shift) branch. Saturate instead of wrapping; the
 * shift never reaches 31, so the limit computation is well defined.
 */
static inline int32 sat_shift_left(int32 x, int32 shift)
{
    int32 pos_limit = 0x7FFFFFFF >> shift;
    if (x > pos_limit)
    {
        return 0x7FFFFFFF;
    }
    if (x < -pos_limit - 1)
    {
        return -0x7FFFFFFF - 1;
    }
    return (x << shift);
}


int32 power_1_third(int32 xx)
{

    if (xx <= 512)
    {
        return (power_one_third[xx] >> 1);
    }
    else
    {
        if (xx >> 15)
        {
            return 0x7FFFFFFF;  /* saturate any value over 32767 */
        }
        else
        {
            int32 x = xx;
            int32 m = 22 - pvmp3_normalize(xx);

            xx >>= m;
            xx = (power_one_third[xx]) + (((power_one_third[xx+1] - power_one_third[xx]) >> m) * (x & ((1 << m) - 1)));
            return (fxp_mul32_Q30(xx, two_cubic_roots[m]));
        }

    }
}


/* x >> shift rounded to nearest, for 0 <= x < 2^31; 0 from a shift of 32 on */
static inline int32 shift_right_rounded(uint32 x, int32 shift)
{
    if (shift > 31)
    {
        return 0;
    }
    return (int32)((x + ((1u << shift) >> 1)) >> shift);
}

/*
 * x^(4/3) * 2^(gain/4) in Q12 for any quantized magnitude x > 0. Kept out of
 * dequantize_run()'s loop, which has no registers to spare for it.
 */
static MP3_NOINLINE int32 dequantize_any(int32 x, int32 gain)
{
    int32 frac  = pow_2_1_fourth[gain & 0x3];
    int32 shift = 12 + (gain >> 2);
    int32 value;

    if (x <= 512)
    {
        /* Q21 * Q27 = Q16, then * Q30 = Q14; unsigned, or GCC splits the second product */
        value = (int32)(((uint64)((uint32)x << 21) * (uint32)power_one_third[x]) >> 32);
        value = (int32)(((uint64)(uint32)value * (uint32)frac) >> 32);
        shift -= 2;
    }
    else
    {
        value = fxp_mul32_Q30(x << 16, power_1_third(x));           /* Q12 */
        value = fxp_mul32_Q30(value, frac);
    }

    if (shift <= 0)
    {
        return shift_right_rounded((uint32)value, -shift);
    }
    return sat_shift_left(value, shift);
}

/*
 * microMP3 CHANGE: dequantize one run of lines that share a gain, in place:
 *
 *     sign(x) * |x|^(4/3) * 2^(gain/4), in Q12
 *
 * Upstream multiplied every value by its cube root (a call) and by the gain's
 * fraction, three rounded 64-bit products, holding the result in Q12 between
 * them. Nearly all quantized values are below 16; those now come from a table
 * with one rounded shift, which is also more accurate.
 */
#define DEQUANTIZE_LINE(line)                                               \
    {                                                                       \
        int32 x = (line);                                                   \
        if (x)                                                              \
        {                                                                   \
            uint32 magnitude = (uint32)pv_abs(x);                           \
            int32 value;                                                    \
            if (MP3_RARE(magnitude >= table_values))                        \
            {                                                               \
                value = dequantize_any((int32)magnitude, gain);             \
            }                                                               \
            else                                                            \
            {                                                               \
                value = (int32)((table[magnitude] + round) >> shift);       \
            }                                                               \
            (line) = (x < 0) ? -value : value;                              \
        }                                                                   \
    }

static MP3_NOINLINE void dequantize_run(int32 *is, const int32 *end, int32 gain)
{
    const uint32 *table = pow_4_3_small[gain & 0x3];
    int32 shift = 1 - (gain >> 2);              /* the table's Q25 to Q12, less the gain */
    uint32 table_values = SMALL_VALUES;

    uint32 round;

    if (shift < 0)
    {
        shift = 0;
        round = 0;
        table_values = 0;           /* the result needs scaling up */
    }
    else if (shift > 31)
    {
        shift = 31;
        round = 0;                  /* everything becomes 0 */
    }
    else
    {
        round = (1u << shift) >> 1;
    }

    /* bands, windows and used_freq_lines are all even: two lines per turn */
    for (; is < end; is += 2)
    {
        DEQUANTIZE_LINE(is[0]);
        DEQUANTIZE_LINE(is[1]);
    }
}
#undef DEQUANTIZE_LINE


/*----------------------------------------------------------------------------
; FUNCTION CODE
----------------------------------------------------------------------------*/



void pvmp3_dequantize_sample(int32 is[SUBBANDS_NUMBER*FILTERBANK_BANDS],
                             mp3ScaleFactors *scalefac,
                             granuleInfo *gr_info,
                             int32  used_freq_lines,
                             mp3Header *info)
{
    int32 cb = 0;
    int32 sfreq = info->sampling_frequency + info->version_x + (info->version_x << 1);
    const int16 *long_bands  = mp3_sfBandIndex[sfreq].l;
    const int16 *short_bands = mp3_sfBandIndex[sfreq].s;
    int32 long_end = 22;            /* long bands, then short ones from short_start */
    int32 short_start = 13;
    int32 mixed_short_block = 0;

    if (gr_info->window_switching_flag && (gr_info->block_type == 2))
    {
        if (gr_info->mixed_block_flag)
        {
            /*
             * long-block region of mixed blocks: 2 subbands (36 lines) for every
             * config except MPEG2.5 @ 8 kHz, where l[6] = 72 spans 4 subbands
             */
            long_end = (info->version_x == MPEG_1) ? 8 : 6;
            short_start = 3;
            mixed_short_block = 1;
        }
        else
        {
            long_end = 0;
            short_start = 0;
        }
    }

    for (cb = 0; cb < long_end && long_bands[cb] < used_freq_lines; cb++)
    {
        int32 gain = gr_info->global_gain;
        int32 end = long_bands[cb+1];

        /* as upstream: a mixed block's first band gets no scalefactor */
        if (cb > 0 || !mixed_short_block)
        {
            gain -= (1 + gr_info->scalefac_scale) *
                    (scalefac->l[cb] + gr_info->preflag * pretab[cb]) << 1;
        }
        if (end > used_freq_lines)
        {
            end = used_freq_lines;
        }
        dequantize_run(&is[long_bands[cb]], &is[end], gain);
    }

    /* each short band holds its three windows one after the other */
    for (cb = short_start; cb < 13 && short_bands[cb] * 3 < used_freq_lines; cb++)
    {
        int32 width = short_bands[cb+1] - short_bands[cb];
        int32 begin = short_bands[cb] * 3;

        for (int32 window = 0; window < 3 && begin < used_freq_lines; window++)
        {
            int32 gain = gr_info->global_gain;
            int32 end = begin + width;

            gain -= gr_info->subblock_gain[window] << 3;
            gain -= (1 + gr_info->scalefac_scale) * (scalefac->s[window][cb] << 1);
            if (end > used_freq_lines)
            {
                end = used_freq_lines;
            }
            dequantize_run(&is[begin], &is[end], gain);
            begin = end;
        }
    }


    pv_memset(&is[used_freq_lines],
              0,
              (FILTERBANK_BANDS*SUBBANDS_NUMBER - used_freq_lines)*sizeof(*is));

}

