#pragma once

#include <stdint.h>

#define FITNESS_MUSCLE_REGION_WIDTH 408
#define FITNESS_MUSCLE_REGION_HEIGHT 316
#define FITNESS_MUSCLE_REGION_NONE 0xFFU

/** Each pixel stores the bit position of its fitness_ui_muscle_mask_t region. */
extern const uint8_t
    fitness_muscle_region_map[FITNESS_MUSCLE_REGION_WIDTH * FITNESS_MUSCLE_REGION_HEIGHT];
