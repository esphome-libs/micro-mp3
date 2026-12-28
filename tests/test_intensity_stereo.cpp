// Copyright 2026 Kevin Ahrendt
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

/* MPEG-2/2.5 intensity stereo in a mixed block, with only short band 12 in
 * intensity mode.
 *
 * No fixture or conformance vector has such a block, so this calls
 * pvmp3_mpeg2_stereo_proc() directly. The function has a branch for mixed blocks
 * and one for pure short blocks, and band 12 is processed the same way in both,
 * so the short block's result is the reference. It must not depend on what the
 * scratch buffer for the intensity positions held before.
 */

#include "opencore-mp3dec/pvmp3_audio_type_defs.h"
#include "opencore-mp3dec/pvmp3_dec_defs.h"
#include "opencore-mp3dec/pvmp3_mpeg2_stereo_proc.h"
#include "opencore-mp3dec/pvmp3_tables.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <initializer_list>
#include <vector>

static constexpr size_t LINES = SUBBANDS_NUMBER * FILTERBANK_BANDS;
static constexpr size_t SCRATCH_WORDS = 198;  // As in tmp3dec_file
static constexpr int MODE_EXT_INTENSITY = 1;
static constexpr int MODE_EXT_MID_SIDE = 2;

// Runs one granule whose right channel ends in short band 11, and returns both
// channels' lines of band 12, left first
static std::vector<int32> process_band_12(int32 version, int32 sample_rate_index, int mode_ext,
                                          uint32 mixed_block_flag, uint32 scratch_fill) {
    const int16* bands = mp3_sfBandIndex[(version * 3) + sample_rate_index].s;
    const std::ptrdiff_t band_11 = std::ptrdiff_t{3} * bands[11];
    const std::ptrdiff_t band_12 = std::ptrdiff_t{3} * bands[12];

    std::vector<int32> left(LINES, 1000000);
    std::vector<int32> right(LINES, 0);
    std::fill(right.begin() + band_11, right.begin() + band_12, 500000);

    mp3Header header = {};
    header.version_x = version;
    header.sampling_frequency = sample_rate_index;
    header.mode = MPG_MD_JOINT_STEREO;
    header.mode_ext = mode_ext;

    granuleInfo granule = {};
    granule.window_switching_flag = 1;
    granule.block_type = 2;
    granule.mixed_block_flag = mixed_block_flag;

    // Band 12 has no position in the stream. What an earlier granule left there
    // must not be used.
    mp3ScaleFactors scale_factors = {};
    for (auto& window : scale_factors.s) {
        window[12] = 5;
    }

    std::vector<uint32> scratch(SCRATCH_WORDS, scratch_fill);
    pvmp3_mpeg2_stereo_proc(left.data(), right.data(), &scale_factors, &granule, &granule,
                            scratch.data(), static_cast<int32>(LINES), &header);

    std::vector<int32> result(left.begin() + band_12, left.end());
    result.insert(result.end(), right.begin() + band_12, right.end());
    return result;
}

int main() {
    int failures = 0;
    for (const int32 version : {MPEG_2, MPEG_2_5}) {
        for (int32 rate = 0; rate < 3; rate++) {
            for (const int mode_ext :
                 {MODE_EXT_INTENSITY, MODE_EXT_INTENSITY | MODE_EXT_MID_SIDE}) {
                const std::vector<int32> expected = process_band_12(version, rate, mode_ext, 0, 0);
                // 5 is the stale position above, which would make it "illegal"
                for (const uint32 fill : {0U, 1U, 5U, 99U}) {
                    if (process_band_12(version, rate, mode_ext, 1, fill) != expected) {
                        std::printf("band 12 differs: version %d, rate %d, mode_ext %d, fill %u\n",
                                    static_cast<int>(version), static_cast<int>(rate), mode_ext,
                                    static_cast<unsigned>(fill));
                        failures++;
                    }
                }
            }
        }
    }
    std::printf("%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
