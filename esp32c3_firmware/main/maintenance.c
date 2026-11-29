#include "maintenance.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_state.h"
#include "boot_guard.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/constant_time.h"
#include "notification_service.h"
#include "monitor_client.h"
#include "modem_protocol.h"
#include "modem_service.h"
#include "esp_netif.h"
#include "esp_random.h"

#define CONSOLE_LINE_SIZE 4096
#define LOG_RING_COUNT 48
#define LOG_LINE_SIZE 192

static fw_config_t *s_config;
static StaticSemaphore_t s_request_mutex_storage;
static SemaphoreHandle_t s_request_mutex;
static TaskHandle_t s_usb_task;
static char s_admin_password[sizeof(((fw_config_t *)0)->web_admin_password)];
static vprintf_like_t s_original_vprintf;
static portMUX_TYPE s_log_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_log_ring[LOG_RING_COUNT][LOG_LINE_SIZE];
static unsigned s_log_next;
static unsigned s_log_count;

static int tee_log(const char *format, va_list args)
{
    char line[LOG_LINE_SIZE];
    va_list copy;
    va_copy(copy, args);
    vsnprintf(line, sizeof(line), format, copy);
    va_end(copy);

    portENTER_CRITICAL(&s_log_lock);
    snprintf(s_log_ring[s_log_next], LOG_LINE_SIZE, "%s", line);
    s_log_next = (s_log_next + 1) % LOG_RING_COUNT;
    if (s_log_count < LOG_RING_COUNT) ++s_log_count;
    portEXIT_CRITICAL(&s_log_lock);

    if (s_original_vprintf) return s_original_vprintf(format, args);
    return vprintf(format, args);
}

static void update_admin_password(void)
{
    memcpy(s_admin_password, s_config->web_admin_password, sizeof(s_admin_password));
}

void maintenance_init(fw_config_t *config)
{
    s_config = config;
    s_request_mutex = xSemaphoreCreateMutexStatic(&s_request_mutex_storage);
    notification_service_init();
    monitor_client_start();
    update_admin_password();
    s_original_vprintf = esp_log_set_vprintf(tee_log);
}

void maintenance_config_snapshot(fw_config_t *config)
{
    xSemaphoreTake(s_request_mutex, portMAX_DELAY);
    *config = *s_config;
    xSemaphoreGive(s_request_mutex);
}

esp_err_t maintenance_config_commit(const fw_config_t *expected, fw_config_t *updated)
{
    xSemaphoreTake(s_request_mutex, portMAX_DELAY);
    esp_err_t err = memcmp(s_config, expected, sizeof(*s_config)) == 0
        ? config_store_save(updated) : ESP_ERR_INVALID_STATE;
    if (err == ESP_OK) { *s_config = *updated; update_admin_password(); }
    xSemaphoreGive(s_request_mutex);
    return err;
}

static cJSON *monitor_enroll_response(const cJSON *request)
{
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(request, "code");
    const cJSON *monitor_url = cJSON_GetObjectItemCaseSensitive(request, "monitor_url");
    if (!cJSON_IsString(code) || !cJSON_IsString(monitor_url)) return NULL;
    fw_config_t *original = malloc(sizeof(*original));
    fw_config_t *paired = malloc(sizeof(*paired));
    cJSON *response = cJSON_CreateObject();
    if (!original || !paired || !response) { free(original); free(paired); cJSON_Delete(response); return NULL; }
    maintenance_config_snapshot(original);
    *paired = *original;
    bool recover_pending = paired->device_id[0] && paired->device_key[0] && !paired->monitor_enrolled;
    esp_err_t err = original->monitor_enrolled ? ESP_ERR_INVALID_STATE : ESP_OK;
    if (fw_config_set(paired, "monitor_url", monitor_url->valuestring) != ESP_OK ||
        !monitor_url->valuestring[0]) err = ESP_ERR_INVALID_ARG;
    if (err == ESP_OK && (!paired->device_id[0] || !paired->device_key[0])) {
        uint8_t random[48]; esp_fill_random(random, sizeof(random));
        for (unsigned i = 0; i < 16; ++i) snprintf(paired->device_id + i * 2, 3, "%02x", random[i]);
        for (unsigned i = 0; i < 32; ++i) snprintf(paired->device_key + i * 2, 3, "%02x", random[i+16]);
        memset(random, 0, sizeof(random));
    }
    if (err == ESP_OK && !original->monitor_enrolled &&
        memcmp(original, paired, sizeof(*original)) != 0) {
        err = maintenance_config_commit(original, paired);
        if (err == ESP_OK) *original = *paired;
    }
    if (err == ESP_OK && original->monitor_enrolled) err = ESP_ERR_INVALID_STATE;
    if (err == ESP_OK) err = monitor_client_enroll(original, code->valuestring, recover_pending, paired);
    if (err == ESP_OK) paired->monitor_enrolled = true;
    if (err == ESP_OK) fw_config_clear_legacy_notifications(paired);
    if (err == ESP_OK) err = maintenance_config_commit(original, paired);
    cJSON_AddBoolToObject(response, "ok", err == ESP_OK);
    if (err == ESP_OK) {
        cJSON *data = cJSON_AddObjectToObject(response, "data");
        cJSON_AddStringToObject(data, "device_id", paired->device_id);
        cJSON_AddBoolToObject(data, "legacy_credentials_cleared", true);
        cJSON_AddBoolToObject(data, "monitor_enrolled", true);
    } else cJSON_AddStringToObject(response, "error", err == ESP_ERR_NOT_SUPPORTED
        ? "Legacy server_url/server_token cannot be migrated automatically; existing settings retained"
        : "Registration or final NVS save was not confirmed. Before verification, legacy credentials are retained; after a storage failure, read device state through USB before retrying.");
    memset(original, 0, sizeof(*original)); memset(paired, 0, sizeof(*paired)); free(original); free(paired);
    return response;
}

static bool is_monitor_enroll_request(const cJSON *request)
{
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(request, "op");
    return cJSON_IsString(op) && strcmp(op->valuestring, "monitor.enroll") == 0;
}

esp_err_t maintenance_sms_command(const char *phone, const char *command, char *reply, size_t reply_size, bool *reboot)
{
    *reboot = false;
    xSemaphoreTake(s_request_mutex, portMAX_DELAY);
    if (!modem_phone_equal(phone, s_config->admin_phone)) {
        xSemaphoreGive(s_request_mutex); return ESP_ERR_NOT_ALLOWED;
    }
    esp_err_t err = ESP_OK;
    if (strcmp(command, "SMS:get ip") == 0) {
        esp_netif_ip_info_t info = {0};
        esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (!netif || esp_netif_get_ip_info(netif, &info) != ESP_OK || !info.ip.addr) {
            netif = esp_netif_get_handle_from_ifkey("PPP_DEF");
            if (netif) esp_netif_get_ip_info(netif, &info);
        }
        snprintf(reply, reply_size, "IP: " IPSTR "; setup AP: %s", IP2STR(&info.ip), g_app_runtime.ap_active ? "192.168.4.1" : "off");
    } else if (strcmp(command, "SMS:reset") == 0) {
        snprintf(reply, reply_size, "Device reboot requested."); *reboot = true;
    } else if (strcmp(command, "SMS:factory reset") == 0) {
        err = config_store_reset(s_config);
        if (err == ESP_OK) { update_admin_password(); g_app_runtime.config_valid = false; snprintf(reply, reply_size, "Factory reset complete. Configure via USB or setup AP."); *reboot = true; }
    } else err = ESP_ERR_NOT_SUPPORTED;
    xSemaphoreGive(s_request_mutex);
    return err;
}

static bool admin_password_matches(const char *supplied)
{
    if (!supplied || !s_admin_password[0]) return false;
    size_t expected_len = strlen(s_admin_password);
    return strlen(supplied) == expected_len &&
           mbedtls_ct_memcmp(supplied, s_admin_password, expected_len) == 0;
}

bool maintenance_admin_password_matches(const char *supplied)
{
    if (!s_request_mutex) return false;
    xSemaphoreTake(s_request_mutex, portMAX_DELAY);
    bool matches = admin_password_matches(supplied);
    xSemaphoreGive(s_request_mutex);
    return matches;
}

static cJSON *status_json(void)
{
    cJSON *status = cJSON_CreateObject();
    const esp_app_desc_t *app = esp_app_get_description();
    if (!status) return NULL;
    cJSON_AddStringToObject(status, "version", app ? app->version : "unknown");
    cJSON_AddBoolToObject(status, "config_valid", g_app_runtime.config_valid);
    cJSON_AddBoolToObject(status, "safe_mode", g_app_runtime.safe_mode);
    cJSON_AddBoolToObject(status, "wifi_connected", g_app_runtime.wifi_connected);
    cJSON_AddStringToObject(status, "wifi_active_ssid", g_app_runtime.wifi_active_ssid);
    cJSON_AddStringToObject(status, "wifi_active_network", g_app_runtime.wifi_active_network);
    cJSON_AddBoolToObject(status, "ap_active", g_app_runtime.ap_active);
    cJSON_AddStringToObject(status, "ap_ssid", g_app_runtime.ap_ssid);
    cJSON_AddBoolToObject(status, "web_available", g_app_runtime.web_available);
    cJSON_AddBoolToObject(status, "modem_available", modem_service_available());
    cJSON_AddBoolToObject(status, "cellular_connected", modem_service_data_connected());
    cJSON_AddStringToObject(status, "mode", s_config ? s_config->mode : "unknown");
    cJSON_AddStringToObject(status, "reason", g_app_runtime.reason ? g_app_runtime.reason : "");
    return status;
}

static cJSON *logs_json(void)
{
    cJSON *array = cJSON_CreateArray();
    if (!array) return NULL;
    char (*snapshot)[LOG_LINE_SIZE] = malloc(sizeof(s_log_ring));
    if (!snapshot) {
        cJSON_Delete(array);
        return NULL;
    }
    unsigned count;
    portENTER_CRITICAL(&s_log_lock);
    count = s_log_count;
    unsigned start = (s_log_next + LOG_RING_COUNT - count) % LOG_RING_COUNT;
    for (unsigned i = 0; i < count; ++i) {
        memcpy(snapshot[i], s_log_ring[(start + i) % LOG_RING_COUNT], LOG_LINE_SIZE);
    }
    portEXIT_CRITICAL(&s_log_lock);
    bool ok = true;
    for (unsigned i = 0; i < count; ++i) {
        cJSON *entry = cJSON_CreateString(snapshot[i]);
        if (!entry || !cJSON_AddItemToArray(array, entry)) {
            cJSON_Delete(entry);
            ok = false;
            break;
        }
    }
    memset(snapshot, 0, sizeof(s_log_ring));
    free(snapshot);
    if (!ok) {
        cJSON_Delete(array);
        return NULL;
    }
    return array;
}

static cJSON *make_response(const cJSON *request, bool ok, cJSON *data, const char *error)
{
    cJSON *response = cJSON_CreateObject();
    if (!response) {
        cJSON_Delete(data);
        return NULL;
    }
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(request, "id");
    cJSON_AddNumberToObject(response, "v", 1);
    if (id && (cJSON_IsString(id) || cJSON_IsNumber(id))) cJSON_AddItemToObject(response, "id", cJSON_Duplicate(id, true));
    cJSON_AddBoolToObject(response, "ok", ok);
    if (data) cJSON_AddItemToObject(response, "data", data);
    if (error) cJSON_AddStringToObject(response, "error", error);
    return response;
}

static cJSON *error_response(const cJSON *request, const char *message)
{
    return make_response(request, false, NULL, message);
}

static bool is_notify_test_request(const cJSON *request)
{
    const cJSON *op = cJSON_GetObjectItemCaseSensitive(request, "op");
    return cJSON_IsString(op) && op->valuestring && strcmp(op->valuestring, "notify.test") == 0;
}

static cJSON *notify_test_response(const cJSON *request)
{
    return error_response(request, "notification channels are managed and tested in the monitoring console");
}

static cJSON *handle_json(const cJSON *request)
{
    if (!cJSON_IsObject(request)) return error_response(request, "request must be a JSON object");
    const cJSON *op_item = cJSON_GetObjectItemCaseSensitive(request, "op");
    if (!cJSON_IsString(op_item) || !op_item->valuestring) return error_response(request, "missing op");
    const char *op = op_item->valuestring;

    if (strcmp(op, "wifi.scan") == 0) {
        cJSON *records = NULL;
        esp_err_t err = app_wifi_scan(&records);
        if (err != ESP_OK) return error_response(request, esp_err_to_name(err));
        return make_response(request, true, records, NULL);
    }
    if (strcmp(op, "monitor.status") == 0) return make_response(request, true, monitor_client_status(), NULL);
    if (strcmp(op, "status") == 0) return make_response(request, true, status_json(), NULL);
    if (strcmp(op, "notify.status") == 0) {
        const cJSON *job_id = cJSON_GetObjectItemCaseSensitive(request, "job_id");
        cJSON *data = NULL;
        if (!cJSON_IsString(job_id) || !job_id->valuestring || !job_id->valuestring[0]) {
            return error_response(request, "notification job_id is required");
        }
        esp_err_t err = notification_service_get_job(job_id->valuestring, &data);
        if (err != ESP_OK) {
            cJSON_Delete(data);
            return error_response(request, err == ESP_ERR_NOT_FOUND ?
                                  "notification test job not found" :
                                  "unable to query notification test; try again");
        }
        return make_response(request, true, data, NULL);
    }
    if (strcmp(op, "logs") == 0) {
        cJSON *data = logs_json();
        if (!data) return error_response(request, "unable to build log snapshot");
        return make_response(request, true, data, NULL);
    }
    if (strcmp(op, "config.get") == 0) return make_response(request, true, fw_config_to_json(s_config, false), NULL);
    if (strcmp(op, "config.export") == 0) return make_response(request, true, fw_config_to_json(s_config, true), NULL);

    if (strcmp(op, "config.set") == 0 || strcmp(op, "config.clear") == 0) {
        const cJSON *key = cJSON_GetObjectItemCaseSensitive(request, "key");
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(request, "value");
        if (!cJSON_IsString(key)) return error_response(request, "key must be a string");
        if (strcmp(op, "config.clear") == 0) value = NULL;
        if (value && !cJSON_IsString(value)) return error_response(request, "value must be a string");
        esp_err_t err = fw_config_set(s_config, key->valuestring, value ? value->valuestring : "");
        if (err != ESP_OK) return error_response(request, "unknown key or value is too long/invalid");
        cJSON *data = cJSON_CreateObject();
        cJSON_AddBoolToObject(data, "staged", true);
        return make_response(request, true, data, NULL);
    }

    if (strcmp(op, "config.save") == 0) {
        esp_err_t err = config_store_save(s_config);
        if (err != ESP_OK) return error_response(request, "configuration validation or NVS save failed");
        update_admin_password();
        g_app_runtime.config_valid = true;
        g_app_runtime.safe_mode = false;
        g_app_runtime.reason = "configuration saved; reboot to apply network changes";
        boot_guard_clear();
        cJSON *data = cJSON_CreateObject();
        cJSON_AddNumberToObject(data, "generation", s_config->generation);
        cJSON_AddBoolToObject(data, "reboot_required", true);
        return make_response(request, true, data, NULL);
    }

    if (strcmp(op, "config.import") == 0) {
        const cJSON *input = cJSON_GetObjectItemCaseSensitive(request, "config");
        fw_config_t next = *s_config;
        esp_err_t err = fw_config_from_json(&next, input);
        if (err == ESP_OK) err = config_store_save(&next);
        if (err != ESP_OK) return error_response(request, "import rejected; check fields and required credentials");
        *s_config = next;
        update_admin_password();
        g_app_runtime.config_valid = true;
        g_app_runtime.safe_mode = false;
        boot_guard_clear();
        cJSON *data = cJSON_CreateObject();
        cJSON_AddNumberToObject(data, "generation", s_config->generation);
        cJSON_AddBoolToObject(data, "reboot_required", true);
        return make_response(request, true, data, NULL);
    }

    if (strcmp(op, "config.reset") == 0) {
        const cJSON *confirm = cJSON_GetObjectItemCaseSensitive(request, "confirm");
        if (!cJSON_IsTrue(confirm)) return error_response(request, "set confirm=true to reset configuration");
        esp_err_t err = config_store_reset(s_config);
        if (err != ESP_OK) return error_response(request, "reset defaults are incomplete; provision credentials then save");
        update_admin_password();
        g_app_runtime.config_valid = true;
        boot_guard_clear();
        cJSON *data = cJSON_CreateObject();
        cJSON_AddBoolToObject(data, "reboot_required", true);
        return make_response(request, true, data, NULL);
    }

    if (strcmp(op, "recovery.clear") == 0) {
        boot_guard_clear();
        cJSON *data = cJSON_CreateObject();
        cJSON_AddBoolToObject(data, "rebooting", true);
        cJSON *response = make_response(request, true, data, NULL);
        app_request_reboot();
        return response;
    }

    if (strcmp(op, "reboot") == 0) {
        cJSON *data = cJSON_CreateObject();
        cJSON_AddBoolToObject(data, "rebooting", true);
        cJSON *response = make_response(request, true, data, NULL);
        app_request_reboot();
        return response;
    }

    if (strcmp(op, "ota.status") == 0) {
        const esp_partition_t *running = esp_ota_get_running_partition();
        esp_ota_img_states_t state;
        esp_err_t state_err = esp_ota_get_state_partition(running, &state);
        cJSON *data = cJSON_CreateObject();
        cJSON_AddStringToObject(data, "partition", running ? running->label : "unknown");
        cJSON_AddStringToObject(data, "state", state_err == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY ? "pending_verify" : "valid_or_unavailable");
        return make_response(request, true, data, NULL);
    }

    if (strcmp(op, "ota.rollback") == 0) {
        cJSON *response = make_response(request, true, cJSON_CreateString("rebooting to previous valid image"), NULL);
        esp_ota_mark_app_invalid_rollback_and_reboot();
        return response;
    }

    return error_response(request, "unsupported operation");
}

cJSON *maintenance_handle_json(const cJSON *request)
{
    if (!s_request_mutex) return error_response(request, "maintenance is unavailable");
    if (is_monitor_enroll_request(request)) return monitor_enroll_response(request);
    if (is_notify_test_request(request)) {
        return notify_test_response(request);
    }
    xSemaphoreTake(s_request_mutex, portMAX_DELAY);
    cJSON *response = handle_json(request);
    xSemaphoreGive(s_request_mutex);
    return response;
}

cJSON *maintenance_handle_web_json(const cJSON *request, const char *password,
                                   bool on_setup_ap, bool *permitted)
{
    *permitted = false;
    if (!s_request_mutex) return NULL;
    xSemaphoreTake(s_request_mutex, portMAX_DELAY);
    if (is_monitor_enroll_request(request)) {
        bool allowed = admin_password_matches(password);
        xSemaphoreGive(s_request_mutex);
        *permitted = allowed;
        return allowed ? monitor_enroll_response(request) : NULL;
    }
    if (is_notify_test_request(request)) {
        bool allowed = admin_password_matches(password);
        xSemaphoreGive(s_request_mutex);
        *permitted = allowed;
        return allowed ? notify_test_response(request) : NULL;
    }
    const cJSON *op_item = cJSON_GetObjectItemCaseSensitive(request, "op");
    const char *op = cJSON_IsString(op_item) ? op_item->valuestring : NULL;
    bool setup = on_setup_ap && op && !g_app_runtime.config_valid &&
                 g_app_runtime.safe_mode && g_app_runtime.ap_active &&
                 (strcmp(op, "config.get") == 0 || strcmp(op, "config.set") == 0 ||
                  strcmp(op, "config.clear") == 0 || strcmp(op, "config.save") == 0 ||
                  strcmp(op, "wifi.scan") == 0);
    *permitted = (op && strcmp(op, "status") == 0) || setup || admin_password_matches(password);
    cJSON *response = *permitted ? handle_json(request) : NULL;
    xSemaphoreGive(s_request_mutex);
    return response;
}

static void print_response(cJSON *response)
{
    char *text = cJSON_PrintUnformatted(response);
    if (text) {
        printf("@%s\r\n", text);
        free(text);
    }
    cJSON_Delete(response);
}

static void cli_help(void)
{
    printf("USB maintenance commands:\r\n"
           "  help                       Show this help\r\n"
           "  status                     Show runtime state\r\n"
           "  logs                       Show recent log ring\r\n"
           "  wifi scan                  Scan nearby Wi-Fi networks\r\n"
           "  config show                Show config with secrets masked\r\n"
           "  config set KEY VALUE       Stage a value (use quotes only for JSON API)\r\n"
           "  config save                Validate and save staged config\r\n"
           "  config reset confirm       Restore defaults\r\n"
           "  ota status | ota rollback  Inspect or roll back firmware\r\n"
           "  recovery clear             Clear boot guard and reboot\r\n"
           "  reboot                     Restart device\r\n"
           "JSONL requests are also accepted; responses begin with @.\r\n");
}

static void cli_command(char *line)
{
    while (*line == ' ' || *line == '\t') ++line;
    size_t len = strlen(line);
    while (len && (line[len - 1] == '\r' || line[len - 1] == '\n' || line[len - 1] == ' ')) line[--len] = '\0';
    if (!len) return;
    if (line[0] == '{') {
        cJSON *request = cJSON_ParseWithOpts(line, NULL, true);
        if (!request) {
            printf("@{\"v\":1,\"ok\":false,\"error\":\"invalid JSON\"}\r\n");
            return;
        }
        print_response(maintenance_handle_json(request));
        cJSON_Delete(request);
        return;
    }
    if (strcmp(line, "help") == 0) { cli_help(); return; }
    if (strcmp(line, "status") == 0) {
        cJSON *request = cJSON_Parse("{\"id\":\"cli\",\"op\":\"status\"}");
        print_response(maintenance_handle_json(request));
        cJSON_Delete(request);
        return;
    }
    if (strcmp(line, "logs") == 0) {
        cJSON *request = cJSON_Parse("{\"id\":\"cli\",\"op\":\"logs\"}");
        print_response(maintenance_handle_json(request));
        cJSON_Delete(request);
        return;
    }
    if (strcmp(line, "wifi scan") == 0) {
        cJSON *request = cJSON_Parse("{\"id\":\"cli\",\"op\":\"wifi.scan\"}");
        print_response(maintenance_handle_json(request));
        cJSON_Delete(request);
        return;
    }
    if (strcmp(line, "config show") == 0) {
        cJSON *request = cJSON_Parse("{\"id\":\"cli\",\"op\":\"config.get\"}");
        print_response(maintenance_handle_json(request));
        cJSON_Delete(request);
        return;
    }
    if (strncmp(line, "config set ", 11) == 0) {
        char *key = line + 11;
        char *value = strchr(key, ' ');
        if (!value) { printf("usage: config set KEY VALUE\r\n"); return; }
        *value++ = '\0';
        cJSON *request = cJSON_CreateObject();
        cJSON_AddStringToObject(request, "id", "cli");
        cJSON_AddStringToObject(request, "op", "config.set");
        cJSON_AddStringToObject(request, "key", key);
        cJSON_AddStringToObject(request, "value", value);
        print_response(maintenance_handle_json(request));
        cJSON_Delete(request);
        return;
    }
    if (strcmp(line, "config save") == 0) {
        cJSON *request = cJSON_Parse("{\"id\":\"cli\",\"op\":\"config.save\"}");
        print_response(maintenance_handle_json(request));
        cJSON_Delete(request);
        return;
    }
    if (strcmp(line, "config reset confirm") == 0) {
        cJSON *request = cJSON_Parse("{\"id\":\"cli\",\"op\":\"config.reset\",\"confirm\":true}");
        print_response(maintenance_handle_json(request));
        cJSON_Delete(request);
        return;
    }
    if (strcmp(line, "ota status") == 0 || strcmp(line, "ota rollback") == 0) {
        const char *op = strcmp(line, "ota status") == 0 ? "ota.status" : "ota.rollback";
        cJSON *request = cJSON_CreateObject();
        cJSON_AddStringToObject(request, "op", op);
        print_response(maintenance_handle_json(request));
        cJSON_Delete(request);
        return;
    }
    if (strcmp(line, "recovery clear") == 0 || strcmp(line, "reboot") == 0) {
        const char *op = strcmp(line, "reboot") == 0 ? "reboot" : "recovery.clear";
        cJSON *request = cJSON_CreateObject();
        cJSON_AddStringToObject(request, "op", op);
        print_response(maintenance_handle_json(request));
        cJSON_Delete(request);
        return;
    }
    printf("unknown command; type help\r\n");
}

static void maintenance_task(void *arg)
{
    (void)arg;
    static char line[CONSOLE_LINE_SIZE];
    uint8_t chunk[64];
    size_t used = 0;
    bool discarded = false;
    printf("\r\nWIFI Forwarder maintenance console ready. Type help.\r\n");
    while (true) {
        int count = usb_serial_jtag_read_bytes(chunk, sizeof(chunk), portMAX_DELAY);
        for (int i = 0; i < count; ++i) {
            unsigned char value = chunk[i];
            if (value == '\r' || value == '\n') {
                if (discarded) {
                    print_response(error_response(NULL, "invalid or oversized input line"));
                } else if (used) {
                    line[used] = '\0';
                    cli_command(line);
                }
                memset(line, 0, used);
                used = 0;
                discarded = false;
            } else if (!discarded) {
                if (value == '\b' || value == 127) {
                    if (used) line[--used] = '\0';
                } else if (value == '\0' || used == sizeof(line) - 1) {
                    discarded = true;
                } else {
                    line[used++] = (char)value;
                }
            }
        }
    }
}

esp_err_t maintenance_usb_start(void)
{
    if (!s_request_mutex) return ESP_ERR_INVALID_STATE;
    if (s_usb_task) return ESP_OK;
    bool install = !usb_serial_jtag_is_driver_installed();
    if (install) {
        usb_serial_jtag_driver_config_t usb_config = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        usb_config.rx_buffer_size = CONSOLE_LINE_SIZE;
        usb_config.tx_buffer_size = 2048;
        esp_err_t err = usb_serial_jtag_driver_install(&usb_config);
        if (err != ESP_OK) return err;
    }
    usb_serial_jtag_vfs_use_driver();
    if (xTaskCreate(maintenance_task, "usb_maintenance", 12288, NULL, 4, &s_usb_task) != pdPASS) {
        if (install) {
            usb_serial_jtag_vfs_use_nonblocking();
            usb_serial_jtag_driver_uninstall();
        }
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
