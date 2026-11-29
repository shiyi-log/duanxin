#include "notification_service.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "mbedtls/md.h"
#include "notification_smtp.h"

#define NOTIFICATION_TIMEOUT_MS 8000
#define NOTIFICATION_TITLE_MAX 128
#define NOTIFICATION_BODY_MAX 1024
#define NOTIFICATION_RESPONSE_MAX 512
/* Message APIs echo the submitted text. JSON escaping can expand one byte
 * into six. Keep bounded room for envelope/chat metadata, on the heap. */
#define NOTIFICATION_ECHO_RESPONSE_OVERHEAD 4096
#define NOTIFICATION_ECHO_RESPONSE_MAX \
    (NOTIFICATION_ECHO_RESPONSE_OVERHEAD + 6 * (NOTIFICATION_TITLE_MAX + NOTIFICATION_BODY_MAX))
#define NOTIFICATION_JOB_TASK_STACK 12288

static const char *TAG = "notification";
static atomic_int s_time_sync_state;

typedef enum {
    NOTIFICATION_JOB_IDLE,
    NOTIFICATION_JOB_RUNNING,
    NOTIFICATION_JOB_COMPLETE,
    NOTIFICATION_JOB_FAILED,
} notification_job_state_t;

typedef struct {
    fw_config_t config;
    char title[NOTIFICATION_TITLE_MAX];
    char body[NOTIFICATION_BODY_MAX];
    char job_id[NOTIFICATION_JOB_ID_SIZE];
} notification_job_context_t;

static SemaphoreHandle_t s_job_mutex;
static notification_job_state_t s_job_state;
static uint32_t s_job_generation;
static char s_job_id[NOTIFICATION_JOB_ID_SIZE];
static cJSON *s_job_result;
static const char *s_job_error;

typedef struct {
    char *body;
    size_t capacity;
    size_t length;
    bool truncated;
} response_capture_t;

typedef struct {
    const char *name;
    esp_err_t err;
    int status_code;
    bool response_valid;
    const char *error;
} provider_result_t;

static void notification_job_task(void *arg)
{
    notification_job_context_t *context = arg;
    cJSON *result = NULL;
    esp_err_t err = notification_service_send(&context->config,
                                               context->title,
                                               context->body,
                                               &result);

    xSemaphoreTake(s_job_mutex, portMAX_DELAY);
    if (strcmp(context->job_id, s_job_id) == 0 &&
        s_job_state == NOTIFICATION_JOB_RUNNING) {
        s_job_result = result;
        result = NULL;
        if (err == ESP_ERR_NOT_FOUND) {
            s_job_error = "no notification provider configured";
            s_job_state = NOTIFICATION_JOB_COMPLETE;
        } else if (err == ESP_OK) {
            s_job_error = NULL;
            s_job_state = NOTIFICATION_JOB_COMPLETE;
        } else {
            s_job_error = "notification test could not be completed";
            s_job_state = NOTIFICATION_JOB_FAILED;
        }
    }
    xSemaphoreGive(s_job_mutex);

    cJSON_Delete(result);
    memset(context, 0, sizeof(*context));
    free(context);
    vTaskDelete(NULL);
}

void notification_service_init(void)
{
    if (!s_job_mutex) s_job_mutex = xSemaphoreCreateMutex();
}

esp_err_t notification_service_start(const fw_config_t *config,
                                     const char *title,
                                     const char *body,
                                     char *job_id,
                                     size_t job_id_size)
{
    if (!config || !title || !body || !job_id ||
        job_id_size < NOTIFICATION_JOB_ID_SIZE) return ESP_ERR_INVALID_ARG;
    if (!title[0] || !body[0]) return ESP_ERR_INVALID_ARG;
    size_t title_length = strlen(title);
    size_t body_length = strlen(body);
    if (title_length >= NOTIFICATION_TITLE_MAX || body_length >= NOTIFICATION_BODY_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (!s_job_mutex) return ESP_ERR_INVALID_STATE;

    notification_job_context_t *context = calloc(1, sizeof(*context));
    if (!context) return ESP_ERR_NO_MEM;
    context->config = *config;
    memcpy(context->title, title, title_length + 1);
    memcpy(context->body, body, body_length + 1);

    cJSON *old_result = NULL;
    xSemaphoreTake(s_job_mutex, portMAX_DELAY);
    if (s_job_state == NOTIFICATION_JOB_RUNNING) {
        xSemaphoreGive(s_job_mutex);
        memset(context, 0, sizeof(*context));
        free(context);
        return ESP_ERR_INVALID_STATE;
    }
    old_result = s_job_result;
    s_job_result = NULL;
    s_job_error = NULL;
    if (++s_job_generation == 0) ++s_job_generation;
    snprintf(s_job_id, sizeof(s_job_id), "n%08lx", (unsigned long)s_job_generation);
    memcpy(context->job_id, s_job_id, sizeof(context->job_id));
    snprintf(job_id, job_id_size, "%s", s_job_id);
    s_job_state = NOTIFICATION_JOB_RUNNING;
    xSemaphoreGive(s_job_mutex);
    cJSON_Delete(old_result);

    if (xTaskCreate(notification_job_task, "notify_test", NOTIFICATION_JOB_TASK_STACK,
                    context, 5, NULL) != pdPASS) {
        xSemaphoreTake(s_job_mutex, portMAX_DELAY);
        if (strcmp(s_job_id, context->job_id) == 0 &&
            s_job_state == NOTIFICATION_JOB_RUNNING) {
            s_job_state = NOTIFICATION_JOB_IDLE;
            s_job_id[0] = '\0';
        }
        xSemaphoreGive(s_job_mutex);
        memset(context, 0, sizeof(*context));
        free(context);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t notification_service_get_job(const char *job_id, cJSON **status)
{
    if (!job_id || !status) return ESP_ERR_INVALID_ARG;
    *status = NULL;
    if (!s_job_mutex) return ESP_ERR_INVALID_STATE;

    xSemaphoreTake(s_job_mutex, portMAX_DELAY);
    if (s_job_state == NOTIFICATION_JOB_IDLE || strcmp(job_id, s_job_id) != 0) {
        xSemaphoreGive(s_job_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    const char *state = "sending";
    if (s_job_state == NOTIFICATION_JOB_COMPLETE) state = "complete";
    else if (s_job_state == NOTIFICATION_JOB_FAILED) state = "failed";
    cJSON *data = cJSON_CreateObject();
    bool ok = data && cJSON_AddStringToObject(data, "job_id", s_job_id) &&
              cJSON_AddStringToObject(data, "state", state);
    if (ok && s_job_error) ok = cJSON_AddStringToObject(data, "error", s_job_error);
    if (ok && s_job_result) {
        cJSON *result = cJSON_Duplicate(s_job_result, true);
        ok = result && cJSON_AddItemToObject(data, "result", result);
        if (!ok) cJSON_Delete(result);
    }
    xSemaphoreGive(s_job_mutex);
    if (!ok) {
        cJSON_Delete(data);
        return ESP_ERR_NO_MEM;
    }
    *status = data;
    return ESP_OK;
}

static bool text_present(const char *value)
{
    return value && value[0] != '\0';
}

static bool ensure_unix_time(time_t *now)
{
    int state = atomic_load(&s_time_sync_state);
    for (unsigned attempt = 0; attempt < 130; ++attempt) {
        if (state == 2) {
            time_t synced = time(NULL);
            if (synced < 1704067200) return false;
            if (now) *now = synced;
            return true;
        }
        if (state == 1) {
            vTaskDelay(pdMS_TO_TICKS(100));
            state = atomic_load(&s_time_sync_state);
            continue;
        }
        int expected = state;
        if (!atomic_compare_exchange_strong(&s_time_sync_state, &expected, 1)) {
            state = expected;
            continue;
        }

        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        esp_err_t err = esp_netif_sntp_init(&config);
        if (err == ESP_ERR_INVALID_STATE) err = ESP_OK;
        if (err == ESP_OK) err = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(12000));
        time_t synced = time(NULL);
        bool valid = err == ESP_OK && synced >= 1704067200;
        atomic_store(&s_time_sync_state, valid ? 2 : 0);
        if (!valid) return false;
        if (now) *now = synced;
        return true;
    }
    return false;
}

static bool append_signature_query(const char *url, const char *secret,
                                   bool milliseconds, char *signed_url,
                                   size_t signed_url_size)
{
    time_t now;
    if (!ensure_unix_time(&now)) return false;
    unsigned long long timestamp = (unsigned long long)now;
    if (milliseconds) timestamp *= 1000ULL;

    char timestamp_text[24];
    int timestamp_length = snprintf(timestamp_text, sizeof(timestamp_text), "%llu", timestamp);
    if (timestamp_length < 0 || (size_t)timestamp_length >= sizeof(timestamp_text)) return false;

    size_t secret_length = strlen(secret);
    if (!secret_length || secret_length >= 96) return false;
    char sign_input[24 + 1 + 96];
    int input_length = snprintf(sign_input, sizeof(sign_input), "%s\n%s", timestamp_text, secret);
    if (input_length < 0 || (size_t)input_length >= sizeof(sign_input)) {
        memset(sign_input, 0, sizeof(sign_input));
        return false;
    }
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    unsigned char digest[32];
    if (!md || mbedtls_md_hmac(md, (const unsigned char *)secret, secret_length,
                               (const unsigned char *)sign_input,
                               (size_t)input_length, digest) != 0) {
        memset(sign_input, 0, sizeof(sign_input));
        return false;
    }
    memset(sign_input, 0, sizeof(sign_input));

    unsigned char signature[48] = {0};
    size_t signature_length = 0;
    if (mbedtls_base64_encode(signature, sizeof(signature), &signature_length,
                              digest, sizeof(digest)) != 0 || signature_length >= sizeof(signature)) {
        memset(digest, 0, sizeof(digest));
        return false;
    }
    memset(digest, 0, sizeof(digest));
    signature[signature_length] = '\0';

    const char *separator = strchr(url, '?') ? "&" : "?";
    int prefix = snprintf(signed_url, signed_url_size, "%s%stimestamp=%s&sign=",
                          url, separator, timestamp_text);
    if (prefix < 0 || (size_t)prefix >= signed_url_size) {
        memset(signature, 0, sizeof(signature));
        return false;
    }
    size_t out = (size_t)prefix;
    static const char hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < signature_length; ++i) {
        unsigned char ch = signature[i];
        bool unreserved = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                          (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
                          ch == '.' || ch == '~';
        size_t needed = unreserved ? 1 : 3;
        if (out + needed + 1 > signed_url_size) {
            memset(signature, 0, sizeof(signature));
            return false;
        }
        if (unreserved) {
            signed_url[out++] = (char)ch;
        } else {
            signed_url[out++] = '%';
            signed_url[out++] = hex[ch >> 4];
            signed_url[out++] = hex[ch & 0x0f];
        }
    }
    signed_url[out] = '\0';
    memset(signature, 0, sizeof(signature));
    return true;
}

static bool make_base64_hmac(const char *key, const unsigned char *message,
                             size_t message_length, char *output,
                             size_t output_size)
{
    if (!key || !output || output_size < 48) return false;
    size_t key_length = strlen(key);
    if (!key_length || key_length >= 128) return false;
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    unsigned char digest[32];
    if (!md || mbedtls_md_hmac(md, (const unsigned char *)key, key_length,
                               message, message_length, digest) != 0) {
        memset(digest, 0, sizeof(digest));
        return false;
    }
    size_t encoded_length = 0;
    int err = mbedtls_base64_encode((unsigned char *)output, output_size - 1,
                                    &encoded_length, digest, sizeof(digest));
    memset(digest, 0, sizeof(digest));
    if (err != 0 || encoded_length >= output_size) return false;
    output[encoded_length] = '\0';
    return true;
}

static bool telegram_token_is_url_safe(const char *token)
{
    if (!text_present(token)) return false;
    for (const unsigned char *p = (const unsigned char *)token; *p; ++p) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == ':' || *p == '_' || *p == '-')) {
            return false;
        }
    }
    return true;
}

static bool valid_port(const char *port, size_t length)
{
    if (!port || length == 0) return false;
    unsigned value = 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned char ch = (unsigned char)port[i];
        if (ch < '0' || ch > '9') return false;
        unsigned digit = (unsigned)(ch - '0');
        if (value > (65535u - digit) / 10u) return false;
        value = value * 10u + digit;
    }
    return value > 0;
}

static bool valid_dns_or_ipv4_host(const char *host, size_t length)
{
    if (!host || length == 0 || host[0] == '.' || host[length - 1] == '.') return false;
    bool label_has_char = false;
    bool previous_hyphen = false;
    for (size_t i = 0; i < length; ++i) {
        unsigned char ch = (unsigned char)host[i];
        if (ch == '.') {
            if (!label_has_char || previous_hyphen) return false;
            label_has_char = false;
            previous_hyphen = false;
        } else if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                   (ch >= '0' && ch <= '9')) {
            label_has_char = true;
            previous_hyphen = false;
        } else if (ch == '-' && label_has_char) {
            previous_hyphen = true;
        } else {
            return false;
        }
    }
    return label_has_char && !previous_hyphen;
}

static bool valid_authority(const char *authority, size_t length)
{
    if (!authority || length == 0) return false;
    const char *host = authority;
    size_t host_length = 0;
    const char *port = NULL;

    if (authority[0] == '[') {
        const char *close = memchr(authority + 1, ']', length - 1);
        if (!close || close == authority + 1) return false;
        bool has_colon = false;
        for (const char *p = authority + 1; p < close; ++p) {
            unsigned char ch = (unsigned char)*p;
            if (ch == ':') has_colon = true;
            else if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                       (ch >= 'A' && ch <= 'F') || ch == '.')) return false;
        }
        if (!has_colon) return false;
        host_length = (size_t)(close - authority + 1);
        if (host_length < length) {
            if (authority[host_length] != ':') return false;
            port = authority + host_length + 1;
        }
    } else {
        const char *colon = memchr(authority, ':', length);
        host_length = colon ? (size_t)(colon - authority) : length;
        if (colon) port = colon + 1;
        if (!valid_dns_or_ipv4_host(host, host_length)) return false;
    }
    return !port || valid_port(port, (size_t)(authority + length - port));
}

static bool valid_https_url(const char *url)
{
    if (!url || strncmp(url, "https://", 8) != 0) return false;
    size_t length = strlen(url);
    if (length <= 8 || strchr(url, '#') || strchr(url, '@')) return false;
    const char *authority = url + 8;
    const char *end = authority;
    while (*end && *end != '/' && *end != '?') ++end;
    if (!valid_authority(authority, (size_t)(end - authority))) return false;
    for (size_t i = 0; i < length; ++i) {
        unsigned char ch = (unsigned char)url[i];
        if (ch <= 0x20 || ch == 0x7f || ch == '\\') return false;
    }
    return true;
}

static bool gotify_message_url(const char *base_url, char *url, size_t url_size)
{
    if (!base_url || !url || url_size == 0 || strncmp(base_url, "https://", 8) != 0) {
        return false;
    }
    size_t length = strlen(base_url);
    if (length <= 8 || strchr(base_url, '?') || strchr(base_url, '#') || strchr(base_url, '@')) {
        return false;
    }
    while (length > 8 && base_url[length - 1] == '/') --length;
    if (length <= 8) return false;

    const char *authority = base_url + 8;
    const char *path = memchr(authority, '/', length - 8);
    size_t authority_length = path ? (size_t)(path - authority) : length - 8;
    if (!valid_authority(authority, authority_length)) return false;
    for (size_t i = 0; i < length; ++i) {
        unsigned char ch = (unsigned char)base_url[i];
        if (ch <= 0x20 || ch == 0x7f || ch == '\\') return false;
    }

    bool already_message = length >= 8 && memcmp(base_url + length - 8, "/message", 8) == 0;
    size_t suffix_length = already_message ? 0 : sizeof("/message") - 1;
    if (length + suffix_length + 1 > url_size) return false;
    memcpy(url, base_url, length);
    if (suffix_length) memcpy(url + length, "/message", suffix_length);
    url[length + suffix_length] = '\0';
    return true;
}

static size_t echoed_response_capacity(const char *title, const char *body)
{
    size_t text_length = strlen(title) + strlen(body) + 1;
    size_t limit = NOTIFICATION_TITLE_MAX + NOTIFICATION_BODY_MAX;
    if (text_length > limit) text_length = limit;
    return NOTIFICATION_ECHO_RESPONSE_OVERHEAD + 6 * text_length;
}

static bool prepare_response_capture(response_capture_t *capture)
{
    size_t capacity = capture->capacity ? capture->capacity : NOTIFICATION_RESPONSE_MAX;
    memset(capture, 0, sizeof(*capture));
    if (capacity < 2 || capacity > NOTIFICATION_ECHO_RESPONSE_MAX) return false;
    capture->body = calloc(1, capacity);
    if (!capture->body) return false;
    capture->capacity = capacity;
    return true;
}

static void release_response_capture(response_capture_t *capture)
{
    if (capture->body) {
        memset(capture->body, 0, capture->length);
        free(capture->body);
    }
    memset(capture, 0, sizeof(*capture));
}

static esp_err_t capture_http_data(esp_http_client_event_t *event)
{
    if (!event || event->event_id != HTTP_EVENT_ON_DATA || !event->user_data ||
        !event->data || event->data_len <= 0) {
        return ESP_OK;
    }
    response_capture_t *capture = event->user_data;
    if (!capture->body || capture->capacity == 0) return ESP_ERR_INVALID_STATE;
    size_t available = capture->capacity - 1 - capture->length;
    size_t copy_length = (size_t)event->data_len < available ? (size_t)event->data_len : available;
    if (copy_length) {
        memcpy(capture->body + capture->length, event->data, copy_length);
        capture->length += copy_length;
        capture->body[capture->length] = '\0';
    }
    if (copy_length < (size_t)event->data_len) capture->truncated = true;
    return ESP_OK;
}

static char *json_text(cJSON *object)
{
    char *text = cJSON_PrintUnformatted(object);
    cJSON_Delete(object);
    return text;
}

static char *secret_json_text(cJSON *object, const char *secret_field)
{
    char *text = cJSON_PrintUnformatted(object);
    cJSON *secret = cJSON_GetObjectItemCaseSensitive(object, secret_field);
    if (cJSON_IsString(secret) && secret->valuestring) {
        memset(secret->valuestring, 0, strlen(secret->valuestring));
    }
    cJSON_Delete(object);
    return text;
}

static esp_err_t post_json(const char *url, const char *json,
                           const char *header_name, const char *header_value,
                           int *status_code, response_capture_t *capture)
{
    if (!url || !json || !status_code || strncmp(url, "https://", 8) != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *status_code = 0;
    if (capture && !prepare_response_capture(capture)) return ESP_ERR_NO_MEM;

    esp_http_client_config_t config = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = NOTIFICATION_TIMEOUT_MS,
        .disable_auto_redirect = true,
        .event_handler = capture_http_data,
        .user_data = capture,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    /* Telegram credentials are part of the URL path; the IDF client can log
     * the full URL on parse errors, so suppress its tag instead of risking a
     * token leak. Provider failures are returned through redacted result data. */
    esp_log_level_set("HTTP_CLIENT", ESP_LOG_NONE);
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return ESP_ERR_NO_MEM;

    esp_err_t err = esp_http_client_set_header(client, "Content-Type", "application/json");
    if (err == ESP_OK && header_name && header_value && header_value[0]) {
        err = esp_http_client_set_header(client, header_name, header_value);
    }
    if (err == ESP_OK) err = esp_http_client_set_post_field(client, json, strlen(json));
    if (err == ESP_OK) err = esp_http_client_perform(client);
    if (err == ESP_OK) *status_code = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    return err;
}

static bool response_code_zero(const response_capture_t *capture)
{
    if (!capture || !capture->body || capture->truncated || !capture->body[0]) return false;
    cJSON *root = cJSON_Parse(capture->body);
    if (!root) return false;
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
    if (!code) code = cJSON_GetObjectItemCaseSensitive(root, "errcode");
    bool valid = cJSON_IsNumber(code) && code->valueint == 0;
    if (!valid && cJSON_IsString(code) && code->valuestring) valid = strcmp(code->valuestring, "0") == 0;
    cJSON_Delete(root);
    return valid;
}

static bool response_bark_ok(const response_capture_t *capture)
{
    if (!capture || !capture->body || capture->truncated || !capture->body[0]) return false;
    cJSON *root = cJSON_Parse(capture->body);
    if (!root) return false;
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
    bool valid = cJSON_IsNumber(code) && code->valueint == 200;
    if (!valid && cJSON_IsString(code) && code->valuestring) valid = strcmp(code->valuestring, "200") == 0;
    cJSON_Delete(root);
    return valid;
}

static bool response_code_is_200(const response_capture_t *capture)
{
    if (!capture || !capture->body || capture->truncated || !capture->body[0]) return false;
    cJSON *root = cJSON_Parse(capture->body);
    if (!root) return false;
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
    bool valid = cJSON_IsNumber(code) && code->valueint == 200;
    if (!valid && cJSON_IsString(code) && code->valuestring) valid = strcmp(code->valuestring, "200") == 0;
    cJSON_Delete(root);
    return valid;
}

static bool response_ok_true(const response_capture_t *capture)
{
    if (!capture || !capture->body || capture->truncated || !capture->body[0]) return false;
    cJSON *root = cJSON_Parse(capture->body);
    if (!root) return false;
    bool valid = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "ok"));
    cJSON_Delete(root);
    return valid;
}

static bool response_gotify_message(const response_capture_t *capture)
{
    if (!capture || !capture->body || capture->truncated || !capture->body[0]) return false;
    cJSON *root = cJSON_Parse(capture->body);
    if (!root) return false;
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(root, "id");
    bool valid = cJSON_IsObject(root) && cJSON_IsNumber(id);
    cJSON_Delete(root);
    return valid;
}

static void classify_provider_result(provider_result_t *result,
                                     const response_capture_t *capture,
                                     bool (*validate_response)(const response_capture_t *))
{
    if (result->err != ESP_OK) {
        result->error = "transport error";
        return;
    }
    if (result->status_code < 200 || result->status_code >= 300) {
        result->error = "HTTP request failed";
        return;
    }
    result->response_valid = validate_response(capture);
    if (!result->response_valid) result->error = "provider response invalid";
}

static provider_result_t send_json_provider(const char *name, const char *url,
                                             cJSON *request,
                                             const char *header_name,
                                             const char *header_value,
                                             bool (*validate_response)(const response_capture_t *))
{
    provider_result_t result = {.name = name, .err = ESP_OK, .status_code = 0};
    if (!valid_https_url(url)) {
        cJSON_Delete(request);
        result.err = ESP_ERR_INVALID_ARG;
        result.error = "provider URL must be a valid HTTPS address";
        return result;
    }
    char *json = json_text(request);
    if (!json) {
        result.err = ESP_ERR_NO_MEM;
        result.error = "out of memory";
        return result;
    }
    response_capture_t capture = {0};
    result.err = post_json(url, json, header_name, header_value,
                           &result.status_code, &capture);
    free(json);
    if (result.err != ESP_OK) {
        result.error = "transport error";
    } else if (result.status_code < 200 || result.status_code >= 300) {
        result.error = "HTTP request failed";
    } else {
        result.response_valid = validate_response ? validate_response(&capture) : true;
        if (!result.response_valid) result.error = "provider response invalid";
    }
    release_response_capture(&capture);
    return result;
}

static bool make_text_content(const char *title, const char *body,
                              char *content, size_t content_size)
{
    int length = snprintf(content, content_size, "%s\n%s", title, body);
    return length >= 0 && (size_t)length < content_size;
}

static cJSON *text_webhook_request(const char *format, const char *content)
{
    cJSON *request = cJSON_CreateObject();
    cJSON *text = cJSON_CreateObject();
    if (!request || !text) {
        cJSON_Delete(request);
        cJSON_Delete(text);
        return NULL;
    }
    cJSON_AddStringToObject(request, "msgtype", "text");
    cJSON_AddStringToObject(text, "content", content);
    if (!cJSON_AddItemToObject(request, "text", text)) {
        cJSON_Delete(request);
        cJSON_Delete(text);
        return NULL;
    }
    if (strcmp(format, "feishu") == 0) {
        cJSON_DeleteItemFromObjectCaseSensitive(request, "msgtype");
        cJSON_AddStringToObject(request, "msg_type", "text");
        cJSON *content_object = cJSON_CreateObject();
        if (!content_object) {
            cJSON_Delete(request);
            return NULL;
        }
        cJSON_AddStringToObject(content_object, "text", content);
        cJSON_DeleteItemFromObjectCaseSensitive(request, "text");
        if (!cJSON_AddItemToObject(request, "content", content_object)) {
            cJSON_Delete(content_object);
            cJSON_Delete(request);
            return NULL;
        }
    }
    return request;
}

static provider_result_t send_chat_webhook(const char *name, const char *format,
                                            const char *url, const char *sign_secret,
                                            bool milliseconds,
                                            const char *title, const char *body)
{
    char content[NOTIFICATION_TITLE_MAX + NOTIFICATION_BODY_MAX + 2];
    if (!make_text_content(title, body, content, sizeof(content))) {
        provider_result_t result = {.name = name, .err = ESP_ERR_INVALID_SIZE,
                                    .status_code = 0, .error = "message is too long"};
        return result;
    }
    cJSON *request = text_webhook_request(format, content);
    if (!request) {
        provider_result_t result = {.name = name, .err = ESP_ERR_NO_MEM,
                                    .status_code = 0, .error = "out of memory"};
        return result;
    }
    char signed_url[512];
    const char *request_url = url;
    if (text_present(sign_secret) && strcmp(format, "feishu") == 0) {
        time_t now;
        if (!ensure_unix_time(&now)) {
            cJSON_Delete(request);
            provider_result_t result = {.name = name, .err = ESP_ERR_TIMEOUT,
                                        .status_code = 0,
                                        .error = "time sync or webhook signing failed; request not sent"};
            return result;
        }
        char timestamp[24];
        int timestamp_length = snprintf(timestamp, sizeof(timestamp), "%lld", (long long)now);
        char string_to_sign[24 + 1 + 96];
        int input_length = timestamp_length < 0 ||
            (size_t)timestamp_length >= sizeof(timestamp) ? -1 :
            snprintf(string_to_sign, sizeof(string_to_sign), "%s\n%s", timestamp,
                     sign_secret);
        bool signature_ready = input_length >= 0 &&
            (size_t)input_length < sizeof(string_to_sign) &&
            make_base64_hmac(string_to_sign, (const unsigned char *)"", 0,
                             signed_url, sizeof(signed_url));
        memset(string_to_sign, 0, sizeof(string_to_sign));
        if (!signature_ready) {
            cJSON_Delete(request);
            provider_result_t result = {.name = name, .err = ESP_ERR_INVALID_SIZE,
                                        .status_code = 0,
                                        .error = "webhook signing failed; request not sent"};
            return result;
        }
        bool fields_added = cJSON_AddStringToObject(request, "timestamp", timestamp) &&
            cJSON_AddStringToObject(request, "sign", signed_url);
        memset(signed_url, 0, sizeof(signed_url));
        if (!fields_added) {
            cJSON_Delete(request);
            provider_result_t result = {.name = name, .err = ESP_ERR_NO_MEM,
                                        .status_code = 0, .error = "out of memory"};
            return result;
        }
    } else if (text_present(sign_secret)) {
        if (!valid_https_url(url) || !append_signature_query(url, sign_secret,
                                                              milliseconds, signed_url,
                                                              sizeof(signed_url))) {
            memset(signed_url, 0, sizeof(signed_url));
            cJSON_Delete(request);
            provider_result_t result = {.name = name, .err = ESP_ERR_TIMEOUT,
                                        .status_code = 0,
                                        .error = "time sync or webhook signing failed; request not sent"};
            return result;
        }
        request_url = signed_url;
    }
    provider_result_t result = send_json_provider(name, request_url, request,
                                                   NULL, NULL, response_code_zero);
    memset(signed_url, 0, sizeof(signed_url));
    return result;
}

static bool bark_push_url(const char *configured_url, char *url, size_t url_size)
{
    const char *base_url = text_present(configured_url) ? configured_url : "https://api.day.app";
    if (!valid_https_url(base_url) || strchr(base_url, '?')) return false;
    size_t length = strlen(base_url);
    while (length > 8 && base_url[length - 1] == '/') --length;
    bool already_push = length >= 5 && memcmp(base_url + length - 5, "/push", 5) == 0;
    size_t suffix_length = already_push ? 0 : sizeof("/push") - 1;
    if (length + suffix_length + 1 > url_size) return false;
    memcpy(url, base_url, length);
    if (suffix_length) memcpy(url + length, "/push", suffix_length);
    url[length + suffix_length] = '\0';
    return true;
}

static provider_result_t send_bark(const fw_config_t *config,
                                    const char *title, const char *body)
{
    provider_result_t result = {.name = "bark", .err = ESP_OK, .status_code = 0};
    char url[sizeof(config->bark_url) + sizeof("/push")];
    if (!bark_push_url(config->bark_url, url, sizeof(url))) {
        result.err = ESP_ERR_INVALID_ARG;
        result.error = "Bark URL must be a valid HTTPS base address";
        return result;
    }
    cJSON *request = cJSON_CreateObject();
    if (!request) {
        result.err = ESP_ERR_NO_MEM;
        result.error = "out of memory";
        return result;
    }
    cJSON_AddStringToObject(request, "device_key", config->bark_device_key);
    cJSON_AddStringToObject(request, "title", title);
    cJSON_AddStringToObject(request, "body", body);
    return send_json_provider("bark", url, request, NULL, NULL, response_bark_ok);
}

static bool safe_serverchan_send_key(const char *key)
{
    if (!text_present(key)) return false;
    for (const unsigned char *p = (const unsigned char *)key; *p; ++p) {
        bool unreserved = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                          (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' ||
                          *p == '.' || *p == '~';
        if (!unreserved) return false;
    }
    return true;
}

static bool serverchan_send_url(const char *configured_value, char *url,
                                size_t url_size)
{
    if (!text_present(configured_value) || !url || url_size == 0) return false;
    if (strncmp(configured_value, "https://", 8) == 0) {
        size_t length = strlen(configured_value);
        if (!valid_https_url(configured_value) || length >= url_size) return false;
        memcpy(url, configured_value, length + 1);
        return true;
    }
    if (!safe_serverchan_send_key(configured_value)) return false;
    int length = snprintf(url, url_size, "https://sctapi.ftqq.com/%s.send",
                          configured_value);
    return length > 0 && (size_t)length < url_size && valid_https_url(url);
}

static provider_result_t send_serverchan(const fw_config_t *config,
                                          const char *title, const char *body)
{
    char url[sizeof(config->serverchan_url) + sizeof("https://sctapi.ftqq.com/.send")];
    if (!serverchan_send_url(config->serverchan_url, url, sizeof(url))) {
        provider_result_t result = {.name = "serverchan", .err = ESP_ERR_INVALID_ARG,
                                    .status_code = 0,
                                    .error = "Server 酱 requires a SendKey or HTTPS send URL"};
        return result;
    }
    cJSON *request = cJSON_CreateObject();
    if (!request) {
        provider_result_t result = {.name = "serverchan", .err = ESP_ERR_NO_MEM,
                                    .status_code = 0, .error = "out of memory"};
        return result;
    }
    cJSON_AddStringToObject(request, "title", title);
    cJSON_AddStringToObject(request, "desp", body);
    provider_result_t result = send_json_provider("serverchan", url, request,
                                                   NULL, NULL, response_code_zero);
    memset(url, 0, sizeof(url));
    return result;
}

static bool safe_bearer_token(const char *token)
{
    if (!text_present(token)) return false;
    for (const unsigned char *p = (const unsigned char *)token; *p; ++p) {
        if (*p <= 0x20 || *p >= 0x7f) return false;
    }
    return true;
}

static provider_result_t send_custom_webhook(const fw_config_t *config,
                                              const char *title, const char *body)
{
    cJSON *request = cJSON_CreateObject();
    if (!request) {
        provider_result_t result = {.name = "custom_webhook", .err = ESP_ERR_NO_MEM,
                                    .status_code = 0, .error = "out of memory"};
        return result;
    }
    cJSON_AddStringToObject(request, "title", title);
    cJSON_AddStringToObject(request, "body", body);
    char authorization[sizeof(config->custom_webhook_token) + sizeof("Bearer ")] = {0};
    const char *header_value = NULL;
    if (text_present(config->custom_webhook_token)) {
        if (!safe_bearer_token(config->custom_webhook_token)) {
            cJSON_Delete(request);
            provider_result_t result = {.name = "custom_webhook", .err = ESP_ERR_INVALID_ARG,
                                        .status_code = 0, .error = "invalid Bearer token format"};
            return result;
        }
        int length = snprintf(authorization, sizeof(authorization), "Bearer %s",
                              config->custom_webhook_token);
        if (length < 0 || (size_t)length >= sizeof(authorization)) {
            memset(authorization, 0, sizeof(authorization));
            cJSON_Delete(request);
            provider_result_t result = {.name = "custom_webhook", .err = ESP_ERR_INVALID_SIZE,
                                        .status_code = 0, .error = "Bearer token is too long"};
            return result;
        }
        header_value = authorization;
    }
    provider_result_t result = send_json_provider("custom_webhook", config->custom_webhook_url,
                                                   request,
                                                   header_value ? "Authorization" : NULL,
                                                   header_value, NULL);
    memset(authorization, 0, sizeof(authorization));
    return result;
}

static provider_result_t send_pushplus(const fw_config_t *config,
                                       const char *title, const char *body)
{
    provider_result_t result = {.name = "pushplus", .err = ESP_OK, .status_code = 0};
    cJSON *request = cJSON_CreateObject();
    if (!request) {
        result.err = ESP_ERR_NO_MEM;
        result.error = "out of memory";
        return result;
    }
    cJSON_AddStringToObject(request, "token", config->pushplus_token);
    cJSON_AddStringToObject(request, "title", title);
    cJSON_AddStringToObject(request, "content", body);
    cJSON_AddStringToObject(request, "template", "txt");
    char *json = secret_json_text(request, "token");
    if (!json) {
        result.err = ESP_ERR_NO_MEM;
        result.error = "out of memory";
        return result;
    }
    response_capture_t capture = {0};
    result.err = post_json("https://www.pushplus.plus/send", json, NULL, NULL,
                           &result.status_code, &capture);
    memset(json, 0, strlen(json));
    free(json);
    classify_provider_result(&result, &capture, response_code_is_200);
    release_response_capture(&capture);
    return result;
}

static provider_result_t send_gotify(const fw_config_t *config,
                                     const char *title, const char *body)
{
    provider_result_t result = {.name = "gotify", .err = ESP_OK, .status_code = 0};
    char url[sizeof(((fw_config_t *)0)->gotify_url) + sizeof("/message")];
    if (!gotify_message_url(config->gotify_url, url, sizeof(url))) {
        result.err = ESP_ERR_INVALID_ARG;
        result.error = "Gotify URL must be an HTTPS base address";
        return result;
    }
    cJSON *request = cJSON_CreateObject();
    if (!request) {
        result.err = ESP_ERR_NO_MEM;
        result.error = "out of memory";
        return result;
    }
    cJSON_AddStringToObject(request, "title", title);
    cJSON_AddStringToObject(request, "message", body);
    cJSON_AddNumberToObject(request, "priority", 5);
    char *json = json_text(request);
    if (!json) {
        result.err = ESP_ERR_NO_MEM;
        result.error = "out of memory";
        return result;
    }
    response_capture_t capture = {.capacity = echoed_response_capacity(title, body)};
    result.err = post_json(url, json, "X-Gotify-Key", config->gotify_token,
                           &result.status_code, &capture);
    free(json);
    classify_provider_result(&result, &capture, response_gotify_message);
    release_response_capture(&capture);
    return result;
}

static provider_result_t send_telegram(const fw_config_t *config,
                                       const char *title, const char *body)
{
    provider_result_t result = {.name = "telegram", .err = ESP_OK, .status_code = 0};
    if (!telegram_token_is_url_safe(config->telegram_bot_token)) {
        result.err = ESP_ERR_INVALID_ARG;
        result.error = "invalid bot token format";
        return result;
    }
    char url[256];
    int url_length = snprintf(url, sizeof(url),
                              "https://api.telegram.org/bot%s/sendMessage",
                              config->telegram_bot_token);
    if (url_length < 0 || (size_t)url_length >= sizeof(url)) {
        memset(url, 0, sizeof(url));
        result.err = ESP_ERR_INVALID_SIZE;
        result.error = "bot token is too long";
        return result;
    }
    char message[NOTIFICATION_TITLE_MAX + NOTIFICATION_BODY_MAX + 3];
    int message_length = snprintf(message, sizeof(message), "%s\n%s", title, body);
    if (message_length < 0 || (size_t)message_length >= sizeof(message)) {
        memset(url, 0, sizeof(url));
        memset(message, 0, sizeof(message));
        result.err = ESP_ERR_INVALID_SIZE;
        result.error = "message is too long";
        return result;
    }
    cJSON *request = cJSON_CreateObject();
    if (!request) {
        memset(url, 0, sizeof(url));
        memset(message, 0, sizeof(message));
        result.err = ESP_ERR_NO_MEM;
        result.error = "out of memory";
        return result;
    }
    cJSON_AddStringToObject(request, "chat_id", config->telegram_chat_id);
    cJSON_AddStringToObject(request, "text", message);
    char *json = json_text(request);
    if (!json) {
        memset(url, 0, sizeof(url));
        memset(message, 0, sizeof(message));
        result.err = ESP_ERR_NO_MEM;
        result.error = "out of memory";
        return result;
    }
    response_capture_t capture = {.capacity = echoed_response_capacity(title, body)};
    result.err = post_json(url, json, NULL, NULL, &result.status_code, &capture);
    free(json);
    memset(url, 0, sizeof(url));
    memset(message, 0, sizeof(message));
    classify_provider_result(&result, &capture, response_ok_true);
    release_response_capture(&capture);
    return result;
}

static provider_result_t send_smtp(const fw_config_t *config,
                                   const char *title, const char *body)
{
    int smtp_code = 0;
    esp_err_t err = notification_smtp_send(config, title, body, &smtp_code);
    const char *error = NULL;
    if (err == ESP_ERR_NOT_SUPPORTED) {
        error = "SMTP supports implicit TLS on port 465 only";
    } else if (err == ESP_ERR_INVALID_ARG) {
        error = "SMTP configuration is incomplete or invalid";
    } else if (err == ESP_ERR_INVALID_SIZE) {
        error = "SMTP configuration or message exceeds supported size";
    } else if (err == ESP_ERR_TIMEOUT) {
        error = "SMTP request timed out";
    } else if (err != ESP_OK) {
        error = "SMTP delivery failed";
    }
    provider_result_t result = {
        .name = "smtp",
        .err = err,
        .status_code = smtp_code,
        .response_valid = err == ESP_OK,
        .error = error,
    };
    return result;
}

static bool add_provider_result(cJSON *array, const provider_result_t *provider)
{
    cJSON *item = cJSON_CreateObject();
    if (!item) return false;
    cJSON_AddStringToObject(item, "provider", provider->name);
    cJSON_AddBoolToObject(item, "ok", provider->err == ESP_OK && provider->response_valid);
    cJSON_AddNumberToObject(item, "status_code", provider->status_code);
    if (provider->error) cJSON_AddStringToObject(item, "error", provider->error);
    if (!cJSON_AddItemToArray(array, item)) {
        cJSON_Delete(item);
        return false;
    }
    return true;
}

esp_err_t notification_service_send(const fw_config_t *config,
                                    const char *title,
                                    const char *body,
                                    cJSON **result)
{
    if (!config || !title || !body || !result) return ESP_ERR_INVALID_ARG;
    *result = NULL;
    if (!title[0] || !body[0]) return ESP_ERR_INVALID_ARG;
    if (strlen(title) >= NOTIFICATION_TITLE_MAX || strlen(body) >= NOTIFICATION_BODY_MAX) {
        return ESP_ERR_INVALID_SIZE;
    }

    cJSON *providers = cJSON_CreateArray();
    if (!providers) return ESP_ERR_NO_MEM;
    unsigned configured = 0;
    unsigned succeeded = 0;

    if (text_present(config->smtp_host) || text_present(config->smtp_user) ||
        text_present(config->smtp_password) || text_present(config->smtp_to) ||
        (text_present(config->smtp_port) && strcmp(config->smtp_port, "465") != 0)) {
        ++configured;
        provider_result_t provider = send_smtp(config, title, body);
        if (provider.err == ESP_OK && provider.response_valid) ++succeeded;
        if (!add_provider_result(providers, &provider)) {
            cJSON_Delete(providers);
            return ESP_ERR_NO_MEM;
        }
    }
    if (text_present(config->pushplus_token)) {
        ++configured;
        provider_result_t provider = send_pushplus(config, title, body);
        if (provider.err == ESP_OK && provider.response_valid) ++succeeded;
        if (!add_provider_result(providers, &provider)) {
            cJSON_Delete(providers);
            return ESP_ERR_NO_MEM;
        }
    }
    if (text_present(config->gotify_url) && text_present(config->gotify_token)) {
        ++configured;
        provider_result_t provider = send_gotify(config, title, body);
        if (provider.err == ESP_OK && provider.response_valid) ++succeeded;
        if (!add_provider_result(providers, &provider)) {
            cJSON_Delete(providers);
            return ESP_ERR_NO_MEM;
        }
    }
    if (text_present(config->telegram_bot_token) && text_present(config->telegram_chat_id)) {
        ++configured;
        provider_result_t provider = send_telegram(config, title, body);
        if (provider.err == ESP_OK && provider.response_valid) ++succeeded;
        if (!add_provider_result(providers, &provider)) {
            cJSON_Delete(providers);
            return ESP_ERR_NO_MEM;
        }
    }
    if (text_present(config->feishu_webhook_url)) {
        ++configured;
        provider_result_t provider = send_chat_webhook("feishu", "feishu",
                                                        config->feishu_webhook_url,
                                                        config->feishu_sign_secret, false,
                                                        title, body);
        if (provider.err == ESP_OK && provider.response_valid) ++succeeded;
        if (!add_provider_result(providers, &provider)) {
            cJSON_Delete(providers);
            return ESP_ERR_NO_MEM;
        }
    }
    if (text_present(config->dingtalk_webhook_url)) {
        ++configured;
        provider_result_t provider = send_chat_webhook("dingtalk", "dingtalk",
                                                        config->dingtalk_webhook_url,
                                                        config->dingtalk_sign_secret, true,
                                                        title, body);
        if (provider.err == ESP_OK && provider.response_valid) ++succeeded;
        if (!add_provider_result(providers, &provider)) {
            cJSON_Delete(providers);
            return ESP_ERR_NO_MEM;
        }
    }
    if (text_present(config->wecom_webhook_url)) {
        ++configured;
        provider_result_t provider = send_chat_webhook("wecom", "wecom",
                                                        config->wecom_webhook_url,
                                                        NULL, false,
                                                        title, body);
        if (provider.err == ESP_OK && provider.response_valid) ++succeeded;
        if (!add_provider_result(providers, &provider)) {
            cJSON_Delete(providers);
            return ESP_ERR_NO_MEM;
        }
    }
    if (text_present(config->bark_device_key)) {
        ++configured;
        provider_result_t provider = send_bark(config, title, body);
        if (provider.err == ESP_OK && provider.response_valid) ++succeeded;
        if (!add_provider_result(providers, &provider)) {
            cJSON_Delete(providers);
            return ESP_ERR_NO_MEM;
        }
    }
    if (text_present(config->serverchan_url)) {
        ++configured;
        provider_result_t provider = send_serverchan(config, title, body);
        if (provider.err == ESP_OK && provider.response_valid) ++succeeded;
        if (!add_provider_result(providers, &provider)) {
            cJSON_Delete(providers);
            return ESP_ERR_NO_MEM;
        }
    }
    if (text_present(config->custom_webhook_url)) {
        ++configured;
        provider_result_t provider = send_custom_webhook(config, title, body);
        if (provider.err == ESP_OK && provider.response_valid) ++succeeded;
        if (!add_provider_result(providers, &provider)) {
            cJSON_Delete(providers);
            return ESP_ERR_NO_MEM;
        }
    }

    cJSON *output = cJSON_CreateObject();
    if (!output) {
        cJSON_Delete(providers);
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddNumberToObject(output, "configured", configured);
    cJSON_AddNumberToObject(output, "succeeded", succeeded);
    cJSON_AddBoolToObject(output, "sent", succeeded > 0);
    cJSON_AddItemToObject(output, "providers", providers);
    *result = output;
    ESP_LOGI(TAG, "notification test completed: configured=%u succeeded=%u", configured, succeeded);
    if (configured == 0) return ESP_ERR_NOT_FOUND;
    /* A configured provider was exercised even when all deliveries failed.
     * Keep the detailed per-provider result available to USB/LAN callers. */
    return ESP_OK;
}
