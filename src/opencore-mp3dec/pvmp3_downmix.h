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
#include "pvmp3_imdct_synth.h"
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
 * added up after them, IMDCT output and overlap both.
 */
static inline void pvmp3_downmix_halve(int32 *lines, int32 count)
{
    for (int32 i = 0; i < count; i++)
    {
        lines[i] >>= 1;
    }
}

/*
 * Transform the right channel's lines and add them to the left channel, which is
 * transformed already. The right channel has no overlap of its own: it goes two
 * subbands at a time (the fewest pvmp3_imdct_synth() does, and an even number, as
 * it treats odd subbands differently) through one that starts at zero.
 */
static inline void pvmp3_downmix_imdct(tmp3dec_chan *left,
                                       int32 *right_lines,
                                       uint32 blk_type,
                                       int16 mx_band,
                                       int32 used_freq_lines,
                                       int32 *Scratch_mem)
{
    const int32 pair = 2 * FILTERBANK_BANDS;
    int32 *overlap = &Scratch_mem[pair];    /* the transform uses what is below */
    int32 bands = used_freq_lines + 2;

    if (bands > SUBBANDS_NUMBER)
    {
        bands = SUBBANDS_NUMBER;
    }

    for (int32 band = 0; band < bands; band += 2)
    {
        int32 first = band * FILTERBANK_BANDS;
        int32 overlap_bands = 0;

        pv_memset(overlap, 0, pair * sizeof(*overlap));
        pvmp3_imdct_synth(&right_lines[first], overlap, &overlap_bands, blk_type,
                          (band < mx_band) ? 2 : 0, 0, Scratch_mem);
        for (int32 i = 0; i < pair; i++)
        {
            left->work_buf_int32[first + i] += right_lines[first + i];
            left->overlap[first + i]        += overlap[i];
        }
    }

    if (left->overlap_bands < bands)
    {
        left->overlap_bands = bands;
    }
}

#endif
