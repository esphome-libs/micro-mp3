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

   Filename: pvmp3_poly_phase_synthesis.h

   Date: 09/21/2007

------------------------------------------------------------------------------
 REVISION HISTORY

 Description:

------------------------------------------------------------------------------
 INCLUDE DESCRIPTION

------------------------------------------------------------------------------
*/

/*----------------------------------------------------------------------------
; CONTINUE ONLY IF NOT ALREADY DEFINED
----------------------------------------------------------------------------*/
#ifndef PVMP3_POLY_PHASE_SYNTHESIS_H
#define PVMP3_POLY_PHASE_SYNTHESIS_H

/*----------------------------------------------------------------------------
; INCLUDES
----------------------------------------------------------------------------*/

#include "pvmp3_audio_type_defs.h"
#include "s_tmp3dec_chan.h"
#include "pvmp3decoder_api.h"

/*----------------------------------------------------------------------------
; MACROS
; Define module specific macros here
----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------
; DEFINES
; Include all pre-processor statements here.
----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------
; EXTERNAL VARIABLES REFERENCES
; Declare variables used in this module but defined elsewhere
----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------
; SIMPLE TYPEDEF'S
----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------
; ENUMERATED TYPEDEF'S
----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------
; STRUCTURES TYPEDEF'S
----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------
; GLOBAL FUNCTION DEFINITIONS
; Function Prototype declaration
----------------------------------------------------------------------------*/

#ifdef __cplusplus
extern "C"
{
#endif

    /*
     * Equalizer: copy the block's steps (18, or 12 for Layer I) from
     * work_buf_int32 into circ_buffer
     */
    void pvmp3_poly_phase_synthesis_start(tmp3dec_chan   *pChVars,
                                          e_equalization equalizerType,
                                          int32          blockSteps);

    /*
     * Synthesize time steps [first, last) of the granule (0 <= first <= last <=
     * FILTERBANK_BANDS), 32 samples each. outPcm points at this channel's first
     * sample of step `first`; samples are interleaved numChannels apart.
     */
    void pvmp3_poly_phase_synthesis_steps(tmp3dec_chan   *pChVars,
                                          int32          numChannels,
                                          int32          first,
                                          int32          last,
                                          int16          *outPcm);

    /*
     * After the block's last step: keep 480 values of filterbank history.
     * blockSteps is the block's step count, FILTERBANK_BANDS except for
     * Layer I (12).
     */
    void pvmp3_poly_phase_synthesis_finish(tmp3dec_chan *pChVars, int32 blockSteps);

#ifdef __cplusplus
}
#endif

/*----------------------------------------------------------------------------
; END
----------------------------------------------------------------------------*/
#endif

