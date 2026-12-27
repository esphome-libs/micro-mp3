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

   Filename: pvmp3_framedecoder.cpp

   Functions:
    pvmp3_framedecoder
    pvmp3_synthesize
    pvmp3_InitDecoder
    pvmp3_resetDecoder

    Date: 09/21/2007

------------------------------------------------------------------------------
 REVISION HISTORY


 Description:

------------------------------------------------------------------------------
 INPUT AND OUTPUT DEFINITIONS

Input
    pExt = pointer to the external interface structure. See the file
           pvmp3decoder_api.h for a description of each field.
           Data type of pointer to a tPVMP3DecoderExternal
           structure.

    pMem = void pointer to hide the internal implementation of the library
           It is cast back to a tmp3dec_file structure. This structure
           contains information that needs to persist between calls to
           this function, or is too big to be placed on the stack, even
           though the data is only needed during execution of this function
           Data type void pointer, internally pointer to a tmp3dec_file
           structure.


 Outputs:
     status = ERROR condition.  see structure  ERROR_CODE

 Pointers and Buffers Modified:
    pMem contents are modified.
    pExt: (more detail in the file pvmp3decoder_api.h)
    inputBufferUsedLength - number of array elements used up by the stream.
    samplingRate - sampling rate in samples per sec
    bitRate - bit rate in bits per second, varies frame to frame.



------------------------------------------------------------------------------
 FUNCTIONS DESCRIPTION

    pvmp3_framedecoder
        frame decoder library driver
    pvmp3_InitDecoder
        Decoder Initialization
    pvmp3_resetDecoder
        Reset Decoder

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


#include "pvmp3_framedecoder.h"
#include <stddef.h>
#include "pvmp3_dec_defs.h"
#include "pvmp3_poly_phase_synthesis.h"
#include "pvmp3_tables.h"
#include "pvmp3_imdct_synth.h"
#include "pvmp3_alias_reduction.h"
#include "pvmp3_reorder.h"
#include "pvmp3_dequantize_sample.h"
#include "pvmp3_stereo_proc.h"
#include "pvmp3_downmix.h"
#include "pvmp3_mpeg2_stereo_proc.h"
#include "pvmp3_get_side_info.h"
#include "pvmp3_get_scale_factors.h"
#include "pvmp3_mpeg2_get_scale_factors.h"
#include "pvmp3_decode_header.h"
#include "pvmp3_get_main_data_size.h"
#include "s_tmp3dec_file.h"
#include "pvmp3_getbits.h"
#include "mp3_mem_funcs.h"
#include "pvmp3_layer12.h"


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

/*
 * microMP3 ADDITION: up to this length, a frame's side information is read from
 * a zero-padded copy. Covers every frame with less than 3 bytes after it.
 */
static const int32 SHORT_FRAME_BYTES = 40;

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

ERROR_CODE pvmp3_framedecoder(tPVMP3DecoderExternal *pExt,
                              void              *pMem)
{

    ERROR_CODE        errorCode  = NO_DECODING_ERROR;

    int32   crc_error_count = 0;
    uint32  sent_crc = 0;
    uint32  computed_crc = 0;

    tmp3dec_chan   *pChVars[CHAN];
    tmp3dec_file   *pVars = (tmp3dec_file *)pMem;

    mp3Header info_data;
    mp3Header *info = &info_data;

    pVars->inputStream.pBuffer  = pExt->pInputBuffer;


    pVars->inputStream.usedBits  = pExt->inputBufferUsedLength << 3;
    pVars->inputStream.inputBufferCurrentLength  = pExt->inputBufferCurrentLength;


    errorCode = pvmp3_decode_header(&pVars->inputStream,
                                    info,
                                    &computed_crc);

    if (errorCode != NO_DECODING_ERROR)
    {
        pExt->outputFrameSize = 0;
        return errorCode;
    }

    /*
     * microMP3 ADDITION: a free-format header (bitrate index 0) gives no frame
     * length. The caller measures it and passes it in freeFormatFrameLength;
     * the frame is rejected if it did not. From here on the frame decodes like
     * any other: the length takes the place of the one the bitrate table would
     * give (pvmp3_get_main_data_size(), pvmp3_layer12_frame_length()).
     */
    if (IS_FREE_FORMAT(info))
    {
        /*
         * The length is bounded as a table bitrate's always is. A Layer III
         * frame's main data plus the 511-byte bit reservoir must fit the
         * BUFSIZE main-data ring. A Layer I or II frame is unpacked into that
         * buffer, and its bit reader loads one word past the frame.
         */
        int32 max_length = (info->layer_description == 3) ? (BUFSIZE - 512) : (BUFSIZE - 4);
        if (pExt->freeFormatFrameLength <= 0 || pExt->freeFormatFrameLength > max_length)
        {
            pExt->outputFrameSize = 0;
            return UNSUPPORTED_FREE_BITRATE;
        }
        info->free_frame_length = pExt->freeFormatFrameLength;
    }

    /*
     * microMP3 FIX: reject a frame whose buffer cannot hold the header, the
     * optional CRC, and the full side information before pvmp3_get_side_info
     * reads them. The completeness check further down (predicted_frame_size vs
     * inputBufferCurrentLength) runs only AFTER the side info is parsed.
     * Found by libFuzzer + ASan.
     *
     * getNbits unconditionally prefetches a 4-byte word, so the last side-info
     * read can touch up to 3 bytes past the side info's final byte. On the
     * zero-copy direct path the buffer is bounded to exactly the frame, and a
     * valid frame can leave less than that: with a CRC, 8 kbps MPEG2 stereo at
     * 24 kHz has 24-byte frames with 4 + 2 + 17 = 23 bytes of header, CRC and
     * side info (lame writes them). A frame that short (at most
     * 4 + 2 + 32 + 2 bytes) needs no slack here: its side info is read from a
     * copy with zeros after it (see below).
     *
     * Scoped to Layer III: side info exists only for Layer III. Layers I and
     * II never reach pvmp3_get_side_info; for them the whole frame must be
     * present before the CRC word is read (checked below).
     */
    if (info->layer_description == 3)
    {
        int32 side_info_bytes = (info->version_x == MPEG_1)
                                ? ((info->mode == MPG_MD_MONO) ? 17 : 32)
                                : ((info->mode == MPG_MD_MONO) ?  9 : 17);
        /* bits still to be read from the raw input: optional 16-bit CRC + side info */
        int32 region_bits = (info->error_protection ? 16 : 0) + (side_info_bytes << 3);
        int32 last_byte = (int32)((pVars->inputStream.usedBits + region_bits - 1) >> 3);
        int32 length = (int32)pVars->inputStream.inputBufferCurrentLength;
        int32 slack = (length <= SHORT_FRAME_BYTES) ? 0 : 3;
        if (last_byte + slack >= length)
        {
            pExt->outputFrameSize = 0;
            return NO_ENOUGH_MAIN_DATA_ERROR;
        }
    }

    /*
     * microMP3 CHANGE: Layers I and II are decoded too (pvmp3_layer12.cpp)
     * when built with MICRO_MP3_LAYER12. MPEG 2.5 defines Layer III only, and
     * layer_description 4 is the reserved layer.
     */
#ifdef MICRO_MP3_LAYER12
    if (info->layer_description < 1 || info->layer_description > 3 ||
            (info->layer_description != 3 && info->version_x == MPEG_2_5))
#else
    if (info->layer_description != 3)
#endif
    {
        pExt->outputFrameSize = 0;
        return UNSUPPORTED_LAYER;
    }

    /*
     * microMP3 ADDITION: a Layer I or II frame does not continue in the next
     * one (no bit reservoir), so the whole frame must be present before
     * anything past the header, the CRC word included, is read.
     */
#ifdef MICRO_MP3_LAYER12
    if (info->layer_description != 3)
    {
        int32 frame_length = pvmp3_layer12_frame_length(info);
        uint32 frame_start = (pVars->inputStream.usedBits - 32) >> 3;
        if (frame_length <= 0)
        {
            pExt->outputFrameSize = 0;
            return UNSUPPORTED_FREE_BITRATE;
        }
        if (frame_start + (uint32)frame_length > pVars->inputStream.inputBufferCurrentLength)
        {
            pExt->outputFrameSize = 0;
            return NO_ENOUGH_MAIN_DATA_ERROR;
        }
    }
#endif

    pVars->num_channels = (info->mode == MPG_MD_MONO) ? 1 : 2;
    pExt->num_channels = pVars->num_channels;

    /*
     * microMP3 ADDITION: output a channel count other than the stream's. Stereo
     * is mixed to mono before the filterbanks; mono is copied after them.
     */
    pVars->outputChannels = pExt->outputChannels ? pExt->outputChannels : pVars->num_channels;
    pVars->synthChannels  = pVars->num_channels;
    if (pVars->synthChannels > pVars->outputChannels)
    {
        pVars->synthChannels = pVars->outputChannels;
    }
    bool downmix = pVars->synthChannels < pVars->num_channels;

    /*
     * The stream turned stereo without the caller being told: the right channel
     * goes on from the mono signal it output so far
     */
    if (pVars->synthChannels == 2 && pVars->monoHistory)
    {
        pv_memcpy(&pVars->perChan[RIGHT].circ_buffer[576], &pVars->perChan[LEFT].circ_buffer[576],
                  480*sizeof(pVars->perChan[RIGHT].circ_buffer[0]));
        pVars->monoHistory = 0;
    }
    if (pVars->synthChannels == 2 && pVars->monoOverlap && info->layer_description == 3)
    {
        pv_memcpy(pVars->perChan[RIGHT].overlap, pVars->perChan[LEFT].overlap,
                  sizeof(pVars->perChan[RIGHT].overlap));
        pVars->perChan[RIGHT].overlap_bands = pVars->perChan[LEFT].overlap_bands;
        pVars->monoOverlap = 0;
    }

    /*
     * microMP3 CHANGE: frames are synthesized in blocks of time steps (32
     * samples per channel each). MPEG-1 Layer III and every Layer II frame are
     * two blocks of 18 steps (1152 samples), MPEG-2/2.5 Layer III one block of
     * 18 (576), Layer I one block of 12 (384).
     */
    int32 numBlocks  = (info->layer_description == 2 ||
                        (info->layer_description == 3 && info->version_x == MPEG_1)) ? 2 : 1;
    int32 blockSteps = (info->layer_description == 1) ? 12 : FILTERBANK_BANDS;

    int32 outputFrameSize = numBlocks * SUBBANDS_NUMBER * blockSteps * pVars->outputChannels;


    /*
     *  Check if output buffer has enough room to hold output PCM
     *
     *  microMP3 CHANGE: this function no longer writes PCM; it leaves the
     *  frame's output pending for pvmp3_synthesize(), which writes it in time
     *  steps of SUBBANDS_NUMBER samples per channel (a caller with less room
     *  takes a step through pvmp3_stepBuffer()). The output buffer only has
     *  to hold one sample per channel, so the frame is never consumed by a
     *  caller that could not take any of its output. On success
     *  outputFrameSize reports the whole frame's PCM (all channels), now
     *  pending.
     */
    if (pExt->outputFrameSize >= pVars->outputChannels)
    {
        pExt->outputFrameSize = outputFrameSize;
    }
    else
    {
        pExt->outputFrameSize = 0;
        return OUTPUT_BUFFER_TOO_SMALL;
    }


    pChVars[ LEFT] = &pVars->perChan[ LEFT];
    pChVars[RIGHT] = &pVars->perChan[RIGHT];

    /* microMP3 CHANGE: with mono output, the right channel has only its lines */
    int32 *lines[CHAN];
    int32 used_lines[CHAN];
    lines[ LEFT] = pvmp3_channel_lines(pVars, LEFT);
    lines[RIGHT] = pvmp3_channel_lines(pVars, RIGHT);




    if (info->error_protection)
    {
        /*
         *  Get crc content
         */
        sent_crc = getUpTo17bits(&pVars->inputStream, 16);
    }


#ifdef MICRO_MP3_LAYER12
    if (info->layer_description != 3)
    {
        errorCode = (info->layer_description == 2) ?
                    pvmp3_decode_layer2(pExt, pVars, info, computed_crc, sent_crc) :
                    pvmp3_decode_layer1(pExt, pVars, info, computed_crc, sent_crc);
        if (errorCode != NO_DECODING_ERROR)
        {
            pExt->outputFrameSize = 0;
            return errorCode;
        }
    }
    else  /* Layer III */
#endif
    {
        int32 gr;
        int32 ch;
        uint32 main_data_end;
        int32 bytes_to_discard;

        /*
         * Side Information must be extracted from the bitstream and store for use
         * during the decoded of the associated frame
         */

        if (pVars->inputStream.inputBufferCurrentLength <= SHORT_FRAME_BYTES)
        {
            /* microMP3 ADDITION: leave room for getNbits()'s prefetch (see above) */
            uint8 padded_frame[SHORT_FRAME_BYTES + 3] = {0};
            pv_memcpy(padded_frame, pVars->inputStream.pBuffer,
                      pVars->inputStream.inputBufferCurrentLength);
            tmp3Bits padded_stream = pVars->inputStream;
            padded_stream.pBuffer = padded_frame;
            errorCode = pvmp3_get_side_info(&padded_stream,
                                            &pVars->sideInfo,
                                            info,
                                            &computed_crc);
            pVars->inputStream.usedBits = padded_stream.usedBits;
        }
        else
        {
            errorCode = pvmp3_get_side_info(&pVars->inputStream,
                                            &pVars->sideInfo,
                                            info,
                                            &computed_crc);
        }

        if (errorCode != NO_DECODING_ERROR)
        {
            pExt->outputFrameSize = 0;
            return errorCode;
        }

        /*
         *  If CRC was sent, check that matches the one got while parsing data
         *  disable crc if this is the desired mode
         */
        if (info->error_protection)
        {
            if ((computed_crc != sent_crc) && pExt->crcEnabled)
            {
                crc_error_count++;
            }
        }

        /*
         * main data (scalefactors, Huffman coded, etc,) are not necessarily located
         * adjacent to the side-info. Beginning of main data is located using
         * field "main_data_begin" of the current frame. The length does not include
         * header and side info.
         * "main_data_begin" points to the first bit of main data of a frame. It is a negative
         * offset in bytes from the first byte of the sync word
         * main_data_begin = 0  <===> main data start rigth after side info.
         */

        int32 temp = pvmp3_get_main_data_size(info, pVars);


        /*
         *  Check if available data holds a full frame, if not flag an error
         */

        if ((uint32)pVars->predicted_frame_size > pVars->inputStream.inputBufferCurrentLength)
        {
            pExt->outputFrameSize = 0;
            return NO_ENOUGH_MAIN_DATA_ERROR;
        }

        /*
         *  Fill in internal circular buffer
         */
        fillMainDataBuf(pVars, temp);


        main_data_end = pVars->mainDataStream.usedBits >> 3; /* in bytes */
        if ((main_data_end << 3) < pVars->mainDataStream.usedBits)
        {
            main_data_end++;
            pVars->mainDataStream.usedBits = main_data_end << 3;
        }


        bytes_to_discard = pVars->frame_start - pVars->sideInfo.main_data_begin - main_data_end;


        if (main_data_end > BUFSIZE)   /* check overflow on the buffer */
        {
            pVars->frame_start -= BUFSIZE;

            pVars->mainDataStream.usedBits -= (BUFSIZE << 3);
        }

        pVars->frame_start += temp;


        if (bytes_to_discard < 0 || crc_error_count)
        {
            /*
             *  Not enough data to decode, then we should avoid reading this
             *  data ( getting/ignoring sido info and scale data)
             *  Main data could be located in the previous frame, so an unaccounted
             *  frame can cause incorrect processing
             *  Just run the polyphase filter to "clean" the history buffer
             */
            errorCode = NO_ENOUGH_MAIN_DATA_ERROR;

            /*
             *  Clear the input to these filters
             */

            pv_memset((void*)lines[RIGHT],
                      0,
                      SUBBANDS_NUMBER*FILTERBANK_BANDS*sizeof(lines[RIGHT][0]));

            pv_memset((void*)lines[ LEFT],
                      0,
                      SUBBANDS_NUMBER*FILTERBANK_BANDS*sizeof(lines[ LEFT][0]));

            /*  clear circular buffers, to avoid any glitch */
            for (int32 c = 0; c < pVars->historyChannels; c++)
            {
                pv_memset((void*)&pChVars[c]->circ_buffer[576],
                          0,
                          480*sizeof(pChVars[c]->circ_buffer[0]));
            }

            /*
             * microMP3 FIX: also clear the IMDCT overlap-add history.
             * Upstream left it holding the previous frame's tail, so a
             * "muted" frame still emitted stale audio through granule 0 and
             * the next real frame overlap-added against wrong history; the
             * two effects stacked into a transient louder than the signal.
             * With the overlap cleared the muted frame is silent and the
             * next frame fades in from clean state.
             */
            for (int32 c = 0; c < pVars->historyChannels; c++)
            {
                pv_memset((void*)pChVars[c]->overlap,
                          0,
                          SUBBANDS_NUMBER*FILTERBANK_BANDS*sizeof(pChVars[c]->overlap[0]));
                pChVars[c]->overlap_bands = 0;
            }

            used_lines[ LEFT] = 575;
            used_lines[RIGHT] = 575;

        }
        else
        {
            pVars->mainDataStream.usedBits += (bytes_to_discard << 3);
        }

        /*
         *  if (fr_ps->header->version_x == MPEG_1), use 2 granules, otherwise just 1
         */
        for (gr = 0; gr < (1 + !(info->version_x)); gr++)
        {
            /*
             * microMP3 ADDITION: mixing to mono. Channels with the same
             * transforms are mixed before them, others after the IMDCT. Mid/side
             * stereo without intensity needs no mixing at all: mono is the mid
             * channel / sqrt(2), so the side channel's lines are not even
             * decoded. The factor is two steps of global_gain (2^(1/4) each).
             * Its scalefactors are still read: a later granule that needs the
             * side channel may take them over.
             */
            bool mix_first = downmix &&
                             pvmp3_same_transform(&pVars->sideInfo.ch[ LEFT].gran[gr],
                                                  &pVars->sideInfo.ch[RIGHT].gran[gr]);
            bool mid_only  = mix_first && info->mode == MPG_MD_JOINT_STEREO &&
                             (info->mode_ext & 0x3) == 0x2;
            int32 transformChannels = mix_first ? 1 : pVars->num_channels;

            if (errorCode != NO_ENOUGH_MAIN_DATA_ERROR)
            {
                if (mid_only)
                {
                    pVars->sideInfo.ch[LEFT].gran[gr].global_gain -= 2;
                }

                for (ch = 0; ch < pVars->num_channels; ch++)
                {
                    int32 part2_start = pVars->mainDataStream.usedBits;

                    if (info->version_x == MPEG_1)
                    {

                        pvmp3_get_scale_factors(&pVars->scaleFactors[ch],
                                                &pVars->sideInfo,
                                                gr,
                                                ch,
                                                &pVars->mainDataStream);
                    }
                    else
                    {
                        int32 * tmp = pVars->Scratch_mem;
                        pvmp3_mpeg2_get_scale_factors(&pVars->scaleFactors[ch],
                                                      &pVars->sideInfo,
                                                      gr,
                                                      ch,
                                                      info,
                                                      (uint32 *)tmp,
                                                      &pVars->mainDataStream);
                    }

                    if (mid_only && ch == RIGHT)
                    {
                        pVars->mainDataStream.usedBits =
                            part2_start + pVars->sideInfo.ch[RIGHT].gran[gr].part2_3_length;
                        break;
                    }

                    used_lines[ch] = pvmp3_huffman_parsing(lines[ch],
                                                   &pVars->sideInfo.ch[ch].gran[gr],
                                                   pVars,
                                                   part2_start,
                                                   info);


                    pvmp3_dequantize_sample(lines[ch],
                                            &pVars->scaleFactors[ch],
                                            &pVars->sideInfo.ch[ch].gran[gr],
                                            used_lines[ch],
                                            info);




                }   /* for (ch=0; ch<stereo; ch++)  */

                if (pVars->num_channels == 2 && !mid_only)
                {

                    int32 used_freq_lines = (used_lines[ LEFT]  >
                                             used_lines[RIGHT]) ?
                                            used_lines[ LEFT]  :
                                            used_lines[RIGHT];

                    used_lines[ LEFT] = used_freq_lines;
                    used_lines[RIGHT] = used_freq_lines;

                    if (info->version_x == MPEG_1)
                    {
                        pvmp3_stereo_proc(lines[ LEFT],
                                          lines[RIGHT],
                                          &pVars->scaleFactors[RIGHT],
                                          &pVars->sideInfo.ch[LEFT].gran[gr],
                                          used_freq_lines,
                                          info);
                    }
                    else
                    {
                        int32 * tmp = pVars->Scratch_mem;
                        pvmp3_mpeg2_stereo_proc(lines[ LEFT],
                                                lines[RIGHT],
                                                &pVars->scaleFactors[RIGHT],
                                                &pVars->sideInfo.ch[ LEFT].gran[gr],
                                                &pVars->sideInfo.ch[RIGHT].gran[gr],
                                                (uint32 *)tmp,
                                                used_freq_lines,
                                                info);
                    }

                    if (mix_first)
                    {
                        pvmp3_downmix(lines[ LEFT],
                                      lines[RIGHT],
                                      used_freq_lines);
                    }
                    else if (downmix)
                    {
                        pvmp3_downmix_halve(lines[ LEFT], used_freq_lines);
                        pvmp3_downmix_halve(lines[RIGHT], used_freq_lines);
                    }
                }

            } /* if ( errorCode != NO_ENOUGH_MAIN_DATA_ERROR) */

            for (ch = 0; ch < transformChannels; ch++)
            {

                pvmp3_reorder(lines[ch],
                              &pVars->sideInfo.ch[ch].gran[gr],
                              &used_lines[ch],
                              info,
                              pVars->Scratch_mem);

                pvmp3_alias_reduction(lines[ch],
                                      &pVars->sideInfo.ch[ch].gran[gr],
                                      &used_lines[ch],
                                      info);


                /*
                 *   IMDCT
                 */
                /* set mxposition
                 * In case of mixed blocks, # of bands with long
                 * blocks (2 or 4) else 0
                 */
                uint16 mixedBlocksLongBlocks = 0; /*  0 = long or short, 2=mixed, 4=mixed 2.5@8000 */
                if (pVars->sideInfo.ch[ch].gran[gr].mixed_block_flag &&
                        pVars->sideInfo.ch[ch].gran[gr].window_switching_flag)
                {
                    if ((info->version_x == MPEG_2_5) && (info->sampling_frequency == 2))
                    {
                        mixedBlocksLongBlocks = 4; /* mpeg2.5 @ 8 KHz */
                    }
                    else
                    {
                        mixedBlocksLongBlocks = 2;
                    }
                }

                if (downmix && ch == RIGHT)
                {
                    pvmp3_downmix_imdct(pChVars[LEFT],
                                        lines[RIGHT],
                                        pVars->sideInfo.ch[RIGHT].gran[gr].block_type,
                                        mixedBlocksLongBlocks,
                                        used_lines[RIGHT],
                                        pVars->Scratch_mem);
                }
                else
                {
                    pvmp3_imdct_synth(lines[ch],
                                      pChVars[ch]->overlap,
                                      &pChVars[ch]->overlap_bands,
                                      pVars->sideInfo.ch[ch].gran[gr].block_type,
                                      mixedBlocksLongBlocks,
                                      used_lines[ch],
                                      pVars->Scratch_mem);

                    if (transformChannels > pVars->synthChannels)
                    {
                        continue;   /* the right channel is still to be added */
                    }
                }

                /*
                 *   Polyphase synthesis
                 *
                 *   microMP3 CHANGE: upstream synthesized each granule of each
                 *   channel here, straight into the output buffer. Only
                 *   granule 0's equalizer runs here now: it moves the granule
                 *   from work_buf_int32 into circ_buffer, which frees
                 *   work_buf_int32 for granule 1. The time steps are written
                 *   later by pvmp3_synthesize(), for all channels together.
                 *   Granule 1's equalizer has to wait until granule 0's last
                 *   step: it overwrites the part of circ_buffer that granule
                 *   0's steps read. Until then granule 1 waits in
                 *   work_buf_int32, which nothing else touches. All bitstream
                 *   reading stays in this call, so nothing refers to the
                 *   caller's input once it returns.
                 */
                if (gr == 0)
                {
                    pvmp3_poly_phase_synthesis_start(pChVars[downmix ? LEFT : ch],
                                                     pExt->equalizerType,
                                                     blockSteps);
                }


            }/* end ch loop */

        }  /*   for (gr=0;gr<Max_gr;gr++)  */

        /*
         * skip ancillary data
         *
         * microMP3 CHANGE: upstream skipped it only for a frame that is not
         * free format, whose length it did not know. A free-format frame's
         * length now comes from the caller, so predicted_frame_size holds it
         * and its ancillary data is skipped too.
         */
        int32 ancillary_data_lenght = pVars->predicted_frame_size << 3;

        ancillary_data_lenght  -= pVars->inputStream.usedBits;

        if (ancillary_data_lenght > 0)
        {
            pVars->inputStream.usedBits += ancillary_data_lenght;
        }

        /*
         *  This overrides a possible NO_ENOUGH_MAIN_DATA_ERROR
         */
        errorCode = NO_DECODING_ERROR;

    }
    /*
     * microMP3 CHANGE: upstream's final else (any other layer: return
     * UNSUPPORTED_LAYER) is gone; unsupported layers are rejected right after
     * the header now, so only Layer III reaches the branch above.
     */

    pExt->inputBufferUsedLength = pVars->inputStream.usedBits >> 3;
    pExt->totalNumberOfBitsUsed += pVars->inputStream.usedBits;
    pExt->version = info->version_x;
    pExt->samplingRate = mp3_s_freq[info->version_x][info->sampling_frequency];
    /*
     * microMP3 CHANGE: a free-format frame's bitrate comes from its length
     * (the bitrate table has no entry for bitrate index 0).
     */
#ifdef MICRO_MP3_FREE_FORMAT
    if (IS_FREE_FORMAT(info))
    {
        pExt->bitRate = pvmp3_free_format_bitrate(info);
    }
    else
#endif
    {
#ifdef MICRO_MP3_LAYER12
        pExt->bitRate = (info->layer_description == 3) ?
                        mp3_bitrate[pExt->version][info->bitrate_index] :
                        pvmp3_layer12_bitrate(info->layer_description, info->version_x,
                                              info->bitrate_index);
#else
        pExt->bitRate = mp3_bitrate[pExt->version][info->bitrate_index];
#endif
    }


    /*
     *  Always verify buffer overrun condition
     */

    if (pExt->inputBufferUsedLength > pExt->inputBufferCurrentLength)
    {
        pExt->outputFrameSize = 0;
        errorCode = NO_ENOUGH_MAIN_DATA_ERROR;
    }
    else
    {
        /*
         *  microMP3 CHANGE: the frame's PCM is now pending, starting at
         *  granule 0, step 0. pvmp3_synthesize() writes it out.
         */
        pVars->synthGranulesLeft = numBlocks;
        pVars->synthStep         = 0;
        pVars->synthBlockSteps   = blockSteps;
        pVars->synthEqualizer    = pExt->equalizerType;

        /* only here, as a rejected frame leaves the histories alone */
        if (pVars->synthChannels < pVars->outputChannels)
        {
            pVars->monoHistory = 1;
            if (info->layer_description == 3)
            {
                pVars->monoOverlap = 1;
            }
        }
    }

    return errorCode;

}


/*----------------------------------------------------------------------------
; FUNCTION CODE
----------------------------------------------------------------------------*/

/*
 * microMP3 CHANGE: write up to maxSteps time steps of the pending frame's PCM
 * (SUBBANDS_NUMBER samples per channel each, interleaved) to pOutBuffer,
 * resuming where the previous call stopped. Returns the steps written: fewer
 * than maxSteps only when the frame runs out. A frame is synthGranulesLeft
 * blocks of synthBlockSteps steps (a block is a Layer III granule): 2 x 18 for
 * MPEG-1 Layer III and Layer II, 1 x 18 for MPEG-2/2.5 Layer III, 1 x 12 for
 * Layer I.
 *
 * Each step is written for every channel before the next call, so the output
 * always ends on a whole number of interleaved steps. At the end of a block
 * the filterbank history is kept, and block 1's equalizer runs (see
 * pvmp3_framedecoder()) with the equalizer the frame was decoded with.
 */
int32 pvmp3_synthesize(void *pMem, int16 *pOutBuffer, int32 maxSteps)
{
    tmp3dec_file *pVars = (tmp3dec_file *)pMem;
    int32 numChannels = pVars->synthChannels;
    int32 outChannels = pVars->outputChannels;
    int32 written = 0;

    while (written < maxSteps && pVars->synthGranulesLeft > 0)
    {
        int32 blockSteps = pVars->synthBlockSteps;
        int32 first = pVars->synthStep;
        int32 last  = first + (maxSteps - written);
        if (last > blockSteps)
        {
            last = blockSteps;
        }

        for (int32 ch = 0; ch < numChannels; ch++)
        {
            pvmp3_poly_phase_synthesis_steps(&pVars->perChan[ch],
                                             outChannels,
                                             first,
                                             last,
                                             &pOutBuffer[ch]);
        }
        if (numChannels < outChannels)
        {
            /* mono as stereo: the right channel is a copy */
            int32 samples = (last - first) * SUBBANDS_NUMBER;
            for (int32 i = 0; i < samples; i++)
            {
                pOutBuffer[2 * i + 1] = pOutBuffer[2 * i];
            }
        }
        pOutBuffer += (last - first) * outChannels * SUBBANDS_NUMBER;
        written    += last - first;

        if (last < blockSteps)
        {
            pVars->synthStep = last;
            break;
        }

        /* end of the granule */
        pVars->synthStep = 0;
        pVars->synthGranulesLeft--;
        for (int32 ch = 0; ch < numChannels; ch++)
        {
            pvmp3_poly_phase_synthesis_finish(&pVars->perChan[ch], blockSteps);
            if (pVars->synthGranulesLeft > 0)
            {
                pvmp3_poly_phase_synthesis_start(&pVars->perChan[ch],
                                                 (e_equalization)pVars->synthEqualizer,
                                                 blockSteps);
            }
        }
    }

    return written;
}

/*
 * microMP3: where pvmp3_synthesize() can write one time step (SUBBANDS_NUMBER
 * samples per channel, interleaved) that the caller hands out in pieces. The
 * memory is Scratch_mem, which pvmp3_framedecoder() overwrites: a step written
 * here stays valid only until the next frame is decoded.
 */
int16 *pvmp3_stepBuffer(void *pMem)
{
    tmp3dec_file *pVars = (tmp3dec_file *)pMem;

    return pVars->stepBuffer;
}


/*----------------------------------------------------------------------------
; FUNCTION CODE
----------------------------------------------------------------------------*/

void fillMainDataBuf(void  *pMem, int32 temp)
{
    tmp3dec_file   *pVars = (tmp3dec_file *)pMem;


    int32 offset = (pVars->inputStream.usedBits) >> INBUF_ARRAY_INDEX_SHIFT;

    /*
     * microMP3 FIX: bound the read against the caller's inputBufferCurrentLength.
     * pvmp3 was written assuming pInputBuffer is a BUFSIZE-byte circular buffer,
     * so the original code only bounds-checks against BUFSIZE. The micro-mp3
     * wrapper hands pvmp3 either a caller-owned slice (zero-copy direct path)
     * or its internal buffer; in both cases BUFSIZE is an overcommit
     * and adversarial side-info can drive offset+temp past the real allocation.
     * Clamp temp so no read ever reaches past inputBufferCurrentLength. Downstream
     * Huffman/dequant parsing will then produce a garbage-data error we report
     * as MP3_DECODE_ERROR. Found by libFuzzer + ASan.
     */
    {
        int32 avail = (int32)pVars->inputStream.inputBufferCurrentLength;
        if (offset >= avail)
        {
            temp = 0;
        }
        else if (temp > avail - offset)
        {
            temp = avail - offset;
        }
    }

    /*
     *  microMP3 NOTE: upstream wrapped the *input*-buffer read at BUFSIZE here,
     *  assuming the caller supplied a BUFSIZE-byte circular buffer. The
     *  micro-mp3 wrapper instead hands pvmp3 a flat, non-circular slice: the
     *  clamp above bounds temp to inputBufferCurrentLength - offset, and the
     *  wrapper never sets inputBufferCurrentLength above MP3_INPUT_BUFFER_SIZE
     *  or one frame, both below BUFSIZE (see pvmp3_dec_defs.h). So
     *  (offset + temp) < BUFSIZE always holds and the input read never wraps.
     *  The upstream input-wrapping branch was therefore dead -- and wrong for a
     *  flat buffer anyway -- so it is removed. The main-data ring still wraps,
     *  handled below.
     */
if (temp <= 0)
{
    return;
}
uint8 * ptr = pVars->inputStream.pBuffer + offset;

    offset = pVars->mainDataStream.offset;

    /*
     *  Check if main data circular buffer boundaries need to be enforced
     */
    if ((offset + temp) < BUFSIZE)
    {
        pv_memcpy((pVars->mainDataStream.pBuffer + offset), ptr, temp*sizeof(uint8));
        pVars->mainDataStream.offset += temp;
    }
    else
    {
        /*
         * The main-data ring wraps within this copy. Since the source
         * ptr[0..temp-1] is contiguous and temp < BUFSIZE, the write spans
         * the ring at most once: copy the tail of the ring, then the part
         * that wraps to the front. Two bulk copies of exactly `temp` source
         * bytes total. With a BUFSIZE of 2048 this wrap is common, so keeping
         * it a memcpy (rather than a byte loop) matters.
         *
         * microMP3 FIX: upstream's unrolled two-at-a-time loop pre-read a
         * byte before the loop and re-read at the end of every iteration, so
         * the tail iteration read one byte past `temp`. Valid streams left
         * trailing input slack so it went unnoticed; libFuzzer + ASan caught
         * it when a frame ended at the caller's allocation. The split copy
         * keeps the read bounded to exactly `temp`.
         */
        int32 first = BUFSIZE - offset;  /* bytes from offset to the ring end */
        pv_memcpy(pVars->mainDataStream.pBuffer + offset, ptr, first * sizeof(uint8));
        pv_memcpy(pVars->mainDataStream.pBuffer, ptr + first, (temp - first) * sizeof(uint8));
        pVars->mainDataStream.offset = module(offset + temp, BUFSIZE);
    }


    pVars->inputStream.usedBits += (temp) << INBUF_ARRAY_INDEX_SHIFT;
}




/*----------------------------------------------------------------------------
; FUNCTION CODE
----------------------------------------------------------------------------*/

/*
 * microMP3 CHANGE: takes the output channel count the decoder is made for
 * (outputChannels in tPVMP3DecoderExternal). Mono output keeps no history for the
 * right channel, whose spectrum is mixed into the left one's, so the state ends
 * before it.
 */
uint32 pvmp3_decoderMemRequirements(int32 outputChannels)
{
    if (outputChannels == 1)
    {
        return (uint32)(offsetof(tmp3dec_file, mono) + sizeof(((tmp3dec_file *)0)->mono));
    }
    return (uint32) sizeof(tmp3dec_file);
}



/*----------------------------------------------------------------------------
; FUNCTION CODE
----------------------------------------------------------------------------*/

void pvmp3_InitDecoder(tPVMP3DecoderExternal *pExt,
                       void  *pMem)
{

    tmp3dec_file      *pVars;

    pVars = (tmp3dec_file *)pMem;

    /*
     *  microMP3 FIX: zero the whole decoder state, as AOSP does, instead of
     *  the few fields upstream cleared here. The memory comes from plain
     *  malloc, so any field the decoder reads before writing would otherwise
     *  hold whatever the allocation held. This also covers num_channels,
     *  mainDataStream.offset and mainDataBuffer, which upstream cleared one
     *  by one.
     */
    pv_memset(pVars, 0, pvmp3_decoderMemRequirements(pExt->outputChannels));
    pVars->historyChannels = (pExt->outputChannels == 1) ? 1 : CHAN;

    pExt->totalNumberOfBitsUsed = 0;
    pExt->inputBufferCurrentLength = 0;
    pExt->inputBufferUsedLength    = 0;


    pVars->inputStream.pBuffer = pExt->pInputBuffer;

    /*
     *  Initialize polysynthesis circular buffer mechanism
     */
    /* clear buffers */

    pvmp3_resetDecoder(pMem);

}


/*----------------------------------------------------------------------------
; FUNCTION CODE
----------------------------------------------------------------------------*/


void pvmp3_resetDecoder(void  *pMem)
{

    tmp3dec_file      *pVars;
    tmp3dec_chan      *pChVars[CHAN];

    pVars = (tmp3dec_file *)pMem;
    pChVars[ LEFT] = &pVars->perChan[ LEFT];
    pChVars[RIGHT] = &pVars->perChan[RIGHT];

    pVars->frame_start = 0;

    pVars->mainDataStream.offset = 0;

    pVars->mainDataStream.pBuffer =  pVars->mainDataBuffer;
    pVars->mainDataStream.usedBits = 0;


    pVars->inputStream.usedBits = 0; // in bits

    /* microMP3 CHANGE: no frame output pending */
    pVars->synthGranulesLeft = 0;
    pVars->synthStep = 0;
    pVars->synthBlockSteps = FILTERBANK_BANDS;
    pVars->synthEqualizer = flat;


    /*
     *  Initialize polysynthesis circular buffer mechanism
     */

    for (int32 ch = 0; ch < pVars->historyChannels; ch++)
    {
        pv_memset((void*)&pChVars[ch]->circ_buffer[576],
                  0,
                  480*sizeof(pChVars[ch]->circ_buffer[0]));
        pv_memset((void*)pChVars[ch]->overlap,
                  0,
                  SUBBANDS_NUMBER*FILTERBANK_BANDS*sizeof(pChVars[ch]->overlap[0]));
        pChVars[ch]->overlap_bands = 0;
    }

    /*
     *  Clear all the structures
     */


    pv_memset((void*)&pVars->scaleFactors[RIGHT],
              0,
              sizeof(mp3ScaleFactors));

    pv_memset((void*)&pVars->scaleFactors[LEFT],
              0,
              sizeof(mp3ScaleFactors));

    pv_memset((void*)&pVars->sideInfo,
              0,
              sizeof(mp3SideInfo));

    pv_memset((void*)&pVars->sideInfo,
              0,
              sizeof(mp3SideInfo));

}
