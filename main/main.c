/* ESP Radio Transmitter - network and web server. */
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/inet.h"
#include "lwip/ip4_addr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "cJSON.h"
#include "bluetooth.h"
#include "stream.h"

#define SETUP_SSID "ESP-Radio-Setup"
#define CONNECT_TIMEOUT_US (30LL * 1000000)
#define CFG_VERSION 1
#define READY BIT0
#define RETRY BIT1
#define MAX_SCAN_RESULTS 32

static const char *TAG = "radio";
typedef struct {
    uint32_t version;
    char ssid[33];
    char password[65];
    uint8_t use_static;
    uint32_t ip, mask, gateway, dns;
} network_config_t;

static network_config_t cfg;
static bool setup_mode;
static bool bluetooth_available;
static esp_netif_t *sta, *ap;
static EventGroupHandle_t events;
static httpd_handle_t server;
static char token[33];

extern const unsigned char network_html_start[] asm("_binary_network_html_start");
extern const unsigned char bluetooth_html_start[] asm("_binary_bluetooth_html_start");

static bool load_config(void)
{
    nvs_handle_t nvs;
    if (nvs_open("network", NVS_READONLY, &nvs) != ESP_OK) return false;
    size_t size = sizeof(cfg);
    esp_err_t err = nvs_get_blob(nvs, "config", &cfg, &size);
    nvs_close(nvs);
    if (err != ESP_OK || size != sizeof(cfg) || cfg.version != CFG_VERSION ||
        !cfg.ssid[0] || !memchr(cfg.ssid, 0, sizeof(cfg.ssid)) ||
        !memchr(cfg.password, 0, sizeof(cfg.password)) || cfg.use_static > 1) {
        memset(&cfg, 0, sizeof(cfg));
        return false;
    }
    return true;
}

static esp_err_t save_config(const network_config_t *next)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("network", NVS_READWRITE, &nvs);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(nvs, "config", next, sizeof(*next));
    if (err == ESP_OK) err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

static void network_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(events, READY);
        xEventGroupSetBits(events, RETRY);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = data;
        ESP_LOGI(TAG, "Station IP: " IPSTR, IP2STR(&ev->ip_info.ip));
        xEventGroupClearBits(events, RETRY);
        xEventGroupSetBits(events, READY);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        xEventGroupClearBits(events, READY);
        xEventGroupSetBits(events, RETRY);
    }
}

/* Wait for an IPv4 address, retrying failed associations within one deadline. */
static bool connect_station(void)
{
    xEventGroupClearBits(events, READY | RETRY);
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) ESP_LOGW(TAG, "Connect: %s", esp_err_to_name(err));
    int64_t deadline = esp_timer_get_time() + CONNECT_TIMEOUT_US;
    while (esp_timer_get_time() < deadline) {
        EventBits_t bits = xEventGroupWaitBits(events, READY | RETRY,
                                               pdFALSE, pdFALSE, pdMS_TO_TICKS(250));
        if (bits & READY) return true;
        if (bits & RETRY) {
            xEventGroupClearBits(events, RETRY);
            vTaskDelay(pdMS_TO_TICKS(500));
            if (xEventGroupGetBits(events) & READY) return true;
            esp_wifi_connect();
        }
    }
    return false;
}

static esp_err_t apply_static_ip(void)
{
    esp_err_t err = esp_netif_dhcpc_stop(sta);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) return err;
    esp_netif_ip_info_t info = {
        .ip.addr = cfg.ip, .netmask.addr = cfg.mask, .gw.addr = cfg.gateway
    };
    err = esp_netif_set_ip_info(sta, &info);
    if (err != ESP_OK) return err;
    esp_netif_dns_info_t dns = {
        .ip = { .type = ESP_IPADDR_TYPE_V4, .u_addr.ip4.addr = cfg.dns }
    };
    return esp_netif_set_dns_info(sta, ESP_NETIF_DNS_MAIN, &dns);
}

static void random_hex(char *out, size_t words)
{
    for (size_t i = 0; i < words; ++i)
        snprintf(out + i * 8, 9, "%08" PRIx32, esp_random());
}

static esp_err_t json_response(httpd_req_t *req, cJSON *root)
{
    if (!root) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

static esp_err_t page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, (const char *)network_html_start);
}

static esp_err_t home_handler(httpd_req_t *req)
{
    if (setup_mode) return page_handler(req);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, (const char *)bluetooth_html_start);
}

static esp_err_t bt_get_handler(httpd_req_t *req)
{
    if (setup_mode || !bluetooth_available)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bluetooth unavailable in setup mode");
    return bluetooth_status_handler(req);
}

static esp_err_t bt_post_handler(httpd_req_t *req)
{
    if (setup_mode || !bluetooth_available)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bluetooth unavailable in setup mode");
    return bluetooth_action_handler(req, token);
}

static void add_ip(cJSON *root, const char *key, uint32_t addr)
{
    char text[16] = "";
    ip4_addr_t ip = { .addr = addr };
    if (addr) ip4addr_ntoa_r(&ip, text, sizeof(text));
    cJSON_AddStringToObject(root, key, text);
}

static esp_err_t config_handler(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return json_response(req, NULL);
    cJSON_AddStringToObject(root, "token", token);
    cJSON_AddBoolToObject(root, "setup", setup_mode);
    cJSON_AddStringToObject(root, "ssid", cfg.ssid);
    cJSON_AddBoolToObject(root, "static", cfg.use_static);
    add_ip(root, "ip", cfg.ip);
    add_ip(root, "mask", cfg.mask);
    add_ip(root, "gateway", cfg.gateway);
    add_ip(root, "dns", cfg.dns);
    esp_netif_ip_info_t info = {0};
    esp_netif_get_ip_info(setup_mode ? ap : sta, &info);
    add_ip(root, "current_ip", info.ip.addr);
    return json_response(req, root);
}

static esp_err_t scan_handler(httpd_req_t *req)
{
    if (!setup_mode) return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Network setup requires factory reset");
    wifi_scan_config_t scan = {0};
    esp_err_t err = esp_wifi_scan_start(&scan, true);
    if (err != ESP_OK)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Wi-Fi scan failed; try again");
    uint16_t count = MAX_SCAN_RESULTS;
    wifi_ap_record_t *records = calloc(count, sizeof(*records));
    if (!records) {
        esp_wifi_clear_ap_list();
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
    }
    err = esp_wifi_scan_get_ap_records(&count, records);
    if (err != ESP_OK) {
        esp_wifi_clear_ap_list();
        free(records);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot read scan results");
    }
    cJSON *root = cJSON_CreateArray();
    if (!root) {
        free(records);
        return json_response(req, NULL);
    }
    for (uint16_t i = 0; i < count; ++i) {
        records[i].ssid[32] = 0;
        if (!records[i].ssid[0]) continue;
        cJSON *item = cJSON_CreateObject();
        if (!item) break;
        cJSON_AddStringToObject(item, "ssid", (char *)records[i].ssid);
        cJSON_AddNumberToObject(item, "rssi", records[i].rssi);
        cJSON_AddItemToArray(root, item);
    }
    free(records);
    return json_response(req, root);
}

static const char *get_string(cJSON *root, const char *key)
{
    cJSON *item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(item) ? item->valuestring : NULL;
}

static bool parse_ip(cJSON *root, const char *key, uint32_t *out)
{
    const char *value = get_string(root, key);
    ip4_addr_t ip;
    if (!value || !ip4addr_aton(value, &ip)) return false;
    *out = ip.addr;
    return true;
}

static bool valid_static(const network_config_t *n)
{
    uint32_t ip = ntohl(n->ip), mask = ntohl(n->mask);
    uint32_t gw = ntohl(n->gateway), dns = ntohl(n->dns);
    uint32_t host = ~mask;
    /* Require a contiguous /1.. /30 mask and usable host addresses. */
    if (!mask || host < 3 || (host & (host + 1))) return false;
    if (!ip || !gw || !dns || ip >= 0xe0000000U || gw >= 0xe0000000U ||
        dns >= 0xe0000000U || ip == gw || (ip & mask) != (gw & mask)) return false;
    if (!(ip & host) || (ip & host) == host ||
        !(gw & host) || (gw & host) == host) return false;
    return true;
}

static bool valid_password(const char *p)
{
    size_t len = strlen(p);
    if (len == 0) return true; /* Open Wi-Fi network. */
    if (len >= 8 && len <= 63) return true;
    if (len != 64) return false;
    for (size_t i = 0; i < len; ++i)
        if (!strchr("0123456789abcdefABCDEF", p[i])) return false;
    return true;
}

static const char *parse_config(cJSON *root, network_config_t *next)
{
    const char *ssid = get_string(root, "ssid");
    const char *pass = get_string(root, "password");
    cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "static");
    if (!ssid || !ssid[0] || strlen(ssid) > 32) return "SSID must contain 1-32 bytes";
    if (!pass || !valid_password(pass)) return "Invalid Wi-Fi password (8-63 bytes or 64 hex digits)";
    if (!cJSON_IsBool(mode)) return "Invalid IP assignment";
    next->version = CFG_VERSION;
    strcpy(next->ssid, ssid);
    strcpy(next->password, pass);
    next->use_static = cJSON_IsTrue(mode);
    if (next->use_static &&
        (!parse_ip(root, "ip", &next->ip) || !parse_ip(root, "mask", &next->mask) ||
         !parse_ip(root, "gateway", &next->gateway) || !parse_ip(root, "dns", &next->dns) ||
         !valid_static(next))) return "Invalid static IPv4 configuration";
    return NULL;
}

static esp_err_t save_handler(httpd_req_t *req)
{
    if (!setup_mode) return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Network setup requires factory reset");
    char body[1024];
    if (req->content_len == 0 || req->content_len >= sizeof(body))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid request size");
    size_t received = 0;
    while (received < req->content_len) {
        int n = httpd_req_recv(req, body + received, req->content_len - received);
        if (n <= 0) return ESP_FAIL;
        received += n;
    }
    body[received] = 0;
    cJSON *root = cJSON_ParseWithLengthOpts(body, received + 1, NULL, true);
    if (!root) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    const char *provided = get_string(root, "token");
    if (!provided || strcmp(provided, token)) {
        cJSON_Delete(root);
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Invalid configuration token");
    }
    network_config_t next = {0};
    const char *error = parse_config(root, &next);
    cJSON_Delete(root);
    if (error) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, error);
    esp_err_t err = save_config(&next);
    memset(&next, 0, sizeof(next));
    if (err != ESP_OK)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot save configuration");
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_sendstr(req, "Configuration saved. Rebooting...");
    vTaskDelay(pdMS_TO_TICKS(1200));
    esp_restart();
    return ESP_OK;
}

/* A reset marker is committed first. NVS is erased on the next boot, before
 * Wi-Fi or Bluetooth can open their own NVS handles or write bond data. */
static esp_err_t factory_handler(httpd_req_t *req)
{
    char body[64];
    if (!req->content_len || req->content_len >= sizeof(body))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid reset request");
    size_t received = 0;
    while (received < req->content_len) {
        int n = httpd_req_recv(req, body + received, req->content_len - received);
        if (n <= 0) return ESP_FAIL;
        received += n;
    }
    body[received] = 0;
    if (strcmp(body, token))
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Invalid configuration token");
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("factory_reset", NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_u8(nvs, "pending", 1);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK)
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Cannot schedule factory reset");
    httpd_resp_sendstr(req, "Factory reset scheduled. Rebooting into ESP-Radio-Setup...");
    vTaskDelay(pdMS_TO_TICKS(1200));
    esp_restart();
    return ESP_OK;
}

static void reset_if_requested(void)
{
    nvs_handle_t nvs;
    uint8_t pending = 0;
    if (nvs_open("factory_reset", NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, "pending", &pending);
        nvs_close(nvs);
    }
    if (pending) {
        ESP_LOGI(TAG, "Factory reset: erasing NVS (firmware preserved)");
        ESP_ERROR_CHECK(nvs_flash_deinit());
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }
}

static esp_err_t network_page_handler(httpd_req_t *req)
{
    return setup_mode ? page_handler(req) : home_handler(req);
}

static void start_web(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 8192;
    config.max_uri_handlers = 8;
    ESP_ERROR_CHECK(httpd_start(&server, &config));
    const httpd_uri_t routes[] = {
        { .uri = "/", .method = HTTP_GET, .handler = home_handler },
        { .uri = "/network", .method = HTTP_GET, .handler = network_page_handler },
        { .uri = "/api/factory-reset", .method = HTTP_POST, .handler = factory_handler },
        { .uri = "/api/bluetooth", .method = HTTP_GET, .handler = bt_get_handler },
        { .uri = "/api/bluetooth", .method = HTTP_POST, .handler = bt_post_handler },
        { .uri = "/api/config", .method = HTTP_GET, .handler = config_handler },
        { .uri = "/api/scan", .method = HTTP_GET, .handler = scan_handler },
        { .uri = "/api/config", .method = HTTP_POST, .handler = save_handler }
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i)
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &routes[i]));
}

static void start_setup(void)
{
    stream_disable();
    if (server) {
        ESP_ERROR_CHECK(httpd_stop(server));
        server = NULL;
    }
    ESP_ERROR_CHECK(esp_wifi_stop());
    setup_mode = true;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    wifi_config_t setup = {0};
    strcpy((char *)setup.ap.ssid, SETUP_SSID);
    setup.ap.ssid_len = strlen(SETUP_SSID);
    setup.ap.channel = 1;
    setup.ap.authmode = WIFI_AUTH_OPEN;
    setup.ap.max_connection = 2;
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &setup));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "Setup AP: %s", SETUP_SSID);
    ESP_LOGI(TAG, "Setup URL: http://192.168.4.1/");
    start_web();
}

void app_main(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    reset_if_requested();
    bool configured = load_config();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    events = xEventGroupCreate();
    if (!events) abort();
    sta = esp_netif_create_default_wifi_sta();
    ap = esp_netif_create_default_wifi_ap();
    if (!sta || !ap) abort();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    /* Credentials are only persisted by our own configuration code. */
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, network_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, network_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    if (configured) {
        wifi_config_t station = {0};
        memcpy(station.sta.ssid, cfg.ssid, strlen(cfg.ssid));
        memcpy(station.sta.password, cfg.password, strlen(cfg.password));
        station.sta.threshold.authmode = cfg.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        /* Compare all matching access points before selecting the strongest. */
        station.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        station.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &station));
    }
    ESP_ERROR_CHECK(esp_wifi_start());
    random_hex(token, 4);

    if (!configured || (cfg.use_static && apply_static_ip() != ESP_OK) ||
        !connect_station()) {
        start_setup();
        return;
    }
    ESP_LOGI(TAG, "Network ready; HTTP server on port 80");
    esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ps_err != ESP_OK) ESP_LOGW(TAG, "Wi-Fi power save: %s", esp_err_to_name(ps_err));
    esp_err_t bt_err = bluetooth_init();
    bluetooth_available = bt_err == ESP_OK;
    if (!bluetooth_available) ESP_LOGE(TAG, "Bluetooth initialization failed: %s", esp_err_to_name(bt_err));
    else {
        esp_err_t rx_err = stream_init();
        if (rx_err != ESP_OK) ESP_LOGE(TAG, "Stream initialization failed: %s", esp_err_to_name(rx_err));
    }
    start_web();

    /* Recover after a later network loss, using the same 30-second budget. */
    for (;;) {
        xEventGroupWaitBits(events, RETRY, pdFALSE, pdFALSE, portMAX_DELAY);
        if (xEventGroupGetBits(events) & READY) {
            xEventGroupClearBits(events, RETRY);
            continue;
        }
        ESP_LOGW(TAG, "Network lost; reconnecting");
        esp_wifi_disconnect();
        if (!connect_station()) {
            ESP_LOGW(TAG, "Network unavailable; entering setup mode");
            start_setup();
            return;
        }
    }
}
