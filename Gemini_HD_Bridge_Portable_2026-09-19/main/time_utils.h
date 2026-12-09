#pragma once

#include <stdint.h>
#include "freertos/FreeRTOS.h"

static inline TickType_t ms_to_ticks_min1(uint32_t milliseconds)
{
    TickType_t ticks = pdMS_TO_TICKS(milliseconds);
    return ticks == 0 ? 1 : ticks;
}
