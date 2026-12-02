#pragma once
#include "esp_err.h"
#include "esp_http_server.h"
#include <stdbool.h>
#include <stdint.h>

esp_err_t bluetooth_init(bool debug_mode);
bool bluetooth_has_saved_peer(void);
bool bluetooth_pairing_complete(void);
bool bluetooth_ready(void);
void bluetooth_pause_for_update(void);
bool bluetooth_remote_stop(uint32_t source_ip, uint16_t source_port);
void bluetooth_debug_report(void);
esp_err_t bluetooth_status_handler(httpd_req_t *req);
esp_err_t bluetooth_action_handler(httpd_req_t *req, const char *token);
