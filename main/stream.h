#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define STREAM_PORT 5004
#define STREAM_SOURCE_TIMEOUT_US 2000000LL
/* All IPv4 addresses use network byte order. Generation identifies a
 * locally accepted RTP source, not a server-side playback session. */
typedef struct {
    uint32_t ip, generation;
    uint16_t port; /* RTP source UDP port, host byte order. */
    int64_t last_packet_us;
    bool active, blocked;
} stream_control_t;

/* Diagnostics are allocated only in Debug Mode. */
esp_err_t stream_init(bool debug_mode);
void stream_disable(void);
/* Only used immediately before an update/reboot, never resumes in place. */
void stream_release_for_update(void);
bool stream_is_listening(void);
bool stream_active(void);
void stream_control_snapshot(stream_control_t *out);
/* Latch the stopped source; reject its packets even after a gap.
 * A distinct source can start after two seconds of silence. A nonzero
 * generation also checks source identity. An external Stop (generation
 * zero) must match the source port, or omit it only when RTP is inactive. */
bool stream_stop_source(uint32_t ip, uint32_t generation, uint16_t port);
/* Read-only snapshot for serial diagnostics; does not expire the source. */
bool stream_debug_active(void);
/* Register before stream_init; the first valid RTP packet wakes this task. */
void stream_set_wakeup_task(TaskHandle_t task);
size_t stream_read(uint8_t *dst, size_t len);
void stream_debug_report(void);
