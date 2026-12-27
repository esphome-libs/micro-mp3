/*
 * microMP3 ADDITION: mix stereo to mono ahead of the filterbanks. Not part of
 * upstream OpenCore, which has no downmix.
 *
 * The filterbanks are linear, so mixing their input equals mixing the PCM, and
 * leaves one channel to transform. Mono is (left + right) / 2.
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

#ifndef PVMP3_DOWNMIX_H
#define PVMP3_DOWNMIX_H

#include "pvmp3_audio_type_defs.h"
#include "pvmp3_dec_defs.h"
#include "mp3_mem_funcs.h"
#include "s_tmp3dec_chan.h"

/* left = (left + right) / 2, each halved first so that the sum cannot overflow */
static inline void pvmp3_downmix(int32 *left, const int32 *right, int32 count)
{
    for (int32 i = 0; i < count; i++)
    {
        left[i] = (left[i] >> 1) + (right[i] >> 1);
    }
}

/* Whether a granule's two channels go through the same transforms */
static inline bool pvmp3_same_transform(const granuleInfo *left, const granuleInfo *right)
{
    /* mixed_block_flag is only set by a granule with window switching */
    uint32 left_mixed  = left->window_switching_flag  ? left->mixed_block_flag  : 0;
    uint32 right_mixed = right->window_switching_flag ? right->mixed_block_flag : 0;

    return left->block_type == right->block_type && left_mixed == right_mixed;
}

/*
 * A granule whose channels need different transforms is halved before them and
 * added up after them, IMDCT output and overlap both. The left channel's
 * overlap is the mix's. The right one's is zero between granules, so what it
 * holds here is this granule's alone.
 */
static inline void pvmp3_downmix_halve(int32 *lines, int32 count)
{
    for (int32 i = 0; i < count; i++)
    {
        lines[i] >>= 1;
    }
}

static inline void pvmp3_downmix_add_transformed(tmp3dec_chan *left, tmp3dec_chan *right)
{
    int32 overlap = right->overlap_bands * FILTERBANK_BANDS;

    for (int32 i = 0; i < SUBBANDS_NUMBER * FILTERBANK_BANDS; i++)
    {
        left->work_buf_int32[i] += right->work_buf_int32[i];
    }
    for (int32 i = 0; i < overlap; i++)
    {
        left->overlap[i] += right->overlap[i];
    }
    pv_memset(right->overlap, 0, overlap * sizeof(right->overlap[0]));

    if (left->overlap_bands < right->overlap_bands)
    {
        left->overlap_bands = right->overlap_bands;
    }
    right->overlap_bands = 0;
}

#endif
