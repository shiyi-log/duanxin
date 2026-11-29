#include "monitor_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "app_state.h"
#include "maintenance.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define EVENT_QUEUE_SIZE 12
#define RESPONSE_SIZE 2048
static const char *TAG = "monitor";
typedef struct {
    char event_id[64];
    char kind[48];
    char title[128];
    char body[2048];
} monitor_event_t;
typedef struct { char data[RESPONSE_SIZE]; size_t used; bool overflow; } capture_t;
static QueueHandle_t s_events;
static SemaphoreHandle_t s_network_lock;
static uint32_t s_boot_id;
static uint32_t s_sequence;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_dropped;
static int s_last_error;
static int64_t s_last_heartbeat;
static uint32_t s_heartbeat_sec;
static uint32_t s_keepalive_sec;
static char s_keepalive_url[192];

static esp_err_t capture(esp_http_client_event_t *event)
{
    capture_t *result = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len > 0 && result) {
        size_t length = (size_t)event->data_len;
        if (length > sizeof(result->data) - result->used - 1) {
            result->overflow = true; return ESP_FAIL;
        }
        memcpy(result->data + result->used, event->data, length);
        result->used += length; result->data[result->used] = '\0';
    }
    return ESP_OK;
}

static bool valid_url(const char *url)
{
    return url && strncmp(url, "https://", 8) == 0 && url[8] &&
           !strchr(url, '\r') && !strchr(url, '\n') && !strchr(url + 8, '@');
}

static bool time_ready(void)
{
    time_t now; time(&now);
    if (now > 1700000000) return true;
    if (!esp_sntp_enabled()) {
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        esp_err_t err = esp_netif_sntp_init(&config);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return false;
    }
    for (int i = 0; i < 50; ++i) {
        time(&now); if (now > 1700000000) return true;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return false;
}

static esp_err_t http_request(const fw_config_t *config, const char *path,
                             const cJSON *input, bool authenticated, cJSON **output)
{
    if (output) *output = NULL;
    if (!config || !valid_url(config->monitor_url)) return ESP_ERR_INVALID_ARG;
    if (authenticated && (!config->device_id[0] || !config->device_key[0])) return ESP_ERR_INVALID_STATE;
    char url[256];
    size_t base_length = strlen(config->monitor_url);
    while (base_length && config->monitor_url[base_length - 1] == '/') --base_length;
    int length = snprintf(url, sizeof(url), "%.*s%s", (int)base_length, config->monitor_url, path);
    if (length < 0 || length >= sizeof(url)) return ESP_ERR_INVALID_SIZE;
    if (!s_network_lock || xSemaphoreTake(s_network_lock, pdMS_TO_TICKS(1000)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (!time_ready()) { xSemaphoreGive(s_network_lock); return ESP_ERR_TIMEOUT; }
    capture_t *response = calloc(1, sizeof(*response));
    char *json = input ? cJSON_PrintUnformatted(input) : NULL;
    if (!response || (input && !json)) {
        free(response); free(json); xSemaphoreGive(s_network_lock); return ESP_ERR_NO_MEM;
    }
    esp_http_client_config_t options = {
        .url = url, .method = HTTP_METHOD_POST, .timeout_ms = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true, .event_handler = capture, .user_data = response,
        .buffer_size = 1024, .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t http = esp_http_client_init(&options);
    esp_err_t err = http ? ESP_OK : ESP_ERR_NO_MEM;
    if (http) {
        esp_http_client_set_header(http, "Content-Type", "application/json");
        if (authenticated) {
            esp_http_client_set_header(http, "X-Device-ID", config->device_id);
            esp_http_client_set_header(http, "X-Device-Key", config->device_key);
        }
        esp_http_client_set_post_field(http, json ? json : "{}", json ? strlen(json) : 2);
        err = esp_http_client_perform(http);
        int status = esp_http_client_get_status_code(http);
        if (err == ESP_OK && (status < 200 || status >= 300 || response->overflow)) err = ESP_FAIL;
        if (err == ESP_OK && output) {
            *output = cJSON_Parse(response->data);
            if (!*output || !cJSON_IsObject(*output)) { cJSON_Delete(*output); *output = NULL; err = ESP_FAIL; }
        }
        esp_http_client_cleanup(http);
    }
    if (json) { memset(json, 0, strlen(json)); free(json); }
    memset(response, 0, sizeof(*response)); free(response);
    xSemaphoreGive(s_network_lock);
    return err;
}

static bool valid_heartbeat_response(cJSON *response)
{
    const cJSON *heartbeat = cJSON_GetObjectItemCaseSensitive(response, "heartbeat_sec");
    return cJSON_IsNumber(heartbeat) && heartbeat->valueint >= 60 && heartbeat->valueint <= 604800;
}

esp_err_t monitor_client_enroll(const fw_config_t *config, const char *code,
                                bool recover_pending, fw_config_t *paired)
{
    if (!config || !code || !paired) return ESP_ERR_INVALID_ARG;
    if (config->server_url[0] || config->server_token[0]) return ESP_ERR_NOT_SUPPORTED;
    if (recover_pending && config->device_id[0] && config->device_key[0]) {
        cJSON *verified = NULL;
        esp_err_t verify_err = http_request(config, "/api/device/heartbeat", NULL, true, &verified);
        if (verify_err == ESP_OK && valid_heartbeat_response(verified)) {
            *paired = *config;
            paired->monitor_enrolled = true;
            cJSON_Delete(verified);
            return ESP_OK;
        }
        cJSON_Delete(verified);
    }
    if (strlen(code) < 8 || strlen(code) > 128) return ESP_ERR_INVALID_ARG;
    cJSON *input = cJSON_CreateObject();
    cJSON *legacy = fw_config_to_json(config, true);
    cJSON *channels = cJSON_CreateObject();
    if (!input || !legacy || !channels) { cJSON_Delete(input); cJSON_Delete(legacy); cJSON_Delete(channels); return ESP_ERR_NO_MEM; }
    const char *keys[] = {
        "smtp_host", "smtp_port", "smtp_user", "smtp_password", "smtp_to", "pushplus_token",
        "gotify_url", "gotify_token", "telegram_bot_token", "telegram_chat_id",
        "feishu_webhook_url", "feishu_sign_secret", "dingtalk_webhook_url", "dingtalk_sign_secret",
        "wecom_webhook_url", "bark_url", "bark_device_key", "serverchan_url",
        "custom_webhook_url", "custom_webhook_token"
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        cJSON *value = cJSON_GetObjectItemCaseSensitive(legacy, keys[i]);
        if (cJSON_IsString(value) && value->valuestring[0])
            cJSON_AddStringToObject(channels, keys[i], value->valuestring);
    }
    if (config->server_url[0] || config->server_token[0]) {
        /* Ambiguous historical fields must be explicitly mapped rather than discarded. */
        cJSON_Delete(input); cJSON_Delete(legacy); cJSON_Delete(channels); return ESP_ERR_NOT_SUPPORTED;
    }
    uint8_t mac[6]; esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (err != ESP_OK) { cJSON_Delete(input); cJSON_Delete(legacy); cJSON_Delete(channels); return err; }
    char hardware_id[24];
    snprintf(hardware_id, sizeof(hardware_id), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    if (!paired->device_id[0] || !paired->device_key[0] || !valid_url(paired->monitor_url)) {
        cJSON_Delete(input); cJSON_Delete(legacy); cJSON_Delete(channels); return ESP_ERR_INVALID_ARG;
    }
    cJSON_AddStringToObject(input, "code", code);
    cJSON_AddStringToObject(input, "device_id", paired->device_id);
    cJSON_AddStringToObject(input, "device_key", paired->device_key);
    cJSON_AddStringToObject(input, "hardware_id", hardware_id);
    cJSON_AddStringToObject(input, "name", config->note[0] ? config->note : hardware_id);
    cJSON_AddNumberToObject(input, "heartbeat_sec", config->heartbeat_sec);
    cJSON_AddNumberToObject(input, "keepalive_sec", config->keepalive_sec);
    cJSON_AddStringToObject(input, "keepalive_url", config->keepalive_url);
    cJSON_AddItemToObject(input, "notifications", channels);
    cJSON_Delete(legacy);
    cJSON *response = NULL;
    err = http_request(paired, "/api/enroll", input, false, &response);
    cJSON_Delete(input);
    if (err == ESP_OK) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(response, "device_id");
        const cJSON *key = cJSON_GetObjectItemCaseSensitive(response, "device_key");
        if (!cJSON_IsString(id) || !cJSON_IsString(key) || !id->valuestring[0] || !key->valuestring[0] ||
            strlen(id->valuestring) >= sizeof(paired->device_id) || strlen(key->valuestring) >= sizeof(paired->device_key)) err = ESP_FAIL;
        else {
            *paired = *config;
            snprintf(paired->device_id, sizeof(paired->device_id), "%s", id->valuestring);
            snprintf(paired->device_key, sizeof(paired->device_key), "%s", key->valuestring);
            paired->monitor_enrolled = false;
            cJSON *verified = NULL;
            err = http_request(paired, "/api/device/heartbeat", NULL, true, &verified);
            if (err == ESP_OK && !valid_heartbeat_response(verified))
                err = ESP_FAIL;
            if (err == ESP_OK) paired->monitor_enrolled = true;
            cJSON_Delete(verified);
        }
    }
    if (response) {
        cJSON *key = cJSON_GetObjectItemCaseSensitive(response, "device_key");
        if (cJSON_IsString(key)) memset(key->valuestring, 0, strlen(key->valuestring));
    }
    cJSON_Delete(response);
    return err;
}

static esp_err_t send_event(const fw_config_t *config, const monitor_event_t *event, cJSON **result)
{
    cJSON *input = cJSON_CreateObject();
    if (!input) return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(input, "event_id", event->event_id);
    cJSON_AddStringToObject(input, "kind", event->kind);
    cJSON_AddStringToObject(input, "title", event->title);
    cJSON_AddStringToObject(input, "body", event->body);
    esp_err_t err = http_request(config, "/api/device/events", input, true, result);
    cJSON_Delete(input); return err;
}

static void set_event_id(monitor_event_t *event)
{
    portENTER_CRITICAL(&s_lock);
    uint32_t sequence = ++s_sequence;
    portEXIT_CRITICAL(&s_lock);
    snprintf(event->event_id, sizeof(event->event_id), "%08lx-%08lx", (unsigned long)s_boot_id, (unsigned long)sequence);
}

esp_err_t monitor_client_event(const fw_config_t *config, const char *kind,
                             const char *title, const char *body, cJSON **result)
{
    if (!config || !kind || !title || !body || !result || !title[0] || !body[0] ||
        strlen(kind) >= 48 || strlen(title) >= 128 || strlen(body) >= 2048) return ESP_ERR_INVALID_ARG;
    monitor_event_t *event = calloc(1, sizeof(*event));
    if (!event) return ESP_ERR_NO_MEM;
    set_event_id(event);
    snprintf(event->kind, sizeof(event->kind), "%s", kind);
    snprintf(event->title, sizeof(event->title), "%s", title);
    snprintf(event->body, sizeof(event->body), "%s", body);
    esp_err_t err = send_event(config, event, result);
    memset(event, 0, sizeof(*event)); free(event); return err;
}

bool monitor_client_publish(const char *kind, const char *title, const char *body)
{
    if (!s_events || !kind || !title || !body || strlen(kind) >= 48 || strlen(title) >= 128 || strlen(body) >= 2048) return false;
    monitor_event_t *event = calloc(1, sizeof(*event));
    if (!event) return false;
    set_event_id(event);
    snprintf(event->kind, sizeof(event->kind), "%s", kind);
    snprintf(event->title, sizeof(event->title), "%s", title);
    snprintf(event->body, sizeof(event->body), "%s", body);
    bool queued = xQueueSend(s_events, event, 0) == pdTRUE;
    memset(event, 0, sizeof(*event)); free(event);
    if (!queued) { portENTER_CRITICAL(&s_lock); ++s_dropped; portEXIT_CRITICAL(&s_lock); }
    return queued;
}

static void keepalive(const char *url)
{
    if (!valid_url(url) || !time_ready()) return;
    esp_http_client_config_t options = {.url = url, .method = HTTP_METHOD_HEAD, .timeout_ms = 10000,
        .crt_bundle_attach = esp_crt_bundle_attach, .disable_auto_redirect = true};
    esp_http_client_handle_t http = esp_http_client_init(&options);
    if (!http) return;
    esp_err_t err = esp_http_client_perform(http);
    int status = esp_http_client_get_status_code(http);
    esp_http_client_cleanup(http);
    monitor_client_publish("keepalive.result", "流量保活", err == ESP_OK && status >= 200 && status < 300 ? "HTTPS 保活请求成功。" : "HTTPS 保活请求失败，请检查目标地址及上行网络。");
}

static void worker(void *arg)
{
    (void)arg;
    fw_config_t *config = malloc(sizeof(*config));
    monitor_event_t *event = calloc(1, sizeof(*event));
    if (!config || !event) { free(config); free(event); vTaskDelete(NULL); return; }
    bool pending = false;
    int64_t next_heartbeat = 0, next_keepalive = 0, next_retry = 0;
    while (true) {
        maintenance_config_snapshot(config);
        int64_t now = esp_timer_get_time() / 1000000;
        if (!config->device_key[0] || !config->monitor_url[0]) { vTaskDelay(pdMS_TO_TICKS(1000)); continue; }
        if (now >= next_heartbeat) {
            cJSON *response = NULL;
            esp_err_t err = http_request(config, "/api/device/heartbeat", NULL, true, &response);
            s_last_error = err;
            if (err == ESP_OK) {
                s_last_heartbeat = now;
                const cJSON *heartbeat = cJSON_GetObjectItemCaseSensitive(response, "heartbeat_sec");
                const cJSON *interval = cJSON_GetObjectItemCaseSensitive(response, "keepalive_sec");
                const cJSON *url = cJSON_GetObjectItemCaseSensitive(response, "keepalive_url");
                s_heartbeat_sec = cJSON_IsNumber(heartbeat) && heartbeat->valueint >= 60 && heartbeat->valueint <= 604800 ? heartbeat->valueint : config->heartbeat_sec;
                s_keepalive_sec = cJSON_IsNumber(interval) && interval->valueint >= 300 && interval->valueint <= 2592000 ? interval->valueint : config->keepalive_sec;
                if (cJSON_IsString(url) && strlen(url->valuestring) < sizeof(s_keepalive_url) && (!url->valuestring[0] || valid_url(url->valuestring)))
                    snprintf(s_keepalive_url, sizeof(s_keepalive_url), "%s", url->valuestring);
                else snprintf(s_keepalive_url, sizeof(s_keepalive_url), "%s", config->keepalive_url);
            }
            next_heartbeat = now + (err == ESP_OK ? s_heartbeat_sec : 15);
            cJSON_Delete(response);
        }
        if (now >= next_keepalive && s_keepalive_url[0]) {
            keepalive(s_keepalive_url); next_keepalive = now + (s_keepalive_sec ? s_keepalive_sec : config->keepalive_sec);
        }
        if (!pending) pending = xQueueReceive(s_events, event, 0) == pdTRUE;
        if (pending && now >= next_retry) {
            cJSON *response = NULL;
            esp_err_t err = send_event(config, event, &response); cJSON_Delete(response);
            s_last_error = err;
            if (err == ESP_OK) { pending = false; memset(event, 0, sizeof(*event)); }
            else next_retry = now + 15;
        }
        memset(config, 0, sizeof(*config)); vTaskDelay(pdMS_TO_TICKS(500));
    }
}

esp_err_t monitor_client_start(void)
{
    if (s_events) return ESP_OK;
    s_network_lock = xSemaphoreCreateMutex();
    s_events = xQueueCreate(EVENT_QUEUE_SIZE, sizeof(monitor_event_t));
    s_boot_id = esp_random();
    if (!s_events || !s_network_lock) return ESP_ERR_NO_MEM;
    if (xTaskCreate(worker, "monitor", 12288, NULL, 3, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "Monitoring event queue started");
    return ESP_OK;
}

cJSON *monitor_client_status(void)
{
    cJSON *status = cJSON_CreateObject();
    if (!status) return NULL;
    cJSON_AddNumberToObject(status, "queued", s_events ? uxQueueMessagesWaiting(s_events) : 0);
    cJSON_AddNumberToObject(status, "dropped", s_dropped);
    cJSON_AddNumberToObject(status, "last_heartbeat_uptime_sec", s_last_heartbeat);
    cJSON_AddNumberToObject(status, "last_error", s_last_error);
    return status;
}
