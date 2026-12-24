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

/// @file alloc.h
/// @brief Memory allocation for the decoder state and input buffer
///
/// Under ESP-IDF the memory placement follows the Kconfig options
/// (MICRO_MP3_PREFER_PSRAM and friends); host builds use plain malloc.

#pragma once

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#else
#include <cstdlib>
#endif

#include <cstddef>

namespace micro_mp3 {

/// @brief Allocate decoder memory
///
/// @param size Bytes to allocate
/// @return The memory, or nullptr if there is none where the configuration allows
inline void* mp3_malloc(size_t size) {
#ifdef ESP_PLATFORM
#if defined(MICRO_MP3_PREFER_PSRAM)
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#elif defined(MICRO_MP3_PREFER_INTERNAL)
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#elif defined(MICRO_MP3_PSRAM_ONLY)
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#elif defined(MICRO_MP3_INTERNAL_ONLY)
    return heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#else
    // Default: prefer PSRAM with fallback to internal RAM
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
#endif
#else
    return malloc(size);
#endif
}

/// @brief Free memory from mp3_malloc()
///
/// @param ptr The memory, or nullptr
inline void mp3_free(void* ptr) {
#ifdef ESP_PLATFORM
    heap_caps_free(ptr);
#else
    free(ptr);
#endif
}

}  // namespace micro_mp3
