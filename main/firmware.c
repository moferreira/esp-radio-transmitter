/* Local HTTP application-only OTA for the original ESP32. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_image_format.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "bluetooth.h"
#include "stream.h"
#include "firmware.h"

#define OTA_CHUNK 4096U
#define OTA_TASK_STACK 8192
#define OTA_DEADLINE_US (180LL * 1000000)
#define DESC_OFFSET 32U
#define COMPAT_OFFSET (DESC_OFFSET + sizeof(esp_app_desc_t))
#define OTA_SLOT_SIZE 0x1f0000U

/* ESP-IDF places .rodata_custom_desc directly after the 256-byte app
 * descriptor. The linker retains this symbol with -u. Old single-slot
 * binaries and unrelated ESP32 apps must not be accepted over OTA. */
const char radio_ota_compat[] __attribute__((section(".rodata_custom_desc"), used, aligned(4))) =
    "ESP_RADIO_OTA_LAYOUT_1";

static const char *TAG = "firmware";
static atomic_bool trial;
extern const unsigned char firmware_html_start[] asm("_binary_firmware_html_start");

void firmware_trial_begin(void)
{
    esp_ota_img_states_t state;
    const esp_partition_t *running = esp_ota_get_running_partition();
    atomic_store(&trial, running &&
        esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY);
}

bool firmware_trial_pending(void)
{
    return atomic_load(&trial);
}

void firmware_trial_finish(bool healthy)
{
    if (!firmware_trial_pending()) return;
    if (healthy && esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        atomic_store(&trial, false);
        ESP_LOGI(TAG, "OTA first-boot checks passed");
        return;
    }
    ESP_LOGE(TAG, "OTA first-boot checks failed; rolling back");
    esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();
    /* With a previously valid slot the SDK reboots above. If writing the
     * OTA metadata failed, a reset also lets the bootloader reject PENDING. */
    ESP_LOGE(TAG, "Rollback request: %s", esp_err_to_name(err));
    esp_restart();
}

esp_err_t firmware_page(httpd_req_t *req)
{
    char version[sizeof(esp_app_get_description()->version) + 1];
    size_t i = 0;
    const char *src = esp_app_get_description()->version;
    for (; i < sizeof(version) - 1 && src[i]; ++i) {
        unsigned char c = (unsigned char)src[i];
        version[i] = ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') ? c : '?';
    }
    version[i] = 0;
    const esp_partition_t *running = esp_ota_get_running_partition();
    char status[160];
    snprintf(status, sizeof(status), "<p><small>Firmware: %s | Slot: %s%s</small></p>",
             version, running && running->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1 ?
             "OTA 1" : "OTA 0", firmware_trial_pending() ? " (checking)" : "");
    esp_err_t err = httpd_resp_sendstr_chunk(req, status);
    if (err == ESP_OK) err = httpd_resp_sendstr_chunk(req, (const char *)firmware_html_start);
    return err;
}

/* Validate before erasing the inactive slot. esp_ota_end performs the SDK's
 * complete image validation (checksum/hash, chip and image format). */
static bool compatible_header(const uint8_t *data, size_t length)
{
    if (length < COMPAT_OFFSET + sizeof(radio_ota_compat) ||
        data[0] != 0xe9 || !data[1] || data[1] > 16 ||
        data[12] != 0 || data[13] != 0 || data[23] != 1) return false;
    esp_app_desc_t desc;
    memcpy(&desc, data + DESC_OFFSET, sizeof(desc));
    return desc.magic_word == ESP_APP_DESC_MAGIC_WORD &&
           !strncmp(desc.project_name, "esp_radio_transmitter", sizeof(desc.project_name)) &&
           !memcmp(data + COMPAT_OFFSET, radio_ota_compat, sizeof(radio_ota_compat));
}

static bool receive_exact(httpd_req_t *req, uint8_t *buf, size_t size, int64_t deadline)
{
    size_t received = 0;
    while (received < size) {
        if (esp_timer_get_time() >= deadline) return false;
        int n = httpd_req_recv(req, (char *)buf + received, size - received);
        if (n <= 0) return false; /* Timeout/disconnect: abort, never boot partial image. */
        received += (size_t)n;
    }
    return true;
}

/* No extra task or image buffer exists until the user uploads a file.
 * Once the audio buffer is detached, always reboot, including on failure,
 * so the normal startup path recreates the complete audio subsystem. */
static void upload_task(void *arg)
{
    httpd_req_t *req = arg;
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    esp_ota_handle_t handle = 0;
    bool opened = false, success = false;
    const char *error = "Firmware update failed. Restarting previous firmware.";
    uint8_t *buf = NULL;
    size_t remaining = req->content_len;
    int64_t deadline = esp_timer_get_time() + OTA_DEADLINE_US;

    /* Disable Bluetooth recovery before releasing the RTP source. */
    bluetooth_pause_for_update();
    stream_release_for_update();
    buf = malloc(OTA_CHUNK);
    if (!buf) {
        error = "Not enough update memory. Restarting previous firmware.";
        goto done;
    }
    if (!target || target->size != OTA_SLOT_SIZE || remaining > target->size) {
        error = "No compatible inactive OTA partition.";
        goto done;
    }
    size_t n = remaining < OTA_CHUNK ? remaining : OTA_CHUNK;
    if (!receive_exact(req, buf, n, deadline)) {
        error = "Upload interrupted. Restarting previous firmware.";
        goto done;
    }
    if (!compatible_header(buf, n)) {
        error = "Wrong firmware. Select the OTA application .bin, not the full image or an old single-slot build.";
        goto done;
    }
    esp_err_t err = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &handle);
    if (err != ESP_OK) {
        error = "Cannot open inactive OTA partition.";
        ESP_LOGE(TAG, "esp_ota_begin: %s", esp_err_to_name(err));
        goto done;
    }
    opened = true;
    for (;;) {
        err = esp_ota_write(handle, buf, n);
        if (err != ESP_OK) {
            error = "Flash write failed. Restarting previous firmware.";
            ESP_LOGE(TAG, "esp_ota_write: %s", esp_err_to_name(err));
            goto done;
        }
        remaining -= n;
        if (!remaining) break;
        n = remaining < OTA_CHUNK ? remaining : OTA_CHUNK;
        if (!receive_exact(req, buf, n, deadline)) {
            error = "Upload interrupted. Restarting previous firmware.";
            goto done;
        }
        vTaskDelay(1);
    }
    err = esp_ota_end(handle);
    opened = false; /* The SDK consumes the handle on success or error. */
    if (err != ESP_OK) {
        error = "Firmware image validation failed. Restarting previous firmware.";
        ESP_LOGE(TAG, "esp_ota_end: %s", esp_err_to_name(err));
        goto done;
    }
    /* A valid image may be shorter than a padded upload or have residual
     * flash bytes beyond a truncated file. Require exactly the SDK image
     * length, including its appended hash, before changing boot selection. */
    esp_partition_pos_t pos = {.offset = target->address, .size = target->size};
    esp_image_metadata_t metadata = {0};
    err = esp_image_get_metadata(&pos, &metadata);
    if (err != ESP_OK || metadata.image_len != req->content_len) {
        error = "Application image length mismatch. Upload the exact application .bin.";
        goto done;
    }
    err = esp_ota_set_boot_partition(target);
    if (err != ESP_OK) {
        error = "Cannot select the new boot partition.";
        ESP_LOGE(TAG, "esp_ota_set_boot_partition: %s", esp_err_to_name(err));
        goto done;
    }
    success = true;
done:
    if (opened) esp_ota_abort(handle);
    free(buf);
    if (success) {
        httpd_resp_sendstr(req, "Firmware received and validated. Rebooting; reopen this page to verify the version.");
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, error);
    }
    httpd_req_async_handler_complete(req);
    vTaskDelay(pdMS_TO_TICKS(1200));
    esp_restart();
}

esp_err_t firmware_upload(httpd_req_t *req, const char *token, bool *restart_pending)
{
    if (*restart_pending || firmware_trial_pending())
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Restart or first-boot check pending");
    char provided[33], type[40];
    if (httpd_req_get_hdr_value_str(req, "X-Radio-Token", provided, sizeof(provided)) != ESP_OK ||
        strcmp(provided, token))
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Refresh the page and try again");
    if (httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK ||
        strcmp(type, "application/octet-stream"))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Expected raw application binary");
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (!target || target->size != OTA_SLOT_SIZE ||
        req->content_len < COMPAT_OFFSET + sizeof(radio_ota_compat) ||
        req->content_len > target->size)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Select an OTA application .bin up to 1984 KiB");
    httpd_req_t *async_req = NULL;
    if (httpd_req_async_handler_begin(req, &async_req) != ESP_OK)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot allocate update request");
    *restart_pending = true;
    if (xTaskCreate(upload_task, "firmware_ota", OTA_TASK_STACK, async_req, 3, NULL) != pdPASS) {
        httpd_resp_send_err(async_req, HTTPD_500_INTERNAL_SERVER_ERROR, "Not enough RAM. Stop the sender and retry.");
        httpd_req_async_handler_complete(async_req);
        *restart_pending = false;
    }
    return ESP_OK;
}
