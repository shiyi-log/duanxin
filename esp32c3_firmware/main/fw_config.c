#include "fw_config.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

static void set_reason(char *reason, size_t size, const char *message)
{
    if (reason && size) snprintf(reason, size, "%s", message);
}

void fw_config_defaults(fw_config_t *config)
{
    memset(config, 0, sizeof(*config));
    config->magic = FW_CONFIG_MAGIC;
    config->schema = FW_CONFIG_SCHEMA;
    snprintf(config->mode, sizeof(config->mode), "wifi");
    snprintf(config->ap_password, sizeof(config->ap_password), "%s", CONFIG_FW_AP_PASSWORD);
    snprintf(config->web_admin_password, sizeof(config->web_admin_password), "%s",
             CONFIG_FW_WEB_ADMIN_PASSWORD);
    config->heartbeat_sec = 3600;
    config->keepalive_sec = 86400;
    snprintf(config->smtp_port, sizeof(config->smtp_port), "465");
}

bool fw_config_validate(const fw_config_t *config, char *reason, size_t reason_size)
{
    if (strcmp(config->mode, "wifi") != 0 && strcmp(config->mode, "cellular") != 0 && strcmp(config->mode, "mix") != 0) {
        set_reason(reason, reason_size, "mode must be wifi, cellular or mix");
        return false;
    }
    if ((config->monitor_url[0] && (strncmp(config->monitor_url, "https://", 8) != 0 ||
         strchr(config->monitor_url, '\r') || strchr(config->monitor_url, '\n') ||
         strchr(config->monitor_url + 8, '@') || strchr(config->monitor_url + 8, '?') ||
         strchr(config->monitor_url + 8, '#') || !config->monitor_url[8])) ||
        (config->keepalive_url[0] && (strncmp(config->keepalive_url, "https://", 8) != 0 ||
         strchr(config->keepalive_url, '\r') || strchr(config->keepalive_url, '\n') ||
         strchr(config->keepalive_url + 8, '@')))) {
        set_reason(reason, reason_size, "monitor/keepalive URLs must use HTTPS without credentials");
        return false;
    }
    for (const char *p = config->cellular_apn; *p; ++p) {
        if (!( (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
               (*p >= '0' && *p <= '9') || *p == '.' || *p == '-' || *p == '_')) {
            set_reason(reason, reason_size, "invalid cellular APN"); return false;
        }
    }
    size_t ap_password_len = strnlen(config->ap_password, sizeof(config->ap_password));
    size_t wifi_ssid_len = strnlen(config->wifi_ssid, sizeof(config->wifi_ssid));
    size_t wifi_password_len = strnlen(config->wifi_password, sizeof(config->wifi_password));
    if (ap_password_len < 8 || ap_password_len > 63 ||
        ap_password_len == sizeof(config->ap_password)) {
        set_reason(reason, reason_size, "set an AP password from 8 to 63 characters");
        return false;
    }
    if (wifi_ssid_len == sizeof(config->wifi_ssid) || wifi_ssid_len > 32 ||
        wifi_password_len == sizeof(config->wifi_password) || wifi_password_len > 63) {
        set_reason(reason, reason_size, "Wi-Fi SSID/password exceeds supported length");
        return false;
    }
    if (strlen(config->web_admin_password) < 8) {
        set_reason(reason, reason_size, "set a web administrator password with at least 8 characters");
        return false;
    }
    if (config->heartbeat_sec < 60 || config->heartbeat_sec > 604800 ||
        config->keepalive_sec < 300 || config->keepalive_sec > 2592000) {
        set_reason(reason, reason_size, "heartbeat/keepalive interval is outside supported bounds");
        return false;
    }
    set_reason(reason, reason_size, "");
    return true;
}

typedef struct {
    const char *key;
    char *value;
    size_t capacity;
    bool secret;
} string_field_t;

static size_t string_fields(fw_config_t *config, string_field_t *fields)
{
    const string_field_t source[] = {
        {"monitor_url", config->monitor_url, sizeof(config->monitor_url), false},
        {"device_id", config->device_id, sizeof(config->device_id), false},
        {"device_key", config->device_key, sizeof(config->device_key), true},
        {"keepalive_url", config->keepalive_url, sizeof(config->keepalive_url), false},
        {"cellular_apn", config->cellular_apn, sizeof(config->cellular_apn), false},
        {"mode", config->mode, sizeof(config->mode), false},
        {"wifi_ssid", config->wifi_ssid, sizeof(config->wifi_ssid), false},
        {"wifi_password", config->wifi_password, sizeof(config->wifi_password), true},
        {"wifi2_ssid", config->wifi2_ssid, sizeof(config->wifi2_ssid), false},
        {"wifi2_password", config->wifi2_password, sizeof(config->wifi2_password), true},
        {"ap_password", config->ap_password, sizeof(config->ap_password), true},
        {"web_admin_password", config->web_admin_password, sizeof(config->web_admin_password), true},
        {"admin_phone", config->admin_phone, sizeof(config->admin_phone), false},
        {"own_phone", config->own_phone, sizeof(config->own_phone), false},
        {"note", config->note, sizeof(config->note), false},
        {"smtp_host", config->smtp_host, sizeof(config->smtp_host), false},
        {"smtp_port", config->smtp_port, sizeof(config->smtp_port), false},
        {"smtp_user", config->smtp_user, sizeof(config->smtp_user), false},
        {"smtp_password", config->smtp_password, sizeof(config->smtp_password), true},
        {"smtp_to", config->smtp_to, sizeof(config->smtp_to), false},
        {"pushplus_token", config->pushplus_token, sizeof(config->pushplus_token), true},
        {"gotify_url", config->gotify_url, sizeof(config->gotify_url), false},
        {"gotify_token", config->gotify_token, sizeof(config->gotify_token), true},
        {"telegram_bot_token", config->telegram_bot_token, sizeof(config->telegram_bot_token), true},
        {"telegram_chat_id", config->telegram_chat_id, sizeof(config->telegram_chat_id), false},
        {"server_url", config->server_url, sizeof(config->server_url), false},
        {"server_token", config->server_token, sizeof(config->server_token), true},
        {"feishu_webhook_url", config->feishu_webhook_url, sizeof(config->feishu_webhook_url), true},
        {"feishu_sign_secret", config->feishu_sign_secret, sizeof(config->feishu_sign_secret), true},
        {"dingtalk_webhook_url", config->dingtalk_webhook_url, sizeof(config->dingtalk_webhook_url), true},
        {"dingtalk_sign_secret", config->dingtalk_sign_secret, sizeof(config->dingtalk_sign_secret), true},
        {"wecom_webhook_url", config->wecom_webhook_url, sizeof(config->wecom_webhook_url), true},
        {"bark_url", config->bark_url, sizeof(config->bark_url), false},
        {"bark_device_key", config->bark_device_key, sizeof(config->bark_device_key), true},
        {"serverchan_url", config->serverchan_url, sizeof(config->serverchan_url), true},
        {"custom_webhook_url", config->custom_webhook_url, sizeof(config->custom_webhook_url), true},
        {"custom_webhook_token", config->custom_webhook_token, sizeof(config->custom_webhook_token), true},
    };
    memcpy(fields, source, sizeof(source));
    return sizeof(source) / sizeof(source[0]);
}

esp_err_t fw_config_set(fw_config_t *config, const char *key, const char *value)
{
    if (!key || !value) return ESP_ERR_INVALID_ARG;
    if (strcmp(key, "heartbeat_sec") == 0 || strcmp(key, "keepalive_sec") == 0) {
        if (!value[0]) return ESP_ERR_INVALID_ARG;
        for (const char *digit = value; *digit; ++digit) {
            if (*digit < '0' || *digit > '9') return ESP_ERR_INVALID_ARG;
        }
        char *end = NULL;
        errno = 0;
        unsigned long number = strtoul(value, &end, 10);
        if (errno == ERANGE || !end || end == value || *end || number > UINT32_MAX) {
            return ESP_ERR_INVALID_ARG;
        }
        if (key[0] == 'h') config->heartbeat_sec = (uint32_t)number;
        else config->keepalive_sec = (uint32_t)number;
        return ESP_OK;
    }
    string_field_t fields[40];
    size_t count = string_fields(config, fields);
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(key, fields[i].key) != 0) continue;
        size_t length = strlen(value);
        if (length >= fields[i].capacity) return ESP_ERR_INVALID_SIZE;
        memcpy(fields[i].value, value, length + 1);
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

cJSON *fw_config_to_json(const fw_config_t *config, bool include_secrets)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    fw_config_t copy = *config;
    string_field_t fields[40];
    size_t count = string_fields(&copy, fields);
    for (size_t i = 0; i < count; ++i) {
        if (fields[i].secret && !include_secrets) {
            cJSON_AddNullToObject(root, fields[i].key);
            char flag[48];
            snprintf(flag, sizeof(flag), "%s_configured", fields[i].key);
            cJSON_AddBoolToObject(root, flag, fields[i].value[0] != '\0');
        } else {
            cJSON_AddStringToObject(root, fields[i].key, fields[i].value);
        }
    }
    cJSON_AddNumberToObject(root, "heartbeat_sec", config->heartbeat_sec);
    cJSON_AddNumberToObject(root, "keepalive_sec", config->keepalive_sec);
    cJSON_AddNumberToObject(root, "generation", config->generation);
    cJSON_AddBoolToObject(root, "monitor_enrolled", config->monitor_enrolled);
    return root;
}

esp_err_t fw_config_from_json(fw_config_t *config, const cJSON *root)
{
    if (!cJSON_IsObject(root)) return ESP_ERR_INVALID_ARG;
    fw_config_t next = *config;
    string_field_t fields[40];
    size_t count = string_fields(&next, fields);
    for (size_t i = 0; i < count; ++i) {
        const cJSON *item = cJSON_GetObjectItemCaseSensitive(root, fields[i].key);
        if (!item || cJSON_IsNull(item)) continue;
        if (!cJSON_IsString(item) || fw_config_set(&next, fields[i].key, item->valuestring) != ESP_OK) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    const cJSON *heartbeat = cJSON_GetObjectItemCaseSensitive(root, "heartbeat_sec");
    const cJSON *keepalive = cJSON_GetObjectItemCaseSensitive(root, "keepalive_sec");
    if (heartbeat) {
        if (!cJSON_IsNumber(heartbeat) || !isfinite(heartbeat->valuedouble) || heartbeat->valuedouble < 0 || heartbeat->valuedouble > UINT32_MAX || floor(heartbeat->valuedouble) != heartbeat->valuedouble) return ESP_ERR_INVALID_ARG;
        next.heartbeat_sec = (uint32_t)heartbeat->valuedouble;
    }
    if (keepalive) {
        if (!cJSON_IsNumber(keepalive) || !isfinite(keepalive->valuedouble) || keepalive->valuedouble < 0 || keepalive->valuedouble > UINT32_MAX || floor(keepalive->valuedouble) != keepalive->valuedouble) return ESP_ERR_INVALID_ARG;
        next.keepalive_sec = (uint32_t)keepalive->valuedouble;
    }
    const cJSON *monitor_enrolled = cJSON_GetObjectItemCaseSensitive(root, "monitor_enrolled");
    if (monitor_enrolled) {
        if (!cJSON_IsBool(monitor_enrolled)) return ESP_ERR_INVALID_ARG;
        next.monitor_enrolled = cJSON_IsTrue(monitor_enrolled);
    }
    char reason[96];
    if (!fw_config_validate(&next, reason, sizeof(reason))) return ESP_ERR_INVALID_ARG;
    *config = next;
    return ESP_OK;
}

bool fw_config_has_legacy_notifications(const fw_config_t *config)
{
    return config && (config->smtp_host[0] || config->smtp_user[0] ||
           config->smtp_password[0] || config->smtp_to[0] || config->pushplus_token[0] ||
           config->gotify_url[0] || config->gotify_token[0] || config->telegram_bot_token[0] ||
           config->telegram_chat_id[0] || config->server_url[0] || config->server_token[0] ||
           config->feishu_webhook_url[0] || config->feishu_sign_secret[0] ||
           config->dingtalk_webhook_url[0] || config->dingtalk_sign_secret[0] ||
           config->wecom_webhook_url[0] || config->bark_url[0] || config->bark_device_key[0] ||
           config->serverchan_url[0] || config->custom_webhook_url[0] ||
           config->custom_webhook_token[0]);
}

void fw_config_clear_legacy_notifications(fw_config_t *config)
{
    if (!config) return;
    memset(config->smtp_host, 0, sizeof(config->smtp_host));
    snprintf(config->smtp_port, sizeof(config->smtp_port), "465");
    memset(config->smtp_user, 0, sizeof(config->smtp_user));
    memset(config->smtp_password, 0, sizeof(config->smtp_password));
    memset(config->smtp_to, 0, sizeof(config->smtp_to));
    memset(config->pushplus_token, 0, sizeof(config->pushplus_token));
    memset(config->gotify_url, 0, sizeof(config->gotify_url));
    memset(config->gotify_token, 0, sizeof(config->gotify_token));
    memset(config->telegram_bot_token, 0, sizeof(config->telegram_bot_token));
    memset(config->telegram_chat_id, 0, sizeof(config->telegram_chat_id));
    memset(config->server_url, 0, sizeof(config->server_url));
    memset(config->server_token, 0, sizeof(config->server_token));
    memset(config->feishu_webhook_url, 0, sizeof(config->feishu_webhook_url));
    memset(config->feishu_sign_secret, 0, sizeof(config->feishu_sign_secret));
    memset(config->dingtalk_webhook_url, 0, sizeof(config->dingtalk_webhook_url));
    memset(config->dingtalk_sign_secret, 0, sizeof(config->dingtalk_sign_secret));
    memset(config->wecom_webhook_url, 0, sizeof(config->wecom_webhook_url));
    memset(config->bark_url, 0, sizeof(config->bark_url));
    memset(config->bark_device_key, 0, sizeof(config->bark_device_key));
    memset(config->serverchan_url, 0, sizeof(config->serverchan_url));
    memset(config->custom_webhook_url, 0, sizeof(config->custom_webhook_url));
    memset(config->custom_webhook_token, 0, sizeof(config->custom_webhook_token));
}
