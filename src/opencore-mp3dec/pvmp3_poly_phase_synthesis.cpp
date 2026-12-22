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

   Filename: pvmp3_poly_phase_synthesis.cpp


     Date: 09/21/2007

------------------------------------------------------------------------------
 REVISION HISTORY


 Description:

------------------------------------------------------------------------------
 INPUT AND OUTPUT DEFINITIONS

  Input
    tmp3dec_chan   *pChVars,          decoder state structure per channel
    int32          numChannels,       number of channels
    e_equalization equalizerType,     equalization mode
    int16          *outPcm            pointer to the PCM output data

  Output
    int16          *outPcm            pointer to the PCM output data

------------------------------------------------------------------------------
 FUNCTION DESCRIPTION

    polyphase synthesis
    Each time the subband samples for all 32 polyphase subbands of one
    channel have been calculated, they can be applied to the synthesis
    subband filter and 32 consecutive audio samples can be calculated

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

#include "pvmp3_poly_phase_synthesis.h"
#include "pvmp3_polyphase_filter_window.h"
#include "pv_mp3dec_fxd_op.h"
#include "pvmp3_dec_defs.h"
#include "pvmp3_dct_16.h"
#include "pvmp3_equalizer.h"
#include "mp3_mem_funcs.h"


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
 * microMP3 CHANGE: upstream's pvmp3_poly_phase_synthesis() ran a whole granule
 * of one channel in a single call: the equalizer, all 18 time steps (a DCT-32
 * and a window each, 32 samples out per step), then the history memmove. It is
 * split into three parts so that output can stop after any time step and
 * resume later, letting the caller take an MP3 frame in pieces as small as one
 * step (32 samples per channel):
 *
 *   pvmp3_poly_phase_synthesis_start()  - equalizer: copies the granule from
 *                                         work_buf_int32 into circ_buffer
 *   pvmp3_poly_phase_synthesis_steps()  - time steps [first, last)
 *   pvmp3_poly_phase_synthesis_finish() - keeps 480 values of history
 *
 * A block is normally a Layer III granule of FILTERBANK_BANDS (18) steps;
 * Layer II frames use two such blocks. A Layer I frame is one block of 12
 * steps, which land in the slots nearest the history (step k at
 * circ_buffer[544 - 32k], as for Layer III); the six slots below are neither
 * written nor read.
 *
 * Each step's DCT runs in place on its own 32 entries of circ_buffer, and the
 * window reads only that step and older ones, so stopping after step k and
 * resuming at k + 1 needs nothing but the step index. The arithmetic is
 * unchanged: a granule synthesized in pieces is bit-identical to one done in a
 * single call.
 */

void pvmp3_poly_phase_synthesis_start(tmp3dec_chan   *pChVars,
                                      e_equalization equalizerType,
                                      int32          blockSteps)
{
    /*
     *  Equalizer
     */
    pvmp3_equalizer(pChVars->circ_buffer,
                    equalizerType,
                    pChVars->work_buf_int32,
                    blockSteps);
}


/*
 * microMP3 CHANGE: the two halves of the DCT-32 around its DCT-16s moved here
 * from pvmp3_dct_16.cpp, next to their only caller.
 */
static inline void pvmp3_merge_in_place_N32(int32 vec[])
{


    int32 temp0;
    int32 temp1;
    int32 temp2;
    int32 temp3;

    temp0   = vec[14];
    vec[14] = vec[ 7];
    temp1   = vec[12];
    vec[12] = vec[ 6];
    temp2   = vec[10];
    vec[10] = vec[ 5];
    temp3   = vec[ 8];
    vec[ 8] = vec[ 4];
    vec[ 6] = vec[ 3];
    vec[ 4] = vec[ 2];
    vec[ 2] = vec[ 1];

    vec[ 1] = (vec[16] + vec[17]);
    vec[16] = temp3;
    vec[ 3] = (vec[18] + vec[17]);
    vec[ 5] = (vec[19] + vec[18]);
    vec[18] = vec[9];

    vec[ 7] = (vec[20] + vec[19]);
    vec[ 9] = (vec[21] + vec[20]);
    vec[20] = temp2;
    temp2   = vec[13];
    temp3   = vec[11];
    vec[11] = (vec[22] + vec[21]);
    vec[13] = (vec[23] + vec[22]);
    vec[22] = temp3;
    temp3   = vec[15];

    vec[15] = (vec[24] + vec[23]);
    vec[17] = (vec[25] + vec[24]);
    vec[19] = (vec[26] + vec[25]);
    vec[21] = (vec[27] + vec[26]);
    vec[23] = (vec[28] + vec[27]);
    vec[24] = temp1;
    vec[25] = (vec[29] + vec[28]);
    vec[26] = temp2;
    vec[27] = (vec[30] + vec[29]);
    vec[28] = temp0;
    vec[29] = (vec[30] + vec[31]);
    vec[30] = temp3;
}

/*
 * microMP3 CHANGE: unrolled, with every product a single high-word multiply.
 * Upstream took the six factors furthest from 1 in Q27 with 64-bit products;
 * those are split into an integer part, done in shifts and adds, and a fraction,
 * which needs no extra headroom. The other ten double the difference first, as
 * upstream did.
 */
/* nx is n * diff in uint32, where it may wrap: a product that fits still comes out right */
#define MUL_SPLIT(nx, f)                    \
    ((int32)((nx) + (uint32)fxp_mul32_Q32(diff, (int32)((f) * 4294967296.0))))

#define SPLIT_BUTTERFLY(k, product)         \
    low  = vect[-1-(k)];                    \
    high = vect[k];                         \
    diff = low - high;                      \
    vect[-1-(k)] = low + high;              \
    vect[k] = product;

static inline void pvmp3_split(int32 *vect)
{
    int32 low;
    int32 high;
    int32 diff;

    SPLIT_BUTTERFLY(0, MUL_SPLIT((((uint32)diff + ((uint32)diff << 2)) << 1), 0.19000812354803));
    SPLIT_BUTTERFLY(1, MUL_SPLIT((uint32)diff + ((uint32)diff << 1), 0.40760841846872));
    SPLIT_BUTTERFLY(2, MUL_SPLIT((uint32)diff << 1, 0.05778100995341));
    SPLIT_BUTTERFLY(3, MUL_SPLIT((uint32)diff, 0.48416461631417));
    SPLIT_BUTTERFLY(4, MUL_SPLIT((uint32)diff, 0.16943993343288));
    SPLIT_BUTTERFLY(5, MUL_SPLIT((uint32)diff, -0.02743176213804));
    SPLIT_BUTTERFLY(6, fxp_mul32_Q32(diff << 1, Qfmt_31(0.83934964541553F)));
    SPLIT_BUTTERFLY(7, fxp_mul32_Q32(diff << 1, Qfmt_31(0.74453627100230F)));
    SPLIT_BUTTERFLY(8, fxp_mul32_Q32(diff << 1, Qfmt_31(0.67480834145501F)));
    SPLIT_BUTTERFLY(9, fxp_mul32_Q32(diff << 1, Qfmt_31(0.62250412303566F)));
    SPLIT_BUTTERFLY(10, fxp_mul32_Q32(diff << 1, Qfmt_31(0.58293496820613F)));
    SPLIT_BUTTERFLY(11, fxp_mul32_Q32(diff << 1, Qfmt_31(0.55310389603444F)));
    SPLIT_BUTTERFLY(12, fxp_mul32_Q32(diff << 1, Qfmt_31(0.53104259108978F)));
    SPLIT_BUTTERFLY(13, fxp_mul32_Q32(diff << 1, Qfmt_31(0.51544730992262F)));
    SPLIT_BUTTERFLY(14, fxp_mul32_Q32(diff << 1, Qfmt_31(0.50547095989754F)));
    SPLIT_BUTTERFLY(15, fxp_mul32_Q32(diff << 1, Qfmt_31(0.50060299823520F)));
}


/* One time step: DCT-32 in place on its 32 subband samples, then the window */
static inline void pvmp3_poly_phase_synthesis_step(int32 *inData,
                                                   int16 *outPcm,
                                                   int32 numChannels)
{
    /*
     *   DCT 32
     */

    pvmp3_split(&inData[16]);

    pvmp3_dct_16(&inData[16], 0);
    pvmp3_dct_16(inData, 1);     // Even terms

    pvmp3_merge_in_place_N32(inData);

    pvmp3_polyphase_filter_window(inData,
                                  outPcm,
                                  numChannels);
}


void pvmp3_poly_phase_synthesis_steps(tmp3dec_chan   *pChVars,
                                      int32          numChannels,
                                      int32          first,
                                      int32          last,
                                      int16          *outPcm)
{
    /*
     * Step k's subband samples sit at circ_buffer[544 - 32*k], k = 0..17 (or
     * 0..11 for a Layer I block). The cursor points one step-sized block above
     * the next step to run, so after a block's last step k it ends at
     * &circ_buffer[544 - 32*k] (&circ_buffer[0] after step 17): running step
     * k at the cursor itself would end an 18-step block at &circ_buffer[-32],
     * a pointer before the array, which is undefined behavior even if never
     * dereferenced.
     */
    int32 *next = &pChVars->circ_buffer[576 - (first << 5)];
    int32 *end  = &pChVars->circ_buffer[576 - (last << 5)];

    while (next != end)
    {
        next -= SUBBANDS_NUMBER;
        pvmp3_poly_phase_synthesis_step(next, outPcm, numChannels);
        outPcm += (numChannels << 5);
    }
}


void pvmp3_poly_phase_synthesis_finish(tmp3dec_chan *pChVars, int32 blockSteps)
{
    /*
     * microMP3 CHANGE: the block's last step sits at circ_buffer[576 - 32 *
     * blockSteps]; keep the 480 values from there up as history, at
     * circ_buffer[576..1055]. Copy with memcpy only, never memmove: GCC
     * compiled upstream's constant-address memmove as memcpy, and the
     * ESP32-S3's ROM memmove copies one byte at a time. A memmove here cost
     * 364 us per frame on the S3 (about 20% of the decode at 128 kbps).
     */
    if (blockSteps == FILTERBANK_BANDS)
    {
        /*
         * Layer III and Layer II: upstream's source, &circ_buffer[0]. The
         * source [0, 480) and destination [576, 1056) do not overlap.
         */
        pv_memcpy(&pChVars->circ_buffer[576],
                  &pChVars->circ_buffer[0],
                  480*sizeof(*pChVars->circ_buffer));
    }
    else if (blockSteps == 12)
    {
        /*
         * Layer I: the source [192, 672) overlaps the destination [576, 1056)
         * on [576, 672). Move that top part first, to [960, 1056), then the
         * rest, [192, 576) to [576, 960); neither copy overlaps itself.
         */
        pv_memcpy(&pChVars->circ_buffer[960],
                  &pChVars->circ_buffer[576],
                  96*sizeof(*pChVars->circ_buffer));
        pv_memcpy(&pChVars->circ_buffer[576],
                  &pChVars->circ_buffer[192],
                  384*sizeof(*pChVars->circ_buffer));
    }
    else
    {
        /* Not reached: blocks are 18 or 12 steps */
        pv_memmove(&pChVars->circ_buffer[576],
                   &pChVars->circ_buffer[576 - (blockSteps << 5)],
                   480*sizeof(*pChVars->circ_buffer));
    }
}
