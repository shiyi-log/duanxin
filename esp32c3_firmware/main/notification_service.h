#pragma once

#include "cJSON.h"
#include "esp_err.h"
#include "fw_config.h"

#define NOTIFICATION_JOB_ID_SIZE 16

void notification_service_init(void);
esp_err_t notification_service_start(const fw_config_t *config,
                                     const char *title,
                                     const char *body,
                                     char *job_id,
                                     size_t job_id_size);
esp_err_t notification_service_get_job(const char *job_id, cJSON **status);

/* Send a notification through every configured HTTP notification provider.
 * The result object contains provider names, status codes, and errors only;
 * secret values are never included. */
esp_err_t notification_service_send(const fw_config_t *config,
                                    const char *title,
                                    const char *body,
                                    cJSON **result);
