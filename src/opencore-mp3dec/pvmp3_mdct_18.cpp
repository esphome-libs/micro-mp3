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

   Filename: mdct_18.cpp

     Date: 09/21/2007

------------------------------------------------------------------------------
 REVISION HISTORY


 Description:

------------------------------------------------------------------------------
 INPUT AND OUTPUT DEFINITIONS

Input
    int32 vec[],        input vector of length 18
    int32 *history      input for overlap and add, vector updated with
                        next overlap and add values
    const int32 *window sine window used in the mdct, three types are allowed
                        noraml, start and stop
Returns
    none                mdct computation in-place


------------------------------------------------------------------------------
 FUNCTION DESCRIPTION

    Returns the mdct of length 18 of the input vector, as well as the overlap
    vector for next iteration ( on history[])

------------------------------------------------------------------------------
 REQUIREMENTS


------------------------------------------------------------------------------
 REFERENCES

------------------------------------------------------------------------------
 PSEUDO-CODE

------------------------------------------------------------------------------
*/

/*----------------------------------------------------------------------------
; INCLUDES
----------------------------------------------------------------------------*/

#include "pv_mp3dec_fxd_op.h"
#include "pvmp3_mdct_18.h"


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
/*
 * microMP3 CHANGE: every product is one fxp_mul32_Q32, a single high-word
 * multiply. Upstream took the factors above 1 in Q27 and Q28 with 64-bit
 * products. A factor c = n + f is split instead, with |f| < 0.5: n * x in shifts
 * and adds, plus f * x, which needs no headroom beyond the product's own.
 * MUL_ABOVE_HALF does the same with n = 1. MUL_BELOW_1 doubles x instead, which
 * costs a bit of headroom, so it is only for the inputs that upstream doubled too.
 */
#define MUL_BELOW_1(x, c)     fxp_mul32_Q32((x) << 1, Qfmt_31(c))
#define MUL_BELOW_HALF(x, c)  fxp_mul32_Q32((x), (int32)((c) * 4294967296.0))
#define MUL_ABOVE_HALF(x, c)  ((x) + MUL_BELOW_HALF((x), (c) - 1.0))
/* nx is n * x in uint32, where it may wrap: a product that fits still comes out right */
#define MUL_ABOVE_1(nx, x, f) ((int32)((nx) + (uint32)MUL_BELOW_HALF((x), (f))))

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



/* out[i] and out[17-i] of the overlap-add: both windowed values of the sum s */
#define OVERLAP_ADD(i, s)                                                       \
    tmp = (s) << 1;                                                             \
    vec[i]      = fxp_mac32_Q32(history[i],      tmp, window[4*(i)]);           \
    vec[17-(i)] = fxp_mac32_Q32(history[17-(i)], tmp, window[4*(i) + 1]);

/* the next block's overlap[i] and overlap[17-i] */
#define NEXT_OVERLAP(i, s)                                                      \
    tmp = (s) << 1;                                                             \
    history[i]      = fxp_mul32_Q32(tmp, window[4*(i) + 2]);                    \
    history[17-(i)] = fxp_mul32_Q32(tmp, window[4*(i) + 3]);


/*
 * microMP3 CHANGE: rewritten around a local buffer. The arithmetic is
 * upstream's fast DCT-IV: butterflies, two 9-point DCTs, the odd terms'
 * differences, sums of neighbouring terms, then window and overlap-add.
 * Upstream reordered the terms in vec and stored the unwindowed overlap in
 * history before loading it back; here each sum is used where it is computed.
 * window holds the four coefficients that share a sum together, see
 * pvmp3_imdct_synth.cpp.
 */
void pvmp3_mdct_18(int32 vec[], int32 *history, const int32 *window)
{
    int32 even[9];
    int32 odd[9];
    int32 x;
    int32 y;
    int32 tmp;
    int32 term;     /* odd-indexed DCT-IV term */
    int32 next;     /* even-indexed one */

    x = MUL_BELOW_1(vec[0], 0.50047634258166);
    y = vec[17];
    y = MUL_ABOVE_1(((uint32)y << 3) + (uint32)y + ((uint32)y << 1), y, 0.46279281302667);
    even[0] = x + y;
    odd[8] = x - y;

    x = MUL_BELOW_1(vec[1], 0.50431448029008);
    y = vec[16];
    y = MUL_ABOVE_1((uint32)y << 2, y, -0.16935121222980);
    even[1] = x + y;
    odd[7] = x - y;

    x = MUL_BELOW_1(vec[2], 0.51213975715725);
    y = vec[15];
    y = MUL_ABOVE_1((uint32)y << 1, y, 0.31011315767265);
    even[2] = x + y;
    odd[6] = x - y;

    x = MUL_BELOW_1(vec[3], 0.52426456257041);
    y = vec[14];
    y = MUL_ABOVE_1((uint32)y << 1, y, -0.33724523828848);
    even[3] = x + y;
    odd[5] = x - y;

    x = MUL_BELOW_1(vec[4], 0.54119610014620);
    y = vec[13];
    y = MUL_ABOVE_1((uint32)y, y, 0.30656296487638);
    even[4] = x + y;
    odd[4] = x - y;

    x = MUL_BELOW_1(vec[5], 0.56369097343317);
    y = vec[12];
    y = MUL_ABOVE_1((uint32)y, y, 0.08284028510010);
    even[5] = x + y;
    odd[3] = x - y;

    x = MUL_BELOW_1(vec[6], 0.59284452371708);
    y = vec[11];
    y = MUL_ABOVE_HALF(y, 0.93057949835179);
    even[6] = x + y;
    x -= y;
    odd[2] = MUL_ABOVE_1((uint32)x, x, 0.18310079157625);

    x = MUL_BELOW_1(vec[7], 0.63023620700513);
    y = vec[10];
    y = MUL_ABOVE_HALF(y, 0.82133981585229);
    even[7] = x + y;
    x -= y;
    odd[1] = MUL_ABOVE_1((uint32)x << 1, x, -0.06814834742186);

    x = MUL_BELOW_1(vec[8], 0.67817085245463);
    y = vec[9];
    y = MUL_ABOVE_HALF(y, 0.74009361646113);
    even[8] = x + y;
    x -= y;
    odd[0] = MUL_ABOVE_1(((uint32)x + ((uint32)x << 1)) << 1, x, -0.26314337716507);

    pvmp3_dct_9(even);

    /* here and not above, where they would need more registers than Xtensa has */
    x = odd[8];
    odd[8] = MUL_ABOVE_HALF(x, 0.50190991877167);
    x = odd[7];
    odd[7] = MUL_ABOVE_HALF(x, 0.51763809020504);
    x = odd[6];
    odd[6] = MUL_ABOVE_HALF(x, 0.55168895948125);
    x = odd[5];
    odd[5] = MUL_ABOVE_HALF(x, 0.61038729438073);
    x = odd[4];
    odd[4] = MUL_ABOVE_HALF(x, 0.70710678118655);
    x = odd[3];
    odd[3] = MUL_ABOVE_HALF(x, 0.87172339781055);
    pvmp3_dct_9(odd);

    /* terms 2k are even[k]; terms 1, 3, .. 17 are o0-o1, o2-o1, o2-o3, .. o8 */
    x    = odd[5];
    term = odd[4] - x;                  /* term 9 */
    next = even[5];
    OVERLAP_ADD(0, term + next);
    y    = odd[6];
    term = y - x;
    OVERLAP_ADD(1, next + term);
    next = even[6];
    OVERLAP_ADD(2, term + next);
    x    = odd[7];
    term = y - x;
    OVERLAP_ADD(3, next + term);
    next = even[7];
    OVERLAP_ADD(4, term + next);
    y    = odd[8];
    term = y - x;
    OVERLAP_ADD(5, next + term);
    next = even[8];
    OVERLAP_ADD(6, term + next);
    OVERLAP_ADD(7, next + y);
    OVERLAP_ADD(8, y);

    x    = odd[4];
    term = x - odd[5];                  /* term 9 again */
    next = even[4];
    NEXT_OVERLAP(0, next + term);
    y    = odd[3];
    term = x - y;
    NEXT_OVERLAP(1, term + next);
    next = even[3];
    NEXT_OVERLAP(2, next + term);
    x    = odd[2];
    term = x - y;
    NEXT_OVERLAP(3, term + next);
    next = even[2];
    NEXT_OVERLAP(4, next + term);
    y    = odd[1];
    term = x - y;
    NEXT_OVERLAP(5, term + next);
    next = even[1];
    NEXT_OVERLAP(6, next + term);
    term = odd[0] - y;
    NEXT_OVERLAP(7, term + next);
    NEXT_OVERLAP(8, even[0] + term);
}
