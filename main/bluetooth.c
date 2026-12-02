/* Bluetooth Classic A2DP source and local pairing control. */
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/time.h>
#include "lwip/sockets.h"
#include "lwip/ip4_addr.h"
#include "esp_system.h"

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

#define MAX_DEVICES 24
#define NAME_SIZE 249
#define RETRY_US (5LL * 1000000)
#define CONNECT_US (30LL * 1000000)
#define DISCONNECT_US (15LL * 1000000)
#define MEDIA_TIMEOUT_US (10LL * 1000000)
/* Configurable at build time; must exceed the RTP source-lock timeout. */
#ifndef RADIO_IDLE_DISCONNECT_SECONDS
#define RADIO_IDLE_DISCONNECT_SECONDS 30
#endif
#define IDLE_DISCONNECT_US (RADIO_IDLE_DISCONNECT_SECONDS * 1000000LL)
#define HTTP_STOP_US 1500000LL
#define LOSS_REASON_US 1500000LL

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
static TaskHandle_t bt_task_handle;
/* Only the pairing screen needs the scan list. */
static device_t *devices;
static size_t device_count;
static peer_t saved, target;
static bool ready, scanning, auto_connect, forget_pending;
static link_state_t bt_link_state;
static media_state_t media;
static int64_t retry_at, connect_at, media_deadline;
static char message[128] = "Initializing Bluetooth";
static atomic_bool stream_output;
static int64_t next_media_attempt;
/* Immutable after initialization; no extra polling in Normal Mode. */
static bool debug_enabled;
/* Pairing remains manual; only a boot with a saved peer is operational. */
static bool operational, updating;
static int64_t disconnect_deadline;
static uint32_t pending_stop_ip, pending_stop_generation, attempt_generation;
static uint16_t pending_stop_port;
/* GAP and A2DP callbacks can arrive in either order. Correlate only
 * events from the current established link, before attempting reconnect. */
static stream_control_t lost_source;
static bool loss_pending, loss_normal;
static int64_t lost_at, acl_at;
static int acl_hci;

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

/* These helpers only observe state. The caller holds the Bluetooth lock.
 * stream_debug_active() does not expire or clear the RTP source. */
static const char *link_name(link_state_t state)
{
    switch (state) {
    case IDLE: return "IDLE";
    case CONNECTING: return "CONNECTING";
    case CONNECTED: return "CONNECTED";
    case DISCONNECTING: return "DISCONNECTING";
    default: return "UNKNOWN";
    }
}

static const char *media_name(media_state_t state)
{
    switch (state) {
    case MEDIA_IDLE: return "IDLE";
    case MEDIA_STARTING: return "STARTING";
    case MEDIA_PLAYING: return "PLAYING";
    case MEDIA_STOPPING: return "STOPPING";
    default: return "UNKNOWN";
    }
}

static const char *a2dp_state_name(esp_a2d_connection_state_t state)
{
    switch (state) {
    case ESP_A2D_CONNECTION_STATE_DISCONNECTED: return "DISCONNECTED";
    case ESP_A2D_CONNECTION_STATE_CONNECTING: return "CONNECTING";
    case ESP_A2D_CONNECTION_STATE_CONNECTED: return "CONNECTED";
    case ESP_A2D_CONNECTION_STATE_DISCONNECTING: return "DISCONNECTING";
    default: return "UNKNOWN";
    }
}

/* ESP-IDF 5.5.x btc_hci_to_esp_status() maps most HCI reasons to
 * BASE_FOR_HCI_ERR | reason, with explicit exceptions below.
 * Never interpret a plain esp_bt_status_t as a raw HCI reason. */
static int hci_from_gap_status(esp_bt_status_t status)
{
    if (status >= ESP_BT_STATUS_BASE_FOR_HCI_ERR &&
        status <= ESP_BT_STATUS_BASE_FOR_HCI_ERR + 0xff)
        return (int)status - ESP_BT_STATUS_BASE_FOR_HCI_ERR;
    switch (status) {
    case ESP_BT_STATUS_SUCCESS: return ESP_HCI_ERR_SUCCESS;
    case ESP_BT_STATUS_TIMEOUT: return ESP_HCI_ERR_CONN_ACCEPT_TIMEOUT;
    case ESP_BT_STATUS_PENDING: return ESP_HCI_ERR_UNKNOWN_CMD;
    case ESP_BT_STATUS_UNACCEPT_CONN_INTERVAL: return ESP_HCI_ERR_UNACCEPT_CONN_PARAM;
    case ESP_BT_STATUS_PARAM_OUT_OF_RANGE: return ESP_HCI_ERR_PARAM_OUT_OF_MANDATORY_RANGE;
    case ESP_BT_STATUS_ERR_ILLEGAL_PARAMETER_FMT: return ESP_HCI_ERR_INVALID_PARAM;
    case ESP_BT_STATUS_UNSUPPORTED: return ESP_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL;
    default: return -1;
    }
}

static const char *hci_description(int hci)
{
    switch (hci) {
    case 0x00: return "Success";
    case 0x01: return "Unknown HCI command";
    case 0x02: return "Unknown connection identifier";
    case 0x03: return "Hardware failure";
    case 0x04: return "Page timeout";
    case 0x05: return "Authentication failure";
    case 0x06: return "PIN or key missing";
    case 0x07: return "Memory capacity exceeded";
    case 0x08: return "Connection timeout";
    case 0x09: return "Connection limit exceeded";
    case 0x0b: return "Connection already exists";
    case 0x0c: return "Command disallowed";
    case 0x0d: return "Connection rejected: limited resources";
    case 0x0e: return "Connection rejected: security";
    case 0x0f: return "Connection rejected: unacceptable address";
    case 0x10: return "Connection accept timeout";
    case 0x11: return "Unsupported feature or parameter";
    case 0x12: return "Invalid HCI command parameters";
    case 0x13: return "Remote user terminated connection";
    case 0x14: return "Remote device low resources";
    case 0x15: return "Remote device power off";
    case 0x16: return "Local host terminated connection";
    case 0x17: return "Repeated attempts";
    case 0x18: return "Pairing not allowed";
    case 0x1f: return "Unspecified error";
    case 0x22: return "LMP response timeout";
    case 0x30: return "Parameter out of mandatory range";
    case 0x3a: return "Controller busy";
    case 0x3b: return "Unacceptable connection parameters";
    case 0x3e: return "Connection failed to establish";
    case 0x44: return "Operation cancelled by host";
    default: return "Unclassified HCI reason";
    }
}

static void debug_acl(const char *event, const uint8_t *addr, uint16_t handle,
                      esp_bt_status_t status)
{
    if (!debug_enabled) return;
    char mac[18];
    format_mac(addr, mac);
    int hci = hci_from_gap_status(status);
    char reason[12] = "unknown";
    if (hci >= 0) snprintf(reason, sizeof(reason), "0x%02X", (unsigned)hci);
    ESP_LOGI(TAG, "BT_DIAG ACL_%s peer=%s handle=0x%04X esp_status=0x%03X hci=%s (%s) link=%s media=%s rtp=%d",
             event, mac, (unsigned)handle, (unsigned)status, reason,
             hci >= 0 ? hci_description(hci) : "Unmapped ESP status",
             link_name(bt_link_state), media_name(media), stream_debug_active());
}

static void debug_request(const char *event, esp_err_t result)
{
    if (!debug_enabled) return;
    char mac[18];
    format_mac(target.mac, mac);
    ESP_LOGI(TAG, "BT_DIAG %s peer=%s result=%s link=%s media=%s rtp=%d auto_connect=%d",
             event, mac, esp_err_to_name(result), link_name(bt_link_state),
             media_name(media), stream_debug_active(), auto_connect);
}

static void debug_a2dp(const esp_a2d_cb_param_t *p)
{
    if (!debug_enabled) return;
    char mac[18];
    format_mac(p->conn_stat.remote_bda, mac);
    const char *reason = "n/a";
    int code = -1;
    if (p->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
        code = (int)p->conn_stat.disc_rsn;
        if (code == ESP_A2D_DISC_RSN_NORMAL) reason = "Normal (local or remote)";
        else if (code == ESP_A2D_DISC_RSN_ABNORMAL) reason = "Abnormal (signal loss)";
        else reason = "Unknown";
    }
    ESP_LOGI(TAG, "BT_DIAG A2DP_STATE peer=%s state=%s disc_rsn=%d (%s) link_before=%s media=%s rtp=%d",
             mac, a2dp_state_name(p->conn_stat.state), code, reason,
             link_name(bt_link_state), media_name(media), stream_debug_active());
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
    if (!ready || scanning || bt_link_state != IDLE || forget_pending || !has_peer(peer))
        return ESP_ERR_INVALID_STATE;
    target = *peer;
    bt_link_state = CONNECTING;
    connect_at = esp_timer_get_time() + CONNECT_US;
    esp_err_t err = esp_a2d_source_connect(target.mac);
    if (err != ESP_OK) {
        bt_link_state = IDLE;
        retry_at = esp_timer_get_time() + RETRY_US;
        set_error("Connect failed", err);
    } else set_message("Connecting");
    debug_request("CONNECT_REQUEST", err);
    return err;
}

static esp_err_t disconnect_peer(void)
{
    if (bt_link_state != CONNECTED && bt_link_state != CONNECTING) return ESP_ERR_INVALID_STATE;
    atomic_store(&stream_output, false);
    esp_err_t err = esp_a2d_source_disconnect(target.mac);
    if (err == ESP_OK || operational) {
        /* In operational mode even a rejected request needs bounded
         * recovery. Do not pretend the stack is already disconnected. */
        bt_link_state = DISCONNECTING;
        if (operational) media = MEDIA_IDLE;
        disconnect_deadline = esp_timer_get_time() + DISCONNECT_US;
    }
    if (err == ESP_OK) set_message("Disconnecting");
    else set_error("Disconnect failed", err);
    debug_request("DISCONNECT_REQUEST", err);
    return err;
}

/* Lock held. Suppress locally before scheduling the network notification;
 * the callback must not perform network I/O or wait for the sender. */
static void speaker_stop(const stream_control_t *source)
{
    if (!operational || updating || !source->ip || source->blocked ||
        !source->last_packet_us ||
        esp_timer_get_time() - source->last_packet_us >= IDLE_DISCONNECT_US)
        return;
    if (!stream_stop_source(source->ip, source->generation, source->port)) return;
    atomic_store(&stream_output, false);
    pending_stop_ip = source->ip;
    pending_stop_generation = source->generation;
    pending_stop_port = source->port;
    loss_pending = false;
    set_message("Speaker disconnected normally; stopping stream");
    if (bt_task_handle) xTaskNotifyGive(bt_task_handle);
}

/* Called under the Bluetooth lock. A2DP normal is not conclusive if
 * the controller subsequently reports a link timeout or another failure. */
static void resolve_loss(stream_control_t *source, int64_t now)
{
    if (!loss_pending) return;
    if (updating || source->blocked || source->ip != lost_source.ip ||
        source->generation != lost_source.generation) {
        loss_pending = false;
        return;
    }
    bool have_acl = acl_at && acl_at >= lost_at - LOSS_REASON_US &&
        acl_at <= lost_at + LOSS_REASON_US;
    if (!have_acl && now - lost_at < LOSS_REASON_US) return;
    bool stop = have_acl && (acl_hci == ESP_HCI_ERR_REMOTE_POWER_OFF ||
        (loss_normal && (acl_hci == ESP_HCI_ERR_SUCCESS ||
            acl_hci == ESP_HCI_ERR_REMOTE_USER_TERM_CONN)));
    if (debug_enabled)
        ESP_LOGI(TAG, "BT_DIAG LOSS_DECISION normal=%d hci=%d stop=%d",
                 loss_normal, have_acl ? acl_hci : -1, stop);
    loss_pending = false;
    acl_at = 0;
    if (stop) {
        speaker_stop(&lost_source);
        stream_control_snapshot(source);
    }
}

/* One short, nonblocking TCP transaction, outside the Bluetooth lock and
 * callbacks. No permanent HTTP client/task, TLS or dynamic JSON buffers. */
static bool socket_ready(int fd, bool writing, int64_t deadline)
{
    for (;;) {
        int64_t left = deadline - esp_timer_get_time();
        if (left <= 0) return false;
        struct timeval tv = {.tv_sec = left / 1000000, .tv_usec = left % 1000000};
        fd_set set;
        FD_ZERO(&set);
        FD_SET(fd, &set);
        int n = select(fd + 1, writing ? NULL : &set,
                       writing ? &set : NULL, NULL, &tv);
        if (n > 0) return true;
        if (n == 0 || errno != EINTR) return false;
    }
}

static void post_sender_stop(uint32_t ip, uint16_t port)
{
    char host[16], request[192], response[13] = {0};
    ip4_addr_t addr = {.addr = ip};
    if (!ip4addr_ntoa_r(&addr, host, sizeof(host))) return;
    /* Only the agreed local HTTP endpoint, not an arbitrary supplied URL. */
    int len = snprintf(request, sizeof(request),
        "POST /api/receiver/stop HTTP/1.1\r\nHost: %s\r\n"
        "X-Radio-Control: 1\r\nX-Radio-RTP-Port: %u\r\n"
        "Content-Length: 0\r\nConnection: close\r\n\r\n", host, (unsigned)port);
    if (len <= 0 || len >= (int)sizeof(request)) return;
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {
        ESP_LOGW(TAG, "STOP notification: socket unavailable");
        return;
    }
    int64_t deadline = esp_timer_get_time() + HTTP_STOP_US;
    bool ok = false;
    struct sockaddr_in remote = {
        .sin_family = AF_INET, .sin_port = htons(80), .sin_addr.s_addr = ip
    };
    if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) goto done;
    if (connect(fd, (struct sockaddr *)&remote, sizeof(remote)) < 0) {
        if (errno != EINPROGRESS && errno != EWOULDBLOCK) goto done;
        if (!socket_ready(fd, true, deadline)) goto done;
        int error = 0;
        socklen_t size = sizeof(error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0 || error) goto done;
    }
    for (int sent = 0; sent < len;) {
        if (!socket_ready(fd, true, deadline)) goto done;
        int n = send(fd, request + sent, len - sent, 0);
        if (n > 0) sent += n;
        else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) goto done;
    }
    for (size_t got = 0; got < sizeof(response) - 1;) {
        if (!socket_ready(fd, false, deadline)) goto done;
        int n = recv(fd, response + got, sizeof(response) - 1 - got, 0);
        if (n > 0) got += n;
        else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) goto done;
    }
    ok = !strncmp(response, "HTTP/1.", 7) && response[8] == ' ' && response[9] == '2';
done:
    close(fd);
    if (ok) ESP_LOGI(TAG, "STOP notification to %s acknowledged", host);
    else ESP_LOGW(TAG, "STOP notification to %s not acknowledged; source remains suppressed", host);
}

static void finish_forget(void)
{
    if (!forget_pending || bt_link_state != IDLE) return;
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
    if (!devices) return;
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
    case ESP_BT_GAP_ACL_CONN_CMPL_STAT_EVT:
        debug_acl("CONNECT_COMPLETE", p->acl_conn_cmpl_stat.bda,
                  p->acl_conn_cmpl_stat.handle, p->acl_conn_cmpl_stat.stat);
        break;
    case ESP_BT_GAP_ACL_DISCONN_CMPL_STAT_EVT:
        debug_acl("DISCONNECT_COMPLETE", p->acl_disconn_cmpl_stat.bda,
                  p->acl_disconn_cmpl_stat.handle, p->acl_disconn_cmpl_stat.reason);
        /* A local Stop has already moved link to DISCONNECTING.
         * Do not interpret that ACL completion as the speaker's Stop. */
        if (operational && !updating && same_mac(p->acl_disconn_cmpl_stat.bda, target.mac) &&
            (bt_link_state == CONNECTED || (bt_link_state == IDLE && loss_pending))) {
            acl_at = esp_timer_get_time();
            acl_hci = hci_from_gap_status(p->acl_disconn_cmpl_stat.reason);
            if (bt_link_state == CONNECTED && acl_hci == ESP_HCI_ERR_REMOTE_POWER_OFF) {
                stream_control_t source;
                stream_control_snapshot(&source);
                speaker_stop(&source);
            }
            if (bt_task_handle) xTaskNotifyGive(bt_task_handle);
        }
        break;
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
                                    bt_link_state == CONNECTING && same_mac(p->cfm_req.bda, target.mac));
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        /* Legacy speakers commonly use 0000. Other PINs are not supported. */
        esp_bt_pin_code_t pin = {'0','0','0','0'};
        bool accept = bt_link_state == CONNECTING && same_mac(p->pin_req.bda, target.mac) &&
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

/* Internal SBC encoder requests signed 16-bit stereo PCM. */
static int32_t audio_callback(uint8_t *data, int32_t len)
{
    if (!data || len <= 0) return 0;
    /* Copy PCM first, then zero only the unfilled part. */
    size_t supplied = atomic_load(&stream_output) ? stream_read(data, len) : 0;
    if (supplied < (size_t)len) memset(data + supplied, 0, (size_t)len - supplied);
    return len;
}

static void a2dp_callback(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *p)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    switch (event) {
    case ESP_A2D_PROF_STATE_EVT:
        ready = p->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS;
        set_message(ready ? "Bluetooth ready" : "A2DP initialization failed");
        break;
    case ESP_A2D_CONNECTION_STATE_EVT:
        debug_a2dp(p);
        if (!same_mac(p->conn_stat.remote_bda, target.mac)) {
            if (p->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED)
                esp_a2d_source_disconnect(p->conn_stat.remote_bda);
            break;
        }
        if (p->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            if (bt_link_state == DISCONNECTING || forget_pending || updating) {
                esp_a2d_source_disconnect(target.mac);
                break;
            }
            bt_link_state = CONNECTED;
            loss_pending = false;
            acl_at = 0;
            auto_connect = true;
            if (memcmp(&saved, &target, sizeof(saved)) != 0) {
                esp_err_t err = persist(&target);
                if (err != ESP_OK) set_error("Connected, but saving peer failed", err);
                else {
                    saved = target;
                    set_message("Connected and saved");
                }
            } else set_message("Connected");
            if (has_peer(&saved) && same_mac(saved.mac, target.mac)) {
                free(devices);
                devices = NULL;
                device_count = 0;
            }
        } else if (p->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            /* Only a previously established link can signal user Stop.
             * A failed connect/cancel or our own Stop must not stop VLC. */
            if (operational && !updating && bt_link_state == CONNECTED) {
                stream_control_t source;
                stream_control_snapshot(&source);
                if (!source.blocked && source.ip && source.last_packet_us &&
                    esp_timer_get_time() - source.last_packet_us < IDLE_DISCONNECT_US) {
                    lost_source = source;
                    attempt_generation = source.generation;
                    loss_normal = p->conn_stat.disc_rsn == ESP_A2D_DISC_RSN_NORMAL;
                    lost_at = esp_timer_get_time();
                    loss_pending = true;
                }
            }
            atomic_store(&stream_output, false);
            media = MEDIA_IDLE;
            bt_link_state = IDLE;
            disconnect_deadline = 0;
            retry_at = esp_timer_get_time() + RETRY_US;
            set_message("Disconnected");
            finish_forget();
        }
        break;
    case ESP_A2D_MEDIA_CTRL_ACK_EVT: {
        bool ok = p->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS;
        if (bt_link_state != CONNECTED) break;
        if (p->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_START && media == MEDIA_STARTING) {
            if (ok) {
                media = MEDIA_PLAYING;
                atomic_store(&stream_output, true);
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
    media_deadline = esp_timer_get_time() + MEDIA_TIMEOUT_US;
    esp_err_t err = esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
    if (err != ESP_OK) {
        media = MEDIA_IDLE;
        next_media_attempt = esp_timer_get_time() + 2000000;
    } else set_message("Starting network audio");
    return err;
}

static void bluetooth_task(void *arg)
{
    for (;;) {
        /* Wake immediately on the first RTP packet; retain the timeout only
         * for reconnect, retries and idle-stream housekeeping. */
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
        xSemaphoreTake(lock, portMAX_DELAY);
        int64_t now = esp_timer_get_time();
        stream_control_t source;
        stream_control_snapshot(&source);
        resolve_loss(&source, now);
        /* A fresh source can start immediately; the retry deadline still
         * applies after a failed attempt. No connection without RTP. */
        if (ready && !scanning && !forget_pending && !updating && !loss_pending &&
            auto_connect && bt_link_state == IDLE && has_peer(&saved) && (!operational || source.active) &&
            (now >= retry_at || (operational && source.generation != attempt_generation))) {
            acl_at = 0;
            attempt_generation = source.generation;
            connect_peer(&saved);
        }
        if (operational && !updating && (bt_link_state == CONNECTED || bt_link_state == CONNECTING) &&
            (source.blocked || !source.last_packet_us ||
             now - source.last_packet_us >= IDLE_DISCONNECT_US)) {
            debug_request("STREAM_STOP_OR_IDLE", ESP_OK);
            disconnect_peer();
        }
        /* ACL is already gone but the A2DP state callback never arrived. */
        if (operational && !updating && bt_link_state == CONNECTED && acl_at &&
            now - acl_at >= LOSS_REASON_US) {
            debug_request("ACL_LOST_WITHOUT_A2DP", ESP_ERR_TIMEOUT);
            disconnect_peer();
        }
        if (bt_link_state == CONNECTING && now >= connect_at) {
            debug_request("CONNECT_TIMEOUT", ESP_ERR_TIMEOUT);
            disconnect_peer();
            connect_at = now + CONNECT_US;
        }
        /* The stack is stuck if it never acknowledges disconnect.
         * Reboot only when the old stopped stream is no longer arriving,
         * so recovery cannot wake a deliberately switched-off speaker.
         * Never interrupt an OTA upload. */
        bool stopped_packets_arriving = source.blocked &&
            now - source.last_packet_us < STREAM_SOURCE_TIMEOUT_US;
        bool recover = operational && !updating && bt_link_state == DISCONNECTING &&
            disconnect_deadline && now >= disconnect_deadline && !stopped_packets_arriving;
        if (!updating && bt_link_state == CONNECTED && media == MEDIA_IDLE && now >= next_media_attempt &&
            stream_active()) start_media();
        if (!updating && bt_link_state == CONNECTED && media == MEDIA_PLAYING && !stream_active()) {
            atomic_store(&stream_output, false);
            if (esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_SUSPEND) == ESP_OK) {
                media = MEDIA_STOPPING;
                media_deadline = now + MEDIA_TIMEOUT_US;
            } else {
                media = MEDIA_IDLE;
                set_message("Audio muted; suspend failed");
            }
        } else if ((media == MEDIA_STARTING || media == MEDIA_STOPPING) &&
                   now >= media_deadline) {
            atomic_store(&stream_output, false);
            media = MEDIA_IDLE;
            next_media_attempt = now + 2000000;
            set_message("Audio command timed out");
        }
        uint32_t notify_ip = pending_stop_ip;
        uint32_t notify_generation = pending_stop_generation;
        uint16_t notify_port = pending_stop_port;
        pending_stop_ip = pending_stop_generation = 0;
        pending_stop_port = 0;
        xSemaphoreGive(lock);
        if (notify_ip) {
            stream_control_snapshot(&source);
            if (source.blocked && source.ip == notify_ip &&
                source.generation == notify_generation && source.port == notify_port)
                post_sender_stop(notify_ip, notify_port);
        }
        if (recover) {
            /* Recheck after the unlocked HTTP operation. OTA may have
             * started or a delayed disconnect callback may have arrived. */
            xSemaphoreTake(lock, portMAX_DELAY);
            stream_control_snapshot(&source);
            if (!updating && bt_link_state == DISCONNECTING && disconnect_deadline &&
                esp_timer_get_time() >= disconnect_deadline &&
                (!source.blocked || esp_timer_get_time() - source.last_packet_us >= STREAM_SOURCE_TIMEOUT_US)) {
                ESP_LOGW(TAG, "DISCONNECTING timeout; restarting Bluetooth system");
                esp_restart();
            }
            xSemaphoreGive(lock);
        }
    }
}

esp_err_t bluetooth_init(bool debug_mode)
{
    lock = xSemaphoreCreateMutex();
    if (!lock) return ESP_ERR_NO_MEM;
    load_peer();
    operational = has_peer(&saved);
    debug_enabled = debug_mode && operational;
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
    TRY(esp_a2d_source_register_data_callback(audio_callback));
#undef TRY
    if (xTaskCreate(bluetooth_task, "bluetooth", 4096, NULL, 5, &bt_task_handle) != pdPASS)
        return ESP_ERR_NO_MEM;
    stream_set_wakeup_task(bt_task_handle);
    return ESP_OK;
}

bool bluetooth_ready(void)
{
    if (!lock) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool value = ready;
    xSemaphoreGive(lock);
    return value;
}

void bluetooth_pause_for_update(void)
{
    if (!lock) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    updating = true;
    loss_pending = false;
    acl_at = 0;
    pending_stop_ip = pending_stop_generation = 0;
    pending_stop_port = 0;
    auto_connect = false;
    atomic_store(&stream_output, false);
    if (bt_link_state == CONNECTED || bt_link_state == CONNECTING) disconnect_peer();
    xSemaphoreGive(lock);
}

bool bluetooth_remote_stop(uint32_t ip, uint16_t port)
{
    if (!lock) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool accepted = operational && !updating && stream_stop_source(ip, 0, port);
    if (accepted) {
        pending_stop_ip = pending_stop_generation = 0;
        pending_stop_port = 0;
        loss_pending = false;
        acl_at = 0;
        atomic_store(&stream_output, false);
        if (bt_link_state == CONNECTED || bt_link_state == CONNECTING) disconnect_peer();
        set_message("Stop requested by media server");
    }
    xSemaphoreGive(lock);
    if (accepted && bt_task_handle) xTaskNotifyGive(bt_task_handle);
    return accepted;
}

bool bluetooth_has_saved_peer(void)
{
    if (!lock) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool result = has_peer(&saved);
    xSemaphoreGive(lock);
    return result;
}

bool bluetooth_pairing_complete(void)
{
    if (!lock) return false;
    xSemaphoreTake(lock, portMAX_DELAY);
    bool result = bt_link_state == CONNECTED && has_peer(&saved) &&
                  same_mac(saved.mac, target.mac);
    xSemaphoreGive(lock);
    return result;
}

/* Called only by the Debug Mode reporting task, never by HTTP. */
void bluetooth_debug_report(void)
{
    if (!lock) return;
    char mac[18] = "";
    bool connected, playing, is_ready, reconnect, is_scanning, forgetting, rtp;
    stream_control_t source;
    link_state_t state;
    media_state_t media_state;
    int64_t retry_ms = -1, connect_ms = -1, disconnect_ms = -1;
    xSemaphoreTake(lock, portMAX_DELAY);
    state = bt_link_state;
    media_state = media;
    connected = bt_link_state == CONNECTED;
    playing = media == MEDIA_PLAYING;
    is_ready = ready;
    reconnect = auto_connect;
    is_scanning = scanning;
    forgetting = forget_pending;
    stream_control_snapshot(&source);
    rtp = source.active;
    int64_t now = esp_timer_get_time();
    if (bt_link_state == IDLE && auto_connect && has_peer(&saved) && (!operational || rtp))
        retry_ms = retry_at > now ? (retry_at - now) / 1000 : 0;
    if (bt_link_state == CONNECTING)
        connect_ms = connect_at > now ? (connect_at - now) / 1000 : 0;
    if (bt_link_state == DISCONNECTING && disconnect_deadline)
        disconnect_ms = disconnect_deadline > now ? (disconnect_deadline - now) / 1000 : 0;
    if (has_peer(&saved)) format_mac(saved.mac, mac);
    xSemaphoreGive(lock);
    ESP_LOGI(TAG, "ready=%d connected=%d playing=%d peer=%s BT task stack minimum free=%u B",
             is_ready, connected, playing, mac,
             bt_task_handle ? (unsigned)uxTaskGetStackHighWaterMark(bt_task_handle) : 0);
    ESP_LOGI(TAG, "BT_DIAG STATUS link=%s media=%s rtp=%d suppressed=%d auto_connect=%d scanning=%d forgetting=%d retry_ms=%" PRId64 " connect_timeout_ms=%" PRId64 " disconnect_timeout_ms=%" PRId64,
             link_name(state), media_name(media_state), rtp, source.blocked, reconnect,
             is_scanning, forgetting, retry_ms, connect_ms, disconnect_ms);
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
    const char *states[] = {"disconnected", "connecting", "connected", "disconnecting"};
    cJSON_AddStringToObject(root, "state", states[bt_link_state]);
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
        if (bt_link_state != IDLE || scanning) return ESP_ERR_INVALID_STATE;
        if (!devices) {
            devices = calloc(MAX_DEVICES, sizeof(*devices));
            if (!devices) return ESP_ERR_NO_MEM;
        }
        auto_connect = false;
        device_count = 0;
        scanning = true;
        esp_err_t err = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 8, 0);
        if (err != ESP_OK) {
            scanning = false;
            free(devices);
            devices = NULL;
        } else set_message("Scanning");
        return err;
    }
    if (!strcmp(action, "connect")) {
        if (!mac || bt_link_state != IDLE || scanning) return ESP_ERR_INVALID_STATE;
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
        if (bt_link_state == IDLE) {
            set_message("Automatic reconnection paused until reboot or Connect");
            return ESP_OK;
        }
        return disconnect_peer();
    }
    if (!strcmp(action, "forget")) {
        if (scanning || bt_link_state == CONNECTING || bt_link_state == DISCONNECTING || !has_peer(&saved))
            return ESP_ERR_INVALID_STATE;
        esp_err_t err = persist(NULL);
        if (err != ESP_OK) return err;
        auto_connect = false;
        if (bt_link_state == IDLE) target = saved;
        memset(&saved, 0, sizeof(saved));
        forget_pending = true;
        if (bt_link_state == CONNECTED) {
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
