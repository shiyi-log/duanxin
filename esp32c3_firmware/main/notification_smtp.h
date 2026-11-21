#pragma once

#include "esp_err.h"
#include "fw_config.h"

/* Sends one UTF-8 email using SMTP over implicit TLS on port 465.
 * smtp_code receives the last SMTP reply code when one was received. */
esp_err_t notification_smtp_send(const fw_config_t *config,
                                 const char *title,
                                 const char *body,
                                 int *smtp_code);
