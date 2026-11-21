#pragma once

#include "cJSON.h"
#include "esp_err.h"
#include "fw_config.h"

/* Send a notification through every configured HTTP notification provider.
 * The result object contains provider names, status codes, and errors only;
 * secret values are never included. */
esp_err_t notification_service_send(const fw_config_t *config,
                                    const char *title,
                                    const char *body,
                                    cJSON **result);
