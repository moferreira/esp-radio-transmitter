#pragma once
#include <stdbool.h>
#include "esp_err.h"
#include "esp_http_server.h"

/* First-boot rollback health check; no monitoring task in normal operation. */
void firmware_trial_begin(void);
bool firmware_trial_pending(void);
void firmware_trial_finish(bool healthy);
esp_err_t firmware_page(httpd_req_t *req);
esp_err_t firmware_upload(httpd_req_t *req, const char *token, bool *restart_pending);
