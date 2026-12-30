#pragma once
#include <stdint.h>

enum posture_code {
    POSTURE_UNKNOWN = 0U,
    POSTURE_STAND   = 1U,
    POSTURE_LIE     = 2U,
    POSTURE_WALK    = 3U,
    POSTURE_RUN     = 4U,
};

uint8_t posture_update(int16_t x, int16_t y, int16_t z);
