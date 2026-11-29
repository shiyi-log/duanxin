#pragma once
#include "fw_config.h"

esp_err_t monitor_client_start(void);
esp_err_t monitor_client_enroll(const fw_config_t *config, const char *code,
                                bool recover_pending, fw_config_t *paired);
esp_err_t monitor_client_event(const fw_config_t *config, const char *kind,
                             const char *title, const char *body, cJSON **result);
/* Non-blocking event producer. A bounded queue retries with a stable event id. */
bool monitor_client_publish(const char *kind, const char *title, const char *body);
cJSON *monitor_client_status(void);
