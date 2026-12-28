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

   Filename: s_tmp3dec_file.h

     Date: 09/21/2007

------------------------------------------------------------------------------
 REVISION HISTORY

 Description:

------------------------------------------------------------------------------
 INCLUDE DESCRIPTION

 This include file defines the structure, tmp3dec_file.
 This structure contains information that needs to persist between calls

------------------------------------------------------------------------------
*/

/*----------------------------------------------------------------------------
; CONTINUE ONLY IF NOT ALREADY DEFINED
----------------------------------------------------------------------------*/
#ifndef S_TMP3DEC_FILE_H
#define S_TMP3DEC_FILE_H

/*----------------------------------------------------------------------------
; INCLUDES
----------------------------------------------------------------------------*/
#include "s_tmp3dec_chan.h"
#include "s_mp3bits.h"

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
#ifdef __cplusplus
extern "C"
{
#endif

    typedef struct
    {
        int32           num_channels;
        int32           predicted_frame_size;
        int32           frame_start;
        /*
         * microMP3 CHANGE: Scratch_mem only holds data inside one
         * pvmp3_framedecoder() call, and a frame's output is always written
         * out before the next frame is decoded. In between, the same memory
         * holds one synthesized time step (see pvmp3_stepBuffer()), so the
         * caller can take a step in pieces smaller than 32 samples.
         */
        union
        {
            int32       Scratch_mem[198]; /* worst case = 3 * widest short band (192-126, MPEG1 48 kHz) */
            int16       stepBuffer[SUBBANDS_NUMBER * CHAN]; /* one time step, all channels interleaved */
        };
        mp3ScaleFactors scaleFactors[CHAN];
        mp3SideInfo     sideInfo;
        tmp3Bits        mainDataStream;
        /*
         * microMP3 CHANGE: a Layer I or II frame, which has no main data, is
         * unpacked into the reservoir as 32-bit words; what Layer III may
         * still need of it is saved meanwhile (pvmp3_layer12.cpp)
         */
        union
        {
            uint8       mainDataBuffer[BUFSIZE];
            uint32      frameWords[BUFSIZE / 4];
        };
        tmp3Bits        inputStream;
        /*
         * microMP3 CHANGE: resumable polyphase synthesis. pvmp3_framedecoder()
         * decodes a frame up to the synthesis filterbank and leaves its PCM
         * pending; pvmp3_synthesize() writes it out in time steps (32 samples
         * per channel), stopping wherever the caller's buffer is full.
         */
        int32           synthGranulesLeft; /* blocks still to synthesize, 0 = nothing pending */
        int32           synthStep;         /* next time step of the current block */
        int32           synthBlockSteps;   /* steps per block: 18 (a Layer III granule), 12 for Layer I */
        int32           synthEqualizer;    /* e_equalization the frame was decoded with */
        /*
         * microMP3 ADDITION: channels run through the synthesis filterbank and
         * channels written, which differ from num_channels, the stream's, when
         * the caller asks for a channel count (outputChannels)
         */
        int32           synthChannels;
        int32           outputChannels;
        /*
         * microMP3 ADDITION: whether the left channel's filterbank history and
         * its Layer III overlap come from mono output as stereo, so that the
         * right channel has to take them over when the stream turns stereo
         */
        int32           monoHistory;
        int32           monoOverlap;
        /* microMP3 ADDITION: channels with a history, 1 when made for mono output */
        int32           historyChannels;
        /*
         * microMP3 CHANGE: a decoder made for mono output keeps no filterbank
         * history for the right channel, whose lines are mixed into the left
         * one's, and is allocated without it (pvmp3_decoderMemRequirements()).
         * perChan[LEFT] and mono.left are the same; perChan[RIGHT] must not be
         * used then. Last, so that the memory can end early.
         */
        union
        {
            tmp3dec_chan perChan[CHAN];
            struct
            {
                tmp3dec_chan left;
                int32        right_lines[SUBBANDS_NUMBER*FILTERBANK_BANDS];
            } mono;
        };
    } tmp3dec_file;

    /* microMP3 ADDITION: a channel's spectral lines, or its subband samples */
    static inline int32 *pvmp3_channel_lines(tmp3dec_file *pVars, int32 ch)
    {
        return (ch < pVars->historyChannels) ? pVars->perChan[ch].work_buf_int32
                                             : pVars->mono.right_lines;
    }


#ifdef __cplusplus
}
#endif

/*----------------------------------------------------------------------------
; GLOBAL FUNCTION DEFINITIONS
; Function Prototype declaration
----------------------------------------------------------------------------*/

/*----------------------------------------------------------------------------
; END
----------------------------------------------------------------------------*/

#endif




