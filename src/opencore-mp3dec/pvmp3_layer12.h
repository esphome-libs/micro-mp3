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

#ifndef PVMP3_LAYER12_H
#define PVMP3_LAYER12_H

#include "pvmp3_audio_type_defs.h"
#include "pvmp3_dec_defs.h"
#include "pvmp3decoder_api.h"
#include "s_tmp3dec_file.h"

#ifdef __cplusplus
extern "C"
{
#endif

    /*
     * Bitrate in kbps for a Layer I or II header (layer 1 or 2), or 0 for
     * free format, the reserved index 15, and MPEG 2.5 (which defines Layer
     * III only).
     */
    int32 pvmp3_layer12_bitrate(int32 layer, int32 version_x, int32 bitrate_index);

    /*
     * Frame length in bytes of a Layer I or II frame, including the header and
     * any padding slot: for free format, the length the caller measured
     * (info->free_frame_length). 0 if it has none (free format with no length
     * given, reserved bitrate index, MPEG 2.5).
     */
    int32 pvmp3_layer12_frame_length(const mp3Header *info);

    /*
     * Decode the body of one Layer II frame. The header (and, when
     * error_protection is set, the 16-bit CRC word) has been read from
     * pVars->inputStream; computed_crc holds the CRC over the header so far.
     *
     * The frame's 36 time steps are left for pvmp3_synthesize() in the same
     * form a Layer III frame leaves its two granules: steps 0-17 equalized into
     * circ_buffer, steps 18-35 waiting in work_buf_int32. On return
     * pVars->inputStream.usedBits points past the frame. A frame whose CRC does
     * not match decodes as silence when crcEnabled is set, like Layer III.
     *
     * Returns NO_ENOUGH_MAIN_DATA_ERROR if the buffer does not hold the whole
     * frame (nothing is changed), UNSUPPORTED_FREE_BITRATE for free format
     * with no length given, SIDE_INFO_ERROR for an over-allocated frame (its
     * fields run past its end; the frame is dropped and the filterbank
     * history cleared),
     * NO_DECODING_ERROR otherwise.
     */
    ERROR_CODE pvmp3_decode_layer2(tPVMP3DecoderExternal *pExt,
                                   tmp3dec_file          *pVars,
                                   const mp3Header       *info,
                                   uint32                computed_crc,
                                   uint32                sent_crc);

    /*
     * Decode the body of one Layer I frame, as pvmp3_decode_layer2() does. A
     * Layer I frame is one block of 12 time steps (384 samples per channel),
     * equalized into circ_buffer. A forbidden bit allocation (15) is treated
     * like an over-allocated frame.
     */
    ERROR_CODE pvmp3_decode_layer1(tPVMP3DecoderExternal *pExt,
                                   tmp3dec_file          *pVars,
                                   const mp3Header       *info,
                                   uint32                computed_crc,
                                   uint32                sent_crc);

#ifdef __cplusplus
}
#endif

#endif /* PVMP3_LAYER12_H */
