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

   Filename: pvmp3_decode_header.cpp

     Date: 09/21/2007

------------------------------------------------------------------------------
 REVISION HISTORY


 Description:

------------------------------------------------------------------------------
 INPUT AND OUTPUT DEFINITIONS

Input
    tbits  *inputStream,        bit stream
    mp3Header  *info,
    uint32 *crc
 Returns

    mp3Header  *info,           structure holding the parsed mp3 header info
    uint32 *crc                 initialized crc computation


------------------------------------------------------------------------------
 FUNCTION DESCRIPTION

    gets mp3 header information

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

#include "pvmp3_decode_header.h"
#include "pvmp3_crc.h"
#include "pvmp3_getbits.h"
#include "pvmp3_seek_synch.h"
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

ERROR_CODE pvmp3_decode_header(tmp3Bits  *inputStream,
                               mp3Header  *info,
                               uint32 *crc)
{

    ERROR_CODE err = NO_DECODING_ERROR;
    uint32  temp;

    /*
     *  Require enough bytes for the header parse below. Its last read,
     *  getNbits(21) at bit offset 11, prefetches a 4-byte word starting at byte
     *  1 and so touches byte 4: five bytes must be present. The complete frame
     *  is validated downstream in pvmp3_framedecoder (predicted_frame_size vs
     *  inputBufferCurrentLength) before any main-data read. Five is below the
     *  smallest valid Layer III frame, 24 bytes (8 kbps MPEG2 at 24 kHz), so no
     *  valid frame is rejected.
     *
     *  microMP3 FIX: floor is 5; upstream uses SYNC_WORD_LNGTH + 21 (32).
     */
    if (inputStream->inputBufferCurrentLength < 5)
    {
        return NO_ENOUGH_MAIN_DATA_ERROR;
    }

    /*
     *  MPEG Audio Version ID
     */
    temp = getUpTo17bits(inputStream, SYNC_WORD_LNGTH);
    if ((temp & SYNC_WORD) != SYNC_WORD)
    {
        err = pvmp3_header_sync(inputStream);

        if (err != NO_DECODING_ERROR)
        {
            return err;
        }
    }

    temp = getNbits(inputStream, 21);   // to avoid multiple bitstream accesses


    switch (temp >> 19)  /* 2 */
    {
        case 0:
            info->version_x = MPEG_2_5;
            break;
        case 2:
            info->version_x = MPEG_2;
            break;
        case 3:
            info->version_x = MPEG_1;
            break;
        default:
            info->version_x = INVALID_VERSION;
            err = UNSUPPORTED_LAYER;
            break;
    }

    info->layer_description  = 4 - ((temp << 13) >> 30);  /* 2 */
    info->error_protection   =  !((temp << 15) >> 31);  /* 1 */

    if (info->error_protection)
    {
        *crc = 0xffff;           /* CRC start value */
        calculate_crc((temp << 16) >> 16, 16, crc);
    }

    info->bitrate_index      = (temp << 16) >> 28;  /* 4 */
    info->sampling_frequency = (temp << 20) >> 30;  /* 2 */
    info->padding            = (temp << 22) >> 31;  /* 1 */
    info->extension          = (temp << 23) >> 31;  /* 1 */
    info->mode               = (temp << 24) >> 30;  /* 2 */
    info->mode_ext           = (temp << 26) >> 30;  /* 2 */
    info->copyright          = (temp << 27) >> 31;  /* 1 */
    info->original           = (temp << 28) >> 31;  /* 1 */
    info->emphasis           = (temp << 30) >> 30;  /* 2 */


    /*
     * microMP3 FIX: also reject bitrate_index == 15 ("reserved/invalid"
     * per the MP3 spec). mp3_bitrate is declared as int16[3][15], so
     * indexing it with 15 is a guaranteed out-of-bounds read and was
     * reached via pvmp3_get_main_data_size on an adversarial stream.
     * Found by UBSan fuzzing.
     *
     * microMP3 CHANGE: with MICRO_MP3_FREE_FORMAT, free format (bitrate_index
     * 0) is not rejected here. Its frame length comes from the caller instead
     * (tPVMP3DecoderExternal.freeFormatFrameLength), and pvmp3_framedecoder()
     * rejects a free-format frame the caller gave no length for.
     */
    info->free_frame_length = 0;
    if ((!info->bitrate_index && !IS_FREE_FORMAT(info)) || info->bitrate_index == 15 ||
            info->sampling_frequency == 3)
    {
        err = UNSUPPORTED_FREE_BITRATE;
    }

    return(err);
}


#ifdef MICRO_MP3_FREE_FORMAT
/*
 * microMP3 ADDITION: a frame holds samples_per_frame / 8 bytes per (bit/s per
 * Hz) of bitrate: 1152 / 8 = 144 for Layer II and MPEG-1 Layer III, 72 for
 * MPEG-2/2.5 Layer III, and 384 / 8 = 48 for Layer I. Inverted here for the
 * bitrate of a free-format frame, whose length is known instead.
 */
int32 pvmp3_free_format_bitrate(const mp3Header *info)
{
    int32 padding_bytes = info->padding ? ((info->layer_description == 1) ? 4 : 1) : 0;
    int32 bytes = info->free_frame_length - padding_bytes;
    if (bytes <= 0 || info->version_x < MPEG_1 || info->version_x > MPEG_2_5 ||
            info->sampling_frequency < 0 || info->sampling_frequency > 2)
    {
        return 0;
    }

    int32 bytes_per_kbps_khz;
    if (info->layer_description == 1)
    {
        bytes_per_kbps_khz = 48;
    }
    else if (info->layer_description == 2 || info->version_x == MPEG_1)
    {
        bytes_per_kbps_khz = 144;
    }
    else
    {
        bytes_per_kbps_khz = 72;
    }

    /* pvmp3_framedecoder() bounds the length by BUFSIZE (4096) and the rate is
     * at most 48000, so the product fits an int32 */
    int32 den = bytes_per_kbps_khz * 1000;
    return (bytes * mp3_s_freq[info->version_x][info->sampling_frequency] + (den >> 1)) / den;
}
#endif
