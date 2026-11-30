#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"

#define STREAM_PORT 5004
esp_err_t stream_init(void);
void stream_disable(void);
bool stream_active(void);
bool stream_buffer_ready(void);
size_t stream_read(uint8_t *dst, size_t len);
void stream_add_status(cJSON *root);
