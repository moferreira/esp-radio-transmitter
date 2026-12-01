/* RTP/UDP L16 stereo receiver; PCM ring buffer for the A2DP encoder. */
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

#define FRAME_BYTES 4U
#define BYTES_PER_SEC 176400U
#define SOURCE_TIMEOUT_US 2000000LL
#define MAX_PACKET 2048
#define RTP_TASK_PRIORITY 16
#define PAYLOAD_L16_STEREO 10
#define CLOCK_SAMPLE_US 20000LL
#define CLOCK_MAX_PPM 2500
#define CLOCK_CREDIT_UNIT 1000000LL

static const char *TAG = "stream";
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t *ring;
static size_t capacity, read_pos, write_pos, used;
static TaskHandle_t wakeup_task;
static bool enabled, listening, active, started;
static int64_t last_packet;
static uint32_t source_ip, source_ssrc;
static uint16_t source_port, next_seq;
#if ENABLE_DIAGNOSTICS
static bool starving;
static uint32_t packets, lost, late, overflow, underflow, corrections;
static uint32_t clock_dropped, clock_repeated, startup_overflow, missing_frames;
#define DIAG(...) do { __VA_ARGS__; } while (0)
#else
#define DIAG(...) do { } while (0)
#endif
static int32_t average_q8, clock_ppm;
static int64_t average_at, clock_credit;

/* All buffer and source state is protected by mux. No allocation, network
 * calls, logging or blocking operations are performed inside the lock. */
static void reset_clock(void)
{
    average_q8 = clock_ppm = 0;
    average_at = clock_credit = 0;
}

static void clear_buffer(void)
{
    read_pos = write_pos = used = 0;
    started = false;
    DIAG(starving = false);
    reset_clock();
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
        DIAG(overflow += drop / FRAME_BYTES;
             if (!started) startup_overflow += drop / FRAME_BYTES);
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

static void receive_packet(uint8_t *p, size_t n, const struct sockaddr_in *from)
{
    /* RFC 3550 header, including CSRCs, extensions and padding. Static
     * payload type 10 is 44.1 kHz, stereo, signed 16-bit network order. */
    if (n < 12 || (p[0] >> 6) != 2 || (p[1] & 0x7f) != PAYLOAD_L16_STEREO) return;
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
    size_t bytes = n - off;
    if (!bytes || bytes % FRAME_BYTES) return;
    uint16_t seq = be16(p + 2);
    uint32_t ssrc = be32(p + 8);
    /* Convert network byte order to the ESP32's little-endian PCM. */
    for (size_t i = off; i < n; i += 2) {
        uint8_t t = p[i]; p[i] = p[i + 1]; p[i + 1] = t;
    }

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
        DIAG(packets = lost = late = overflow = underflow = corrections = 0;
             clock_dropped = clock_repeated = startup_overflow = missing_frames = 0);
    } else if (source_ip != from->sin_addr.s_addr ||
               source_port != from->sin_port || source_ssrc != ssrc) goto done;

    int16_t seq_delta = (int16_t)(seq - next_seq);
    if (seq_delta < 0) { DIAG(++late); goto done; }
    DIAG(lost += (uint16_t)seq_delta);
    /* Experiment: ignore RTP timestamps, preserving all queued audio.
     * Sequence numbers are still used for loss and duplicate/late detection. */
    put_bytes(p + off, bytes);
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
        ESP_LOGI(TAG, "Listening on UDP %u (RTP L16 PT 10)", STREAM_PORT);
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
    /* Reserve more internal RAM for the Bluetooth SBC encoder. The previous
     * 48 KiB ring caused allocation failures during simultaneous playback. */
    const size_t sizes[] = {40960, 32768, 24576, 16384};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) <
            sizes[i] + 32768) continue;
        ring = heap_caps_malloc(sizes[i], MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (ring) { capacity = sizes[i]; break; }
    }
    if (!ring) {
        ESP_LOGE(TAG, "Not enough internal RAM for RTP buffer");
        return ESP_ERR_NO_MEM;
    }
    enabled = true;
    /* Drain the UDP mailbox promptly when the Wi-Fi driver delivers bursts. */
    if (xTaskCreate(receiver_task, "rtp_rx", 5120, NULL, RTP_TASK_PRIORITY, NULL) != pdPASS) {
        free(ring);
        ring = NULL;
        capacity = 0;
        enabled = false;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "RTP task priority: %d; UDP mailbox: %d",
             RTP_TASK_PRIORITY, CONFIG_LWIP_UDP_RECVMBOX_SIZE);
    ESP_LOGI(TAG, "PCM buffer: %u bytes; no prefill", (unsigned)capacity);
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

/* Estimate long-term buffer occupancy, not individual RTP packet arrivals.
 * The steady-state target is half the ring, leaving room for Wi-Fi bursts.
 * No prefill gate. Q8 smoothing uses about 0.6-1 s of history.
 * A fractional frame budget bounds corrections by PCM frames, rather than
 * by the number or size of Bluetooth encoder callbacks. */
static void update_clock(int64_t now, size_t n)
{
    if (now - average_at >= CLOCK_SAMPLE_US) {
        int32_t sample_q8 = (int32_t)((used - n / 2) * 256);
        average_q8 += (sample_q8 - average_q8) / 32;
        average_at = now;

        int32_t error = average_q8 / 256 - (int32_t)(capacity / 2);
        int32_t band = (int32_t)(capacity / 16);
        if (error > band) error -= band;
        else if (error < -band) error += band;
        else error = 0;
        int32_t rate = error * CLOCK_MAX_PPM / (int32_t)(capacity / 4);
        if (rate > CLOCK_MAX_PPM) rate = CLOCK_MAX_PPM;
        if (rate < -CLOCK_MAX_PPM) rate = -CLOCK_MAX_PPM;
        if (!rate || (rate > 0 && clock_credit < 0) ||
            (rate < 0 && clock_credit > 0)) clock_credit = 0;
        clock_ppm = rate;
    }
    clock_credit += (int64_t)(n / FRAME_BYTES) * clock_ppm;
}

size_t stream_read(uint8_t *dst, size_t len)
{
    size_t n = len & ~(size_t)(FRAME_BYTES - 1);
    if (!n) return 0;
    /* The caller has already zero-filled the entire requested buffer. */
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&mux);
    expire_source(now);
    if (!enabled || !active) goto silence;
    if (!started) {
        started = true;
        size_t initial = used > n / 2 ? used - n / 2 : 0;
        average_q8 = (int32_t)(initial * 256);
        average_at = now;
        clock_credit = 0;
        clock_ppm = 0;
    }
    if (used < n) {
        /* Use every available complete frame; only the missing tail is silent.
         * Resume immediately on the next callback, without rebuffering. */
        size_t available = used;
        DIAG(if (!starving) ++underflow;
             starving = true;
             missing_frames += (n - available) / FRAME_BYTES);
        if (available) take_bytes(dst, available);
        clock_credit = 0;
        portEXIT_CRITICAL(&mux);
        return available;
    }
    DIAG(starving = false);
    update_clock(now, n);
    if (clock_credit >= CLOCK_CREDIT_UNIT && used >= n + FRAME_BYTES) {
        discard_bytes(FRAME_BYTES);
        clock_credit -= CLOCK_CREDIT_UNIT;
        DIAG(++corrections; ++clock_dropped);
    } else if (clock_credit <= -CLOCK_CREDIT_UNIT && n >= 2 * FRAME_BYTES) {
        take_bytes(dst, n - FRAME_BYTES);
        memcpy(dst + n - FRAME_BYTES, dst + n - 2 * FRAME_BYTES, FRAME_BYTES);
        clock_credit += CLOCK_CREDIT_UNIT;
        DIAG(++corrections; ++clock_repeated);
        if (clock_credit < -CLOCK_CREDIT_UNIT) clock_credit = -CLOCK_CREDIT_UNIT;
        portEXIT_CRITICAL(&mux);
        return n;
    }
    /* Do not accumulate a large correction debt during bursts or stalls. */
    if (clock_credit > CLOCK_CREDIT_UNIT) clock_credit = CLOCK_CREDIT_UNIT;
    if (clock_credit < -CLOCK_CREDIT_UNIT) clock_credit = -CLOCK_CREDIT_UNIT;
    take_bytes(dst, n);
    portEXIT_CRITICAL(&mux);
    return n;
silence:
    portEXIT_CRITICAL(&mux);
    return 0;
}

void stream_add_status(cJSON *root)
{
    bool a, l, en;
    uint32_t ip;
    size_t cap;
#if ENABLE_DIAGNOSTICS
    uint32_t received, missed, reordered, dropped, underruns, adjusted;
    size_t fill;
    uint32_t clock_drop, clock_repeat, startup_drop, average, missing;
    int32_t ppm;
    bool is_started;
#endif
    portENTER_CRITICAL(&mux);
    expire_source(esp_timer_get_time());
    a = active; l = listening; en = enabled; ip = source_ip;
    cap = capacity;
#if ENABLE_DIAGNOSTICS
    fill = used;
    received = packets; missed = lost; reordered = late;
    dropped = overflow; underruns = underflow; adjusted = corrections;
    clock_drop = clock_dropped; clock_repeat = clock_repeated;
    startup_drop = startup_overflow; missing = missing_frames;
    average = (uint32_t)(average_q8 / 256);
    ppm = clock_ppm; is_started = started;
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
    cJSON_AddNumberToObject(s, "clock_corrections", adjusted);
    cJSON_AddNumberToObject(s, "clock_dropped", clock_drop);
    cJSON_AddNumberToObject(s, "clock_repeated", clock_repeat);
    cJSON_AddNumberToObject(s, "startup_overflow_frames", startup_drop);
    cJSON_AddNumberToObject(s, "missing_frames", missing);
    cJSON_AddNumberToObject(s, "clock_ppm", ppm);
    cJSON_AddNumberToObject(s, "clock_target_ms", cap * 500 / BYTES_PER_SEC);
    if (is_started)
        cJSON_AddNumberToObject(s, "average_buffer_ms", average * 1000 / BYTES_PER_SEC);
    else
        cJSON_AddNullToObject(s, "average_buffer_ms");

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
