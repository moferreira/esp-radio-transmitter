/* Bluetooth Classic A2DP source and local pairing control. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "cJSON.h"
#include "bluetooth.h"
#include "stream.h"

#if !CONFIG_BT_A2DP_USE_EXTERNAL_CODEC
#error "Regenerate sdkconfig with CONFIG_BT_A2DP_USE_EXTERNAL_CODEC=y"
#endif
#define TX_GROUP_FRAMES 4U

#define MAX_DEVICES 24
#define NAME_SIZE 249
#define RETRY_US (10LL * 1000000)
#define CONNECT_US (30LL * 1000000)

static const char *TAG = "bluetooth";
typedef struct {
    uint8_t mac[6];
    char name[NAME_SIZE];
} peer_t;
typedef struct {
    peer_t peer;
    int rssi;
    bool has_rssi;
} device_t;

typedef enum { IDLE, CONNECTING, CONNECTED, DISCONNECTING } link_state_t;
typedef enum { MEDIA_IDLE, MEDIA_STARTING, MEDIA_PLAYING, MEDIA_STOPPING } media_state_t;

static SemaphoreHandle_t lock;
static TaskHandle_t bluetooth_task_handle;
static device_t devices[MAX_DEVICES];
static size_t device_count;
static peer_t saved, target;
static bool ready, scanning, auto_connect, forget_pending;
static link_state_t link;
static media_state_t media;
static int64_t retry_at, connect_at, media_deadline;
static char message[128] = "Initializing Bluetooth";
static bool codec_ok;
static esp_a2d_conn_hdl_t conn_handle;
static uint16_t audio_mtu;
static uint32_t tx_timestamp;
static int64_t next_tx_us;
static uint32_t tx_fraction;
static int64_t next_media_attempt;

static bool has_peer(const peer_t *p)
{
    static const uint8_t zero[6] = {0};
    return memcmp(p->mac, zero, sizeof(zero)) != 0;
}

static bool same_mac(const uint8_t *a, const uint8_t *b)
{
    return memcmp(a, b, 6) == 0;
}

static void format_mac(const uint8_t *mac, char *out)
{
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void set_message(const char *text)
{
    snprintf(message, sizeof(message), "%s", text);
    ESP_LOGI(TAG, "%s", message);
}

static void set_error(const char *operation, esp_err_t err)
{
    snprintf(message, sizeof(message), "%s: %s", operation, esp_err_to_name(err));
    ESP_LOGW(TAG, "%s", message);
}

static esp_err_t persist(const peer_t *peer)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("bluetooth", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    if (peer) err = nvs_set_blob(nvs, "peer", peer, sizeof(*peer));
    else {
        err = nvs_erase_key(nvs, "peer");
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

static void load_peer(void)
{
    nvs_handle_t nvs;
    if (nvs_open("bluetooth", NVS_READONLY, &nvs) != ESP_OK) return;
    size_t len = sizeof(saved);
    esp_err_t err = nvs_get_blob(nvs, "peer", &saved, &len);
    nvs_close(nvs);
    if (err != ESP_OK || len != sizeof(saved) ||
        !memchr(saved.name, 0, sizeof(saved.name))) memset(&saved, 0, sizeof(saved));
    auto_connect = has_peer(&saved);
}

/* Caller holds lock. The Bluetooth APIs enqueue asynchronous work. */
static esp_err_t connect_peer(const peer_t *peer)
{
    if (!ready || scanning || link != IDLE || forget_pending || !has_peer(peer))
        return ESP_ERR_INVALID_STATE;
    target = *peer;
    codec_ok = false;
    conn_handle = audio_mtu = 0;
    link = CONNECTING;
    connect_at = esp_timer_get_time() + CONNECT_US;
    esp_err_t err = esp_a2d_source_connect(target.mac);
    if (err != ESP_OK) {
        link = IDLE;
        retry_at = esp_timer_get_time() + RETRY_US;
        set_error("Connect failed", err);
    } else set_message("Connecting");
    return err;
}

static esp_err_t disconnect_peer(void)
{
    if (link != CONNECTED && link != CONNECTING) return ESP_ERR_INVALID_STATE;
    esp_err_t err = esp_a2d_source_disconnect(target.mac);
    if (err == ESP_OK) {
        link = DISCONNECTING;
        set_message("Disconnecting");
    } else set_error("Disconnect failed", err);
    return err;
}

static void finish_forget(void)
{
    if (!forget_pending || link != IDLE) return;
    if (!has_peer(&target)) {
        forget_pending = false;
        set_message("Device forgotten");
        return;
    }
    esp_err_t err = esp_bt_gap_remove_bond_device(target.mac);
    if (err != ESP_OK) {
        forget_pending = false;
        set_error("Could not remove Bluetooth bond", err);
    }
    /* Completion is reported by the GAP callback. */
}

static void remember_result(esp_bt_gap_cb_param_t *p)
{
    size_t i;
    for (i = 0; i < device_count; ++i)
        if (same_mac(devices[i].peer.mac, p->disc_res.bda)) break;
    if (i == device_count) {
        if (device_count == MAX_DEVICES) return;
        memset(&devices[i], 0, sizeof(devices[i]));
        memcpy(devices[i].peer.mac, p->disc_res.bda, 6);
        ++device_count;
    }
    device_t *d = &devices[i];
    for (int j = 0; j < p->disc_res.num_prop; ++j) {
        esp_bt_gap_dev_prop_t *prop = &p->disc_res.prop[j];
        if (!prop->val || prop->len <= 0) continue;
        if (prop->type == ESP_BT_GAP_DEV_PROP_RSSI) {
            d->rssi = *(int8_t *)prop->val;
            d->has_rssi = true;
        } else if (prop->type == ESP_BT_GAP_DEV_PROP_BDNAME) {
            size_t n = prop->len < NAME_SIZE - 1 ? prop->len : NAME_SIZE - 1;
            memcpy(d->peer.name, prop->val, n);
            d->peer.name[n] = 0;
        } else if (prop->type == ESP_BT_GAP_DEV_PROP_EIR && !d->peer.name[0]) {
            uint8_t n = 0;
            uint8_t *name = esp_bt_gap_resolve_eir_data(prop->val, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &n);
            if (!name) name = esp_bt_gap_resolve_eir_data(prop->val, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &n);
            if (name && n) {
                size_t len = n < NAME_SIZE - 1 ? n : NAME_SIZE - 1;
                memcpy(d->peer.name, name, len);
                d->peer.name[len] = 0;
            }
        }
    }
}

static void gap_callback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *p)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT:
        if (scanning) remember_result(p);
        break;
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        if (p->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
            scanning = false;
            set_message("Scan complete");
        }
        break;
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (p->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            if (same_mac(p->auth_cmpl.bda, target.mac) && p->auth_cmpl.device_name[0]) {
                snprintf(target.name, sizeof(target.name), "%s", (char *)p->auth_cmpl.device_name);
            }
            ESP_LOGI(TAG, "Bluetooth authentication successful");
        } else set_message("Bluetooth authentication failed");
        break;
    case ESP_BT_GAP_CFM_REQ_EVT:
        /* Just Works: confirm only the device explicitly selected by the user. */
        esp_bt_gap_ssp_confirm_reply(p->cfm_req.bda,
                                    link == CONNECTING && same_mac(p->cfm_req.bda, target.mac));
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        /* Legacy speakers commonly use 0000. Other PINs are not supported. */
        esp_bt_pin_code_t pin = {'0','0','0','0'};
        bool accept = link == CONNECTING && same_mac(p->pin_req.bda, target.mac) &&
                      !p->pin_req.min_16_digit;
        esp_bt_gap_pin_reply(p->pin_req.bda, accept, accept ? 4 : 0, pin);
        break;
    }
    case ESP_BT_GAP_REMOVE_BOND_DEV_COMPLETE_EVT:
        if (forget_pending && same_mac(p->remove_bond_dev_cmpl.bda, target.mac)) {
            forget_pending = false;
            memset(&target, 0, sizeof(target));
            if (p->remove_bond_dev_cmpl.status == ESP_BT_STATUS_SUCCESS)
                set_message("Device forgotten");
            else set_message("Saved device cleared; Bluetooth bond removal returned an error");
        }
        break;
    default:
        break;
    }
    xSemaphoreGive(lock);
}

/* Caller holds lock. Pace complete encoded frames in the Bluetooth task.
 * Fractional microseconds preserve the exact 44.1 kHz nominal clock. */
static void send_audio(int64_t now)
{
    if (now < next_tx_us || !conn_handle || audio_mtu <= SBC_FRAME_BYTES) return;
    unsigned frames = (audio_mtu - 1) / SBC_FRAME_BYTES;
    if (frames > TX_GROUP_FRAMES) frames = TX_GROUP_FRAMES;
    unsigned bytes = frames * SBC_FRAME_BYTES;
    unsigned duration = frames * SBC_FRAME_SAMPLES * 1000000U + tx_fraction;
    unsigned step = duration / SBC_SAMPLE_RATE;
    tx_fraction = duration % SBC_SAMPLE_RATE;
    /* Do not flood the BT queue after a task stall. */
    if (now - next_tx_us > 30000) next_tx_us = now;
    next_tx_us += step;
    esp_a2d_audio_buff_t *buf = esp_a2d_audio_buff_alloc(bytes);
    if (!buf) return;
    stream_read_sbc(buf->data, frames);
    buf->number_frame = frames;
    buf->data_len = bytes;
    buf->timestamp = tx_timestamp;
    tx_timestamp += frames * SBC_FRAME_SAMPLES;
    if (esp_a2d_source_audio_data_send(conn_handle, buf) != ESP_OK)
        esp_a2d_audio_buff_free(buf);
}

static void a2dp_callback(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *p)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    switch (event) {
    case ESP_A2D_PROF_STATE_EVT:
        ready = false;
        if (p->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS) {
            /* Advertise exactly the frame format supplied by the PC. */
            esp_a2d_mcc_t mcc = {
                .type = ESP_A2D_MCT_SBC,
                .cie.sbc_info = {
                    .samp_freq = ESP_A2D_SBC_CIE_SF_44K,
                    .ch_mode = ESP_A2D_SBC_CIE_CH_MODE_STEREO,
                    .block_len = ESP_A2D_SBC_CIE_BLOCK_LEN_16,
                    .num_subbands = ESP_A2D_SBC_CIE_NUM_SUBBANDS_8,
                    .alloc_mthd = ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS,
                    .min_bitpool = 2,
                    .max_bitpool = SBC_BITPOOL
                }
            };
            esp_err_t err = esp_a2d_source_register_stream_endpoint(0, &mcc);
            if (err != ESP_OK) set_error("SBC endpoint registration failed", err);
        } else set_message("A2DP initialization failed");
        break;
    case ESP_A2D_SEP_REG_STATE_EVT:
        ready = p->a2d_sep_reg_stat.reg_state == ESP_A2D_SEP_REG_SUCCESS;
        set_message(ready ? "Bluetooth ready (external SBC)" : "SBC endpoint registration failed");
        break;
    case ESP_A2D_AUDIO_CFG_EVT: {
        const esp_a2d_mcc_t *m = &p->audio_cfg.mcc;
        if (!same_mac(p->audio_cfg.remote_bda, target.mac)) break;
        codec_ok = m->type == ESP_A2D_MCT_SBC &&
            m->cie.sbc_info.samp_freq == ESP_A2D_SBC_CIE_SF_44K &&
            m->cie.sbc_info.ch_mode == ESP_A2D_SBC_CIE_CH_MODE_STEREO &&
            m->cie.sbc_info.block_len == ESP_A2D_SBC_CIE_BLOCK_LEN_16 &&
            m->cie.sbc_info.num_subbands == ESP_A2D_SBC_CIE_NUM_SUBBANDS_8 &&
            m->cie.sbc_info.alloc_mthd == ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS &&
            m->cie.sbc_info.min_bitpool <= SBC_BITPOOL &&
            m->cie.sbc_info.max_bitpool >= SBC_BITPOOL;
        set_message(codec_ok ? "SBC configuration accepted" : "Incompatible SBC configuration");
        break;
    }
    case ESP_A2D_CONNECTION_STATE_EVT:
        if (!same_mac(p->conn_stat.remote_bda, target.mac)) {
            if (p->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED)
                esp_a2d_source_disconnect(p->conn_stat.remote_bda);
            break;
        }
        if (p->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            if (link == DISCONNECTING || forget_pending) {
                esp_a2d_source_disconnect(target.mac);
                break;
            }
            link = CONNECTED;
            conn_handle = p->conn_stat.conn_hdl;
            audio_mtu = p->conn_stat.audio_mtu;
            auto_connect = true;
            if (memcmp(&saved, &target, sizeof(saved)) != 0) {
                esp_err_t err = persist(&target);
                saved = target;
                if (err != ESP_OK) set_error("Connected, but saving peer failed", err);
                else set_message("Connected and saved");
            } else set_message("Connected");
        } else if (p->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            media = MEDIA_IDLE;
            codec_ok = false;
            conn_handle = audio_mtu = 0;
            link = IDLE;
            retry_at = esp_timer_get_time() + RETRY_US;
            set_message("Disconnected");
            finish_forget();
        }
        break;
    case ESP_A2D_MEDIA_CTRL_ACK_EVT: {
        bool ok = p->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS;
        if (link != CONNECTED) break;
        if (p->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_START && media == MEDIA_STARTING) {
            if (ok) {
                media = MEDIA_PLAYING;
                stream_trim_startup();
                tx_timestamp = tx_fraction = 0;
                next_tx_us = esp_timer_get_time();
                if (bluetooth_task_handle) xTaskNotifyGive(bluetooth_task_handle);
                set_message("Playing network audio");
            } else {
                media = MEDIA_IDLE;
                next_media_attempt = esp_timer_get_time() + 2000000;
                set_message("Audio start failed");
            }
        } else if (p->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_SUSPEND && media == MEDIA_STOPPING) {
            media = MEDIA_IDLE;
            set_message(ok ? "Audio stopped" : "Audio muted; suspend failed");
        }
        break;
    }
    default:
        break;
    }
    xSemaphoreGive(lock);
}

/* Caller holds lock. */
static esp_err_t start_media(void)
{
    media = MEDIA_STARTING;
    media_deadline = esp_timer_get_time() + RETRY_US;
    esp_err_t err = esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
    if (err != ESP_OK) {
        media = MEDIA_IDLE;
        next_media_attempt = esp_timer_get_time() + 2000000;
    } else set_message("Starting network audio");
    return err;
}

static void bluetooth_task(void *arg)
{
    TickType_t wait_ticks = pdMS_TO_TICKS(250);
    for (;;) {
        /* While playing, service the encoded audio clock every RTOS tick. */
        ulTaskNotifyTake(pdTRUE, wait_ticks);
        xSemaphoreTake(lock, portMAX_DELAY);
        int64_t now = esp_timer_get_time();
        if (ready && !scanning && !forget_pending && auto_connect && link == IDLE &&
            has_peer(&saved) && now >= retry_at) connect_peer(&saved);
        if (link == CONNECTING && now >= connect_at) {
            disconnect_peer();
            connect_at = now + CONNECT_US;
        }
        if (link == CONNECTED && codec_ok && audio_mtu > SBC_FRAME_BYTES &&
            media == MEDIA_IDLE && now >= next_media_attempt && stream_active()) start_media();
        if (media == MEDIA_PLAYING && !stream_active()) {
            if (esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND) == ESP_OK) {
                media = MEDIA_STOPPING;
                media_deadline = now + RETRY_US;
            } else {
                media = MEDIA_IDLE;
                set_message("Audio muted; suspend failed");
            }
        } else if ((media == MEDIA_STARTING || media == MEDIA_STOPPING) &&
                   now >= media_deadline) {
            media = MEDIA_IDLE;
            next_media_attempt = now + 2000000;
            set_message("Audio command timed out");
        }
        if (link == CONNECTED && media == MEDIA_PLAYING && codec_ok) {
            send_audio(now);
            /* One extra group is enough to absorb tick quantization. */
            send_audio(now);
            wait_ticks = 1;
        } else wait_ticks = pdMS_TO_TICKS(250);
        xSemaphoreGive(lock);
    }
}

esp_err_t bluetooth_init(void)
{
    lock = xSemaphoreCreateMutex();
    if (!lock) return ESP_ERR_NO_MEM;
    load_peer();
    esp_bt_controller_config_t config = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t err;
    /* Release unused BLE controller memory before initializing Classic BT. */
    err = esp_bt_controller_mem_release(ESP_BT_MODE_BLE);
    if (err != ESP_OK) ESP_LOGW(TAG, "BLE memory release: %s", esp_err_to_name(err));
#define TRY(call) do { err = (call); if (err != ESP_OK) return err; } while (0)
    TRY(esp_bt_controller_init(&config));
    TRY(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));
    TRY(esp_bluedroid_init());
    TRY(esp_bluedroid_enable());
    TRY(esp_bt_gap_register_callback(gap_callback));
    TRY(esp_bt_gap_set_device_name("ESP Radio Transmitter"));
    esp_bt_io_cap_t capability = ESP_BT_IO_CAP_NONE;
    TRY(esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &capability, sizeof(capability)));
    TRY(esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE));
    TRY(esp_a2d_register_callback(a2dp_callback));
    TRY(esp_a2d_source_init());
#undef TRY
    if (xTaskCreate(bluetooth_task, "bluetooth", 4096, NULL, 5, &bluetooth_task_handle) != pdPASS)
        return ESP_ERR_NO_MEM;
    stream_set_wakeup_task(bluetooth_task_handle);
    return ESP_OK;
}

static cJSON *peer_json(const peer_t *p)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return NULL;
    char mac[18] = "";
    if (has_peer(p)) format_mac(p->mac, mac);
    cJSON_AddStringToObject(obj, "mac", mac);
    cJSON_AddStringToObject(obj, "name", p->name);
    return obj;
}

esp_err_t bluetooth_status_handler(httpd_req_t *req)
{
    if (!lock) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Bluetooth unavailable");
    cJSON *root = cJSON_CreateObject();
    cJSON *list = cJSON_CreateArray();
    if (!root || !list) {
        cJSON_Delete(root);
        cJSON_Delete(list);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    cJSON_AddBoolToObject(root, "ready", ready);
    cJSON_AddBoolToObject(root, "scanning", scanning);
    cJSON_AddBoolToObject(root, "forgetting", forget_pending);
    cJSON_AddBoolToObject(root, "auto_connect", auto_connect);
    cJSON_AddBoolToObject(root, "playing", media == MEDIA_PLAYING);
    cJSON_AddBoolToObject(root, "codec_ok", codec_ok);
    cJSON_AddNumberToObject(root, "audio_mtu", audio_mtu);
    const char *states[] = {"disconnected", "connecting", "connected", "disconnecting"};
    cJSON_AddStringToObject(root, "state", states[link]);
    cJSON_AddStringToObject(root, "message", message);
    cJSON_AddItemToObject(root, "saved", peer_json(&saved));
    cJSON_AddItemToObject(root, "target", peer_json(&target));
    for (size_t i = 0; i < device_count; ++i) {
        cJSON *d = peer_json(&devices[i].peer);
        if (!d) break;
        if (devices[i].has_rssi) cJSON_AddNumberToObject(d, "rssi", devices[i].rssi);
        else cJSON_AddNullToObject(d, "rssi");
        cJSON_AddItemToArray(list, d);
    }
    xSemaphoreGive(lock);
    cJSON_AddItemToObject(root, "devices", list);
    stream_add_status(root);
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

static const char *json_string(cJSON *root, const char *key)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(item) ? item->valuestring : NULL;
}

static esp_err_t do_action(const char *action, const char *mac)
{
    if (!ready || forget_pending) return ESP_ERR_INVALID_STATE;
    if (!strcmp(action, "scan")) {
        if (link != IDLE || scanning) return ESP_ERR_INVALID_STATE;
        auto_connect = false;
        device_count = 0;
        scanning = true;
        esp_err_t err = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 8, 0);
        if (err != ESP_OK) scanning = false;
        else set_message("Scanning");
        return err;
    }
    if (!strcmp(action, "connect")) {
        if (!mac || link != IDLE || scanning) return ESP_ERR_INVALID_STATE;
        peer_t *peer = NULL;
        char addr[18];
        if (has_peer(&saved)) {
            format_mac(saved.mac, addr);
            if (!strcmp(mac, addr)) peer = &saved;
        }
        for (size_t i = 0; !peer && i < device_count; ++i) {
            format_mac(devices[i].peer.mac, addr);
            if (!strcmp(mac, addr)) peer = &devices[i].peer;
        }
        if (!peer) return ESP_ERR_NOT_FOUND;
        auto_connect = false; /* Do not retry an unverified new peer forever. */
        return connect_peer(peer);
    }
    if (!strcmp(action, "disconnect")) {
        if (scanning) return ESP_ERR_INVALID_STATE;
        auto_connect = false;
        if (link == IDLE) {
            set_message("Automatic reconnection paused until reboot or Connect");
            return ESP_OK;
        }
        return disconnect_peer();
    }
    if (!strcmp(action, "forget")) {
        if (scanning || link == CONNECTING || link == DISCONNECTING || !has_peer(&saved))
            return ESP_ERR_INVALID_STATE;
        esp_err_t err = persist(NULL);
        if (err != ESP_OK) return err;
        auto_connect = false;
        if (link == IDLE) target = saved;
        memset(&saved, 0, sizeof(saved));
        forget_pending = true;
        if (link == CONNECTED) {
            err = disconnect_peer();
            if (err != ESP_OK) forget_pending = false;
            return err;
        }
        finish_forget();
        return ESP_OK;
    }
    return ESP_ERR_INVALID_ARG;
}

esp_err_t bluetooth_action_handler(httpd_req_t *req, const char *token)
{
    if (!lock) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Bluetooth unavailable");
    char body[256];
    if (!req->content_len || req->content_len >= sizeof(body))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request size");
    size_t len = 0;
    while (len < req->content_len) {
        int n = httpd_req_recv(req, body + len, req->content_len - len);
        if (n <= 0) return ESP_FAIL;
        len += n;
    }
    body[len] = 0;
    cJSON *root = cJSON_ParseWithLengthOpts(body, len + 1, NULL, true);
    if (!root) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    const char *provided = json_string(root, "token");
    const char *action = json_string(root, "action");
    if (!provided || strcmp(provided, token)) {
        cJSON_Delete(root);
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Invalid configuration token");
    }
    xSemaphoreTake(lock, portMAX_DELAY);
    esp_err_t err = action ? do_action(action, json_string(root, "mac")) : ESP_ERR_INVALID_ARG;
    xSemaphoreGive(lock);
    cJSON_Delete(root);
    if (err != ESP_OK)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, esp_err_to_name(err));
    return httpd_resp_sendstr(req, "OK");
}
