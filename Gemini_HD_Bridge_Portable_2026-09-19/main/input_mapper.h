#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

esp_err_t input_mapper_start(void);
bool input_mapper_submit(const uint8_t *report, size_t length);
void input_mapper_publish_neutral(void);
void input_mapper_stop(void);
