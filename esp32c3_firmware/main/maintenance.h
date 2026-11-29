#pragma once

#include "cJSON.h"
#include "esp_err.h"
#include "fw_config.h"

void maintenance_init(fw_config_t *config);
// USB is a physical maintenance transport and does not use web credentials.
esp_err_t maintenance_usb_start(void);
bool maintenance_admin_password_matches(const char *supplied);
// A NULL return with permitted=false means the web request was not authorized.
cJSON *maintenance_handle_web_json(const cJSON *request, const char *password,
                                   bool on_setup_ap, bool *permitted);
cJSON *maintenance_handle_json(const cJSON *request);

void maintenance_config_snapshot(fw_config_t *config);
esp_err_t maintenance_config_commit(const fw_config_t *expected, fw_config_t *updated);
/* Authenticated internally by exact normalized administrator number. */
esp_err_t maintenance_sms_command(const char *phone, const char *command, char *reply, size_t reply_size, bool *reboot);
