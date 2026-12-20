#pragma once

#include <cstdint>

// A sound in memory (normally in flash): 8-bit unsigned mono samples, with
// 128 as silence, at the audio library's sample rate (16 kHz).
//
// Instances are generated at build time by tools/make_sounds.py (see
// audio_add_sounds() in CMakeLists.txt).

struct AudioSound {
    const uint8_t *data;
    uint32_t len; // samples (= bytes)
};
