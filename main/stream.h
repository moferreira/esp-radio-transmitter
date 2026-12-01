#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define STREAM_PORT 5004

/* Set to 1 for a diagnostic build. No logging or polling is enabled by it. */
#ifndef ENABLE_DIAGNOSTICS
#define ENABLE_DIAGNOSTICS 0
#endif
esp_err_t stream_init(void);
void stream_disable(void);
bool stream_active(void);
/* Register before stream_init; the first valid RTP packet wakes this task. */
void stream_set_wakeup_task(TaskHandle_t task);
size_t stream_read(uint8_t *dst, size_t len);
void stream_add_status(cJSON *root);
