#include "fw_config.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "config_store";
static int s_active_slot = -1;

/* Frozen schema-1 NVS layout. Do not add fields to this type. */
typedef struct {
    uint32_t magic;
    uint32_t schema;
    uint32_t generation;
    char mode[12];
    char wifi_ssid[33];
    char wifi_password[65];
    char wifi2_ssid[33];
    char wifi2_password[65];
    char ap_password[65];
    char web_admin_password[65];
    char admin_phone[24];
    char own_phone[24];
    char note[96];
    uint32_t heartbeat_sec;
    uint32_t keepalive_sec;
    char smtp_host[128];
    char smtp_port[8];
    char smtp_user[96];
    char smtp_password[96];
    char smtp_to[128];
    char pushplus_token[128];
    char gotify_url[192];
    char gotify_token[128];
    char telegram_bot_token[128];
    char telegram_chat_id[64];
    char server_url[192];
    char server_token[128];
    uint32_t crc32;
} fw_config_v1_t;

/* Frozen schema-2 prefix; offsets are compile-time checked against the old layout. */
typedef struct {
    unsigned char prefix[offsetof(fw_config_t, monitor_url)];
    uint32_t crc32;
} fw_config_v2_t;
_Static_assert(offsetof(fw_config_v2_t, crc32) == offsetof(fw_config_t, monitor_url), "schema-2 layout mismatch");

/* Frozen schema-3 layout. The enrollment flag is appended after this layout. */
typedef struct {
    uint32_t magic;
    uint32_t schema;
    uint32_t generation;
    char mode[12];
    char wifi_ssid[33];
    char wifi_password[65];
    char wifi2_ssid[33];
    char wifi2_password[65];
    char ap_password[65];
    char web_admin_password[65];
    char admin_phone[24];
    char own_phone[24];
    char note[96];
    uint32_t heartbeat_sec;
    uint32_t keepalive_sec;
    char smtp_host[128];
    char smtp_port[8];
    char smtp_user[96];
    char smtp_password[96];
    char smtp_to[128];
    char pushplus_token[128];
    char gotify_url[192];
    char gotify_token[128];
    char telegram_bot_token[128];
    char telegram_chat_id[64];
    char server_url[192];
    char server_token[128];
    char feishu_webhook_url[192];
    char feishu_sign_secret[96];
    char dingtalk_webhook_url[192];
    char dingtalk_sign_secret[96];
    char wecom_webhook_url[192];
    char bark_url[128];
    char bark_device_key[64];
    char serverchan_url[256];
    char custom_webhook_url[192];
    char custom_webhook_token[64];
    _Alignas(uint32_t) char monitor_url[192];
    char device_id[48];
    char device_key[96];
    char keepalive_url[192];
    char cellular_apn[64];
    uint32_t crc32;
} fw_config_v3_t;
_Static_assert(offsetof(fw_config_v3_t, crc32) == offsetof(fw_config_t, monitor_enrolled), "schema-3 layout mismatch");

static uint32_t crc32_bytes(const void *data, size_t length)
{
    const uint8_t *bytes = data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < length; ++i) {
        crc ^= bytes[i];
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1u));
        }
    }
    return ~crc;
}

static uint32_t config_crc(const fw_config_t *config)
{
    return crc32_bytes(config, offsetof(fw_config_t, crc32));
}

static uint32_t config_v1_crc(const fw_config_v1_t *config)
{
    return crc32_bytes(config, offsetof(fw_config_v1_t, crc32));
}

static void migrate_v3_config(const fw_config_v3_t *old, fw_config_t *config)
{
    fw_config_defaults(config);
    memcpy(config, old, offsetof(fw_config_v3_t, crc32));
    config->schema = FW_CONFIG_SCHEMA;
    config->monitor_enrolled = old->device_id[0] != '\0' && old->device_key[0] != '\0';
}

static void migrate_v1_config(const fw_config_v1_t *old, fw_config_t *config)
{
    fw_config_defaults(config);
    config->generation = old->generation;
    memcpy(config->mode, old->mode, sizeof(config->mode));
    memcpy(config->wifi_ssid, old->wifi_ssid, sizeof(config->wifi_ssid));
    memcpy(config->wifi_password, old->wifi_password, sizeof(config->wifi_password));
    memcpy(config->wifi2_ssid, old->wifi2_ssid, sizeof(config->wifi2_ssid));
    memcpy(config->wifi2_password, old->wifi2_password, sizeof(config->wifi2_password));
    memcpy(config->ap_password, old->ap_password, sizeof(config->ap_password));
    memcpy(config->web_admin_password, old->web_admin_password, sizeof(config->web_admin_password));
    memcpy(config->admin_phone, old->admin_phone, sizeof(config->admin_phone));
    memcpy(config->own_phone, old->own_phone, sizeof(config->own_phone));
    memcpy(config->note, old->note, sizeof(config->note));
    config->heartbeat_sec = old->heartbeat_sec;
    config->keepalive_sec = old->keepalive_sec;
    memcpy(config->smtp_host, old->smtp_host, sizeof(config->smtp_host));
    memcpy(config->smtp_port, old->smtp_port, sizeof(config->smtp_port));
    memcpy(config->smtp_user, old->smtp_user, sizeof(config->smtp_user));
    memcpy(config->smtp_password, old->smtp_password, sizeof(config->smtp_password));
    memcpy(config->smtp_to, old->smtp_to, sizeof(config->smtp_to));
    memcpy(config->pushplus_token, old->pushplus_token, sizeof(config->pushplus_token));
    memcpy(config->gotify_url, old->gotify_url, sizeof(config->gotify_url));
    memcpy(config->gotify_token, old->gotify_token, sizeof(config->gotify_token));
    memcpy(config->telegram_bot_token, old->telegram_bot_token, sizeof(config->telegram_bot_token));
    memcpy(config->telegram_chat_id, old->telegram_chat_id, sizeof(config->telegram_chat_id));
    memcpy(config->server_url, old->server_url, sizeof(config->server_url));
    memcpy(config->server_token, old->server_token, sizeof(config->server_token));
}

static bool read_slot(int slot, fw_config_t *config)
{
    const char *name = slot == 0 ? "fw_cfg_a" : "fw_cfg_b";
    nvs_handle_t handle;
    if (nvs_open(name, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    size_t size = 0;
    esp_err_t err = nvs_get_blob(handle, "payload", NULL, &size);
    if (err != ESP_OK) {
        nvs_close(handle);
        return false;
    }

    if (size == sizeof(*config)) {
        size_t current_size = sizeof(*config);
        err = nvs_get_blob(handle, "payload", config, &current_size);
        nvs_close(handle);
        return err == ESP_OK && current_size == sizeof(*config) &&
            config->magic == FW_CONFIG_MAGIC && config->schema == FW_CONFIG_SCHEMA &&
            config->crc32 == config_crc(config);
    }

    if (size == sizeof(fw_config_v3_t)) {
        fw_config_v3_t *old = malloc(sizeof(*old));
        if (!old) { nvs_close(handle); return false; }
        size_t old_size = sizeof(*old);
        err = nvs_get_blob(handle, "payload", old, &old_size);
        nvs_close(handle);
        bool valid = err == ESP_OK && old_size == sizeof(*old) &&
            old->magic == FW_CONFIG_MAGIC && old->schema == 3 &&
            old->crc32 == crc32_bytes(old, offsetof(fw_config_v3_t, crc32));
        if (valid) migrate_v3_config(old, config);
        memset(old, 0, sizeof(*old)); free(old);
        return valid;
    }

    if (size == sizeof(fw_config_v2_t)) {
        fw_config_v2_t *old = calloc(1, sizeof(*old));
        if (!old) { nvs_close(handle); return false; }
        size_t old_size = sizeof(*old);
        err = nvs_get_blob(handle, "payload", old, &old_size);
        nvs_close(handle);
        uint32_t header[3];
        memcpy(header, old->prefix, sizeof(header));
        bool valid = err == ESP_OK && old_size == sizeof(*old) &&
            header[0] == FW_CONFIG_MAGIC && header[1] == 2 &&
            old->crc32 == crc32_bytes(old->prefix, sizeof(old->prefix));
        if (valid) {
            fw_config_defaults(config);
            memcpy(config, old->prefix, sizeof(old->prefix));
            config->schema = FW_CONFIG_SCHEMA;
        }
        memset(old, 0, sizeof(*old)); free(old);
        return valid;
    }

    if (size == sizeof(fw_config_v1_t)) {
        fw_config_v1_t *old = malloc(sizeof(*old));
        if (!old) {
            nvs_close(handle);
            return false;
        }
        size_t old_size = sizeof(*old);
        err = nvs_get_blob(handle, "payload", old, &old_size);
        nvs_close(handle);
        bool valid = err == ESP_OK && old_size == sizeof(*old) &&
            old->magic == FW_CONFIG_MAGIC && old->schema == 1 &&
            old->crc32 == config_v1_crc(old);
        if (valid) migrate_v1_config(old, config);
        memset(old, 0, sizeof(*old));
        free(old);
        return valid;
    }

    nvs_close(handle);
    return false;
}

esp_err_t config_store_load(fw_config_t *config)
{
    if (!config) return ESP_ERR_INVALID_ARG;

    fw_config_t *candidate = malloc(sizeof(*candidate));
    if (!candidate) {
        s_active_slot = -1;
        fw_config_defaults(config);
        return ESP_ERR_NO_MEM;
    }
    memset(candidate, 0, sizeof(*candidate));

    bool valid_a = read_slot(0, config);
    bool valid_b = read_slot(1, candidate);
    esp_err_t result = ESP_OK;
    if (!valid_a && !valid_b) {
        s_active_slot = -1;
        fw_config_defaults(config);
        result = ESP_ERR_NOT_FOUND;
    } else if (valid_a && (!valid_b || (int32_t)(config->generation - candidate->generation) > 0)) {
        s_active_slot = 0;
    } else {
        *config = *candidate;
        s_active_slot = 1;
    }
    if (result == ESP_OK) {
        ESP_LOGI(TAG, "Loaded configuration generation %lu",
                 (unsigned long)config->generation);
    }
    memset(candidate, 0, sizeof(*candidate));
    free(candidate);
    return result;
}

static esp_err_t write_config(fw_config_t *config)
{

    fw_config_t next = *config;
    next.magic = FW_CONFIG_MAGIC;
    next.schema = FW_CONFIG_SCHEMA;
    next.generation = config->generation + 1;
    next.crc32 = config_crc(&next);
    int target = s_active_slot == 0 ? 1 : 0;
    const char *name = target == 0 ? "fw_cfg_a" : "fw_cfg_b";
    nvs_handle_t handle;
    esp_err_t err = nvs_open(name, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(handle, "payload", &next, sizeof(next));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) return err;

    fw_config_t verify = {0};
    if (!read_slot(target, &verify)) return ESP_ERR_INVALID_CRC;
    *config = verify;
    s_active_slot = target;
    ESP_LOGI(TAG, "Saved configuration generation %lu",
             (unsigned long)config->generation);
    return ESP_OK;
}

esp_err_t config_store_save(fw_config_t *config)
{
    char reason[96];
    if (!fw_config_validate(config, reason, sizeof(reason))) {
        ESP_LOGW(TAG, "Rejected invalid configuration: %s", reason);
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = write_config(config);
    /* Do not leave restorable legacy credentials in the inactive configuration bank. */
    if (err == ESP_OK && config->monitor_enrolled && !fw_config_has_legacy_notifications(config))
        err = write_config(config);
    return err;
}

esp_err_t config_store_reset(fw_config_t *config)
{
    if (!config) return ESP_ERR_INVALID_ARG;

    fw_config_t defaults;
    fw_config_defaults(&defaults);
    defaults.generation = config->generation;

    esp_err_t err = write_config(&defaults);
    if (err == ESP_OK) err = write_config(&defaults);
    if (err == ESP_OK) *config = defaults;
    return err;
}
