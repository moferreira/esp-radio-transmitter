/* RTP/UDP SBC receiver: fixed-size complete frames, no local codec. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"
#include "lwip/ip4_addr.h"
#include "stream.h"

#define SOURCE_TIMEOUT_US 2000000LL
#define MAX_PACKET 2048
#define RTP_TASK_PRIORITY 16
#define RTP_SBC_PT 96
#define BYTES_PER_SEC (SBC_FRAME_BYTES * SBC_SAMPLE_RATE / SBC_FRAME_SAMPLES)
#define STARTUP_KEEP_FRAMES 40U
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t *ring;
static size_t capacity, read_pos, write_pos, used;
static TaskHandle_t wakeup_task;
static bool enabled, listening, active;
static int64_t last_packet;
static uint32_t source_ip, source_ssrc;
static uint16_t source_port, next_seq;
#if ENABLE_DIAGNOSTICS
static uint32_t packets, lost, late, overflow, underflow, missing_frames;
static bool starving;
#define DIAG(...) do { __VA_ARGS__; } while (0)
#else
#define DIAG(...) do { } while (0)
#endif

/* 44.1 kHz stereo, 16 blocks, 8 subbands, loudness, bitpool 52.
 * Encoded from zero PCM with FFmpeg's SBC encoder, 320 kbit/s. */
static const uint8_t silence[SBC_FRAME_BYTES] = {
    0x9c,0xb9,0x34,0x5d,0,0,0,0,0,0,0,0,
    0x77,0x6d,0xb6,0xdd,0xdb,0x6d,0xb7,0x76,0xdb,0x6d,0xdd,0xb6,0xdb,0x77,0x6d,0xb6,0xdd,0xdb,0x6d,0xb7,0x76,0xdb,0x6d,0xdd,0xb6,0xdb,0x77,0x6d,0xb6,0xdd,0xdb,0x6d,0xb7,0x76,0xdb,0x6d,0xdd,0xb6,0xdb,0x77,0x6d,0xb6,0xdd,0xdb,0x6d,0xb7,0x76,0xdb,0x6d,0xdd,0xb6,0xdb,0x77,0x6d,0xb6,0xdd,0xdb,0x6d,0xb7,0x76,0xdb,0x6d,0xdd,0xb6,0xdb,0x77,0x6d,0xb6,0xdd,0xdb,0x6d,0xb7,0x76,0xdb,0x6d,0xdd,0xb6,0xdb,0x77,0x6d,0xb6,0xdd,0xdb,0x6d,0xb7,0x76,0xdb,0x6d,0xdd,0xb6,0xdb,0x77,0x6d,0xb6,0xdd,0xdb,0x6d,0xb7,0x76,0xdb,0x6d,0xdd,0xb6,0xdb
};

static void clear_buffer(void)
{
    read_pos = write_pos = used = 0;
    DIAG(starving = false);
}

static void expire_source(int64_t now)
{
    if (active && now - last_packet >= SOURCE_TIMEOUT_US) {
        active = false;
        source_ip = 0;
        clear_buffer();
    }
}

static void discard_bytes(size_t n)
{
    read_pos = (read_pos + n) % capacity;
    used -= n;
}

static void put_bytes(const uint8_t *data, size_t n)
{
    if (n > capacity) return;
    if (n > capacity - used) {
        size_t drop = n - (capacity - used);
        discard_bytes(drop);
        DIAG(overflow += drop / SBC_FRAME_BYTES);
    }
    size_t first = capacity - write_pos;
    if (first > n) first = n;
    memcpy(ring + write_pos, data, first);
    memcpy(ring, data + first, n - first);
    write_pos = (write_pos + n) % capacity;
    used += n;
}

static void take_bytes(uint8_t *dst, size_t n)
{
    size_t first = capacity - read_pos;
    if (first > n) first = n;
    memcpy(dst, ring + read_pos, first);
    memcpy(dst + first, ring, n - first);
    discard_bytes(n);
}

static uint16_t be16(const uint8_t *p)
{
    return ((uint16_t)p[0] << 8) | p[1];
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static void receive_packet(const uint8_t *p, size_t n, const struct sockaddr_in *from)
{
    /* Dynamic RTP PT 96 and A2DP SBC payload header; complete frames only. */
    if (n < 13 || (p[0] >> 6) != 2 || (p[1] & 0x7f) != RTP_SBC_PT) return;
    size_t off = 12 + 4 * (p[0] & 15);
    if (off > n) return;
    if (p[0] & 0x10) {
        if (n - off < 4) return;
        size_t ext = 4 + 4 * (size_t)be16(p + off + 2);
        if (ext > n - off) return;
        off += ext;
    }
    if (p[0] & 0x20) {
        size_t pad = p[n - 1];
        if (!pad || pad > n - off) return;
        n -= pad;
    }
    if (off >= n) return;
    unsigned frames = p[off++];
    if (!frames || frames > 15 || n - off != frames * SBC_FRAME_BYTES) return;
    for (unsigned i = 0; i < frames; ++i) {
        const uint8_t *frame = p + off + i * SBC_FRAME_BYTES;
        if (frame[0] != 0x9c || frame[1] != SBC_FRAME_HEADER ||
            frame[2] != SBC_BITPOOL) return;
    }
    uint16_t seq = be16(p + 2);
    uint32_t ssrc = be32(p + 8);
    int64_t now = esp_timer_get_time();
    bool first_packet = false;
    portENTER_CRITICAL(&mux);
    expire_source(now);
    if (!enabled) goto done;
    if (!active) {
        active = true;
        source_ip = from->sin_addr.s_addr;
        source_port = from->sin_port;
        source_ssrc = ssrc;
        next_seq = seq;
        first_packet = true;
        clear_buffer();
        DIAG(packets = lost = late = overflow = underflow = missing_frames = 0);
    } else if (source_ip != from->sin_addr.s_addr ||
               source_port != from->sin_port || source_ssrc != ssrc) goto done;
    int16_t seq_delta = (int16_t)(seq - next_seq);
    if (seq_delta < 0) { DIAG(++late); goto done; }
    DIAG(lost += (uint16_t)seq_delta);
    put_bytes(p + off, n - off);
    next_seq = seq + 1;
    last_packet = now;
    DIAG(++packets);
done:
    portEXIT_CRITICAL(&mux);
    if (first_packet && wakeup_task) xTaskNotifyGive(wakeup_task);
}

static void receiver_task(void *arg)
{
    uint8_t packet[MAX_PACKET];
    for (;;) {
        int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (fd < 0) {
            ESP_LOGW(TAG, "UDP socket: errno %d", errno);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        struct timeval timeout = {.tv_sec = 0, .tv_usec = 250000};
        struct sockaddr_in addr = {
            .sin_family = AF_INET, .sin_port = htons(STREAM_PORT),
            .sin_addr.s_addr = htonl(INADDR_ANY)
        };
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
            bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            ESP_LOGW(TAG, "UDP setup: errno %d", errno);
            close(fd);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        portENTER_CRITICAL(&mux);
        listening = true;
        portEXIT_CRITICAL(&mux);
        ESP_LOGI(TAG, "Listening on UDP %u (RTP SBC PT 96)", STREAM_PORT);
        for (;;) {
            struct sockaddr_in from = {0};
            socklen_t fromlen = sizeof(from);
            int n = recvfrom(fd, packet, sizeof(packet), 0,
                             (struct sockaddr *)&from, &fromlen);
            if (n > 0) {
                /* A full receive buffer could indicate a truncated datagram. */
                if (n < sizeof(packet)) receive_packet(packet, n, &from);
            } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK &&
                       errno != EINTR) break;
            int64_t now = esp_timer_get_time();
            portENTER_CRITICAL(&mux);
            expire_source(now);
            portEXIT_CRITICAL(&mux);
        }
        close(fd);
        portENTER_CRITICAL(&mux);
        listening = active = false;
        source_ip = 0;
        clear_buffer();
        portEXIT_CRITICAL(&mux);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

esp_err_t stream_init(void)
{
    /* Encoded audio needs far less RAM than PCM. Keep space for BT queues. */
    const size_t sizes[] = {24576, 16384, 8192};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        size_t size = sizes[i] / SBC_FRAME_BYTES * SBC_FRAME_BYTES;
        if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) <
            size + 32768) continue;
        ring = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (ring) { capacity = size; break; }
    }
    if (!ring) return ESP_ERR_NO_MEM;
    enabled = true;
    if (xTaskCreate(receiver_task, "rtp_rx", 5120, NULL, RTP_TASK_PRIORITY, NULL) != pdPASS) {
        free(ring);
        ring = NULL;
        capacity = 0;
        enabled = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void stream_disable(void)
{
    portENTER_CRITICAL(&mux);
    enabled = active = false;
    source_ip = 0;
    clear_buffer();
    portEXIT_CRITICAL(&mux);
}

bool stream_active(void)
{
    portENTER_CRITICAL(&mux);
    expire_source(esp_timer_get_time());
    bool value = enabled && active;
    portEXIT_CRITICAL(&mux);
    return value;
}

void stream_set_wakeup_task(TaskHandle_t task)
{
    wakeup_task = task;
}

void stream_trim_startup(void)
{
    portENTER_CRITICAL(&mux);
    size_t keep = STARTUP_KEEP_FRAMES * SBC_FRAME_BYTES;
    if (used > keep) {
        DIAG(overflow += (used - keep) / SBC_FRAME_BYTES);
        discard_bytes(used - keep);
    }
    portEXIT_CRITICAL(&mux);
}

void stream_read_sbc(uint8_t *dst, size_t frames)
{
    size_t bytes = frames * SBC_FRAME_BYTES;
    portENTER_CRITICAL(&mux);
    size_t available = used < bytes ? used : bytes;
    if (available) take_bytes(dst, available);
    DIAG(if (available < bytes) {
        if (!starving) ++underflow;
        starving = true;
        missing_frames += (bytes - available) / SBC_FRAME_BYTES;
    } else starving = false);
    portEXIT_CRITICAL(&mux);
    for (size_t pos = available; pos < bytes; pos += SBC_FRAME_BYTES)
        memcpy(dst + pos, silence, SBC_FRAME_BYTES);
}

void stream_add_status(cJSON *root)
{
    bool a, l, en;
    uint32_t ip;
    size_t cap;
#if ENABLE_DIAGNOSTICS
    uint32_t received, missed, reordered, dropped, underruns, missing;
    size_t fill;
#endif
    portENTER_CRITICAL(&mux);
    expire_source(esp_timer_get_time());
    a = active; l = listening; en = enabled; ip = source_ip;
    cap = capacity;
#if ENABLE_DIAGNOSTICS
    fill = used;
    received = packets; missed = lost; reordered = late;
    dropped = overflow; underruns = underflow; missing = missing_frames;
#endif
    portEXIT_CRITICAL(&mux);

    cJSON *s = cJSON_AddObjectToObject(root, "stream");
    if (!s) return;
    char address[16] = "";
    ip4_addr_t v4 = {.addr = ip};
    if (a) ip4addr_ntoa_r(&v4, address, sizeof(address));
    cJSON_AddBoolToObject(s, "available", en && l);
    cJSON_AddBoolToObject(s, "receiving", a);
    cJSON_AddStringToObject(s, "source_ip", address);
    cJSON_AddNumberToObject(s, "port", STREAM_PORT);
    cJSON_AddNumberToObject(s, "buffer_bytes", cap);
    cJSON_AddNumberToObject(s, "capacity_ms", cap * 1000 / BYTES_PER_SEC);
    cJSON_AddStringToObject(s, "codec", "SBC 44.1 kHz stereo");
    cJSON_AddBoolToObject(s, "diagnostics", ENABLE_DIAGNOSTICS);
#if ENABLE_DIAGNOSTICS
    cJSON_AddNumberToObject(s, "buffer_percent", cap ? 100.0 * fill / cap : 0);
    cJSON_AddNumberToObject(s, "buffer_ms", fill * 1000 / BYTES_PER_SEC);
    cJSON_AddNumberToObject(s, "prefill_ms", 0);
    cJSON_AddNumberToObject(s, "packets", received);
    cJSON_AddNumberToObject(s, "lost", missed);
    cJSON_AddNumberToObject(s, "late", reordered);
    cJSON_AddNumberToObject(s, "overflow_frames", dropped);
    cJSON_AddNumberToObject(s, "underruns", underruns);
    cJSON_AddNumberToObject(s, "missing_frames", missing);

    /* Match the internal byte-addressable memory needed by the BT encoder.
     * The minimum free heap is a boot-time low-water mark, not a sample. */
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    cJSON_AddNumberToObject(s, "heap_free", heap_caps_get_free_size(caps));
    cJSON_AddNumberToObject(s, "heap_min_free", heap_caps_get_minimum_free_size(caps));
    cJSON_AddNumberToObject(s, "heap_largest_block", heap_caps_get_largest_free_block(caps));

    wifi_ap_record_t ap_info = {0};
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        char ssid[33] = {0};
        memcpy(ssid, ap_info.ssid, sizeof(ssid) - 1);
        char bssid[18];
        snprintf(bssid, sizeof(bssid), "%02X:%02X:%02X:%02X:%02X:%02X",
                 (unsigned)ap_info.bssid[0], (unsigned)ap_info.bssid[1],
                 (unsigned)ap_info.bssid[2], (unsigned)ap_info.bssid[3],
                 (unsigned)ap_info.bssid[4], (unsigned)ap_info.bssid[5]);
        cJSON_AddStringToObject(s, "wifi_ssid", ssid);
        cJSON_AddStringToObject(s, "wifi_bssid", bssid);
        cJSON_AddNumberToObject(s, "wifi_channel", ap_info.primary);
        cJSON_AddNumberToObject(s, "wifi_rssi", ap_info.rssi);
    } else {
        cJSON_AddNullToObject(s, "wifi_ssid");
        cJSON_AddNullToObject(s, "wifi_bssid");
        cJSON_AddNullToObject(s, "wifi_channel");
        cJSON_AddNullToObject(s, "wifi_rssi");
    }
#endif
}
