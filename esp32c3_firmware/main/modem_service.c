#include "modem_service.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "app_state.h"
#include "maintenance.h"
#include "modem_protocol.h"
#include "monitor_client.h"
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_modem_api.h"
#include "esp_modem_c_api_types.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "nvs.h"

static const char *TAG = "ml307";
static atomic_bool s_available;
static atomic_bool s_data_connected;

#if CONFIG_FW_MODEM_UART_NUM >= 0 && CONFIG_FW_MODEM_TX_GPIO >= 0 && CONFIG_FW_MODEM_RX_GPIO >= 0
static esp_modem_dce_t *s_dce;
static esp_netif_t *s_ppp;
static QueueHandle_t s_sms_indices;
static char s_response[ESP_MODEM_C_API_STR_BUF_SIZE];
static char s_variant[16];
static bool s_use_data;
static int64_t s_last_call_at;
static char s_last_call[24];
static modem_sms_limiter_t s_limiter;
static bool s_sms_limiter_ready;
typedef struct {
    uint16_t reference;
    uint8_t total;
    uint8_t mask;
    int64_t expires;
    char sender[24];
    char parts[8][512];
} multipart_t;
static multipart_t s_multipart[2];

static esp_err_t at(const char *command, unsigned timeout)
{
    memset(s_response, 0, sizeof(s_response));
    return esp_modem_at(s_dce, command, s_response, timeout);
}

static esp_err_t urc(uint8_t *data, size_t length)
{
    /* esp_modem may call back with accumulated command data. Deduplicate CLIP and mailbox indexes. */
    char line[256];
    size_t pos = 0;
    while (pos < length) {
        size_t end = pos;
        while (end < length && data[end] != '\n') ++end;
        size_t count = end - pos;
        if (count && count < sizeof(line)) {
            memcpy(line, data + pos, count); line[count] = 0;
            char *clip = strstr(line, "+CLIP:");
            char *index = strstr(line, "+CMTI:");
            if (clip) {
                char phone[24] = {0};
                if (sscanf(clip, "+CLIP: \"%23[+0123456789]\"", phone) == 1) {
                    int64_t now = esp_timer_get_time() / 1000000;
                    if (strcmp(phone, s_last_call) != 0 || now - s_last_call_at > 45) {
                        monitor_client_publish("call.incoming", "来电提醒", phone);
                        snprintf(s_last_call, sizeof(s_last_call), "%s", phone); s_last_call_at = now;
                    }
                }
            }
            if (index) {
                int slot = -1;
                if (sscanf(index, "+CMTI: \"SM\",%d", &slot) == 1 && slot >= 0 && slot <= 65535)
                    xQueueSend(s_sms_indices, &slot, 0);
            }
        }
        pos = end + 1;
    }
    return ESP_OK;
}

static void ip_event(void *arg, esp_event_base_t base, int32_t event, void *data)
{
    (void)arg; (void)base;
    if (event == IP_EVENT_PPP_GOT_IP) {
        const ip_event_got_ip_t *got = data;
        if (got->esp_netif == s_ppp) atomic_store(&s_data_connected, true);
    } else if (event == IP_EVENT_PPP_LOST_IP) atomic_store(&s_data_connected, false);
}

static bool reserve_sms(void)
{
    time_t now; time(&now);
    int64_t uptime = esp_timer_get_time() / 1000000;
    if (!s_sms_limiter_ready || now < 1700000000 || uptime < 0) return false;
    modem_sms_limiter_t next = s_limiter;
    if (!modem_sms_reserve(&next, (uint64_t)now, (uint64_t)uptime)) return false;
    nvs_handle_t handle;
    if (nvs_open("sms_limit", NVS_READWRITE, &handle) != ESP_OK) return false;
    esp_err_t err = nvs_set_blob(handle, "attempts", next.sent_at, sizeof(next.sent_at));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) return false;
    s_limiter = next; return true;
}

static bool load_sms_limiter(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("sms_limit", NVS_READWRITE, &handle);
    if (err != ESP_OK) return false;

    memset(&s_limiter, 0, sizeof(s_limiter));
    size_t length = sizeof(s_limiter.sent_at);
    err = nvs_get_blob(handle, "attempts", s_limiter.sent_at, &length);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = nvs_set_blob(handle, "attempts", s_limiter.sent_at, sizeof(s_limiter.sent_at));
        if (err == ESP_OK) err = nvs_commit(handle);
    } else if (err == ESP_OK && length != sizeof(s_limiter.sent_at)) {
        err = ESP_ERR_INVALID_SIZE;
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        memset(&s_limiter, 0, sizeof(s_limiter));
        return false;
    }
    bool empty_seen = false;
    for (size_t i = 0; i < 10; ++i) {
        uint64_t sent_at = s_limiter.sent_at[i];
        if (!sent_at) { empty_seen = true; continue; }
        if (empty_seen || sent_at < 1700000000 ||
            (i && sent_at < s_limiter.sent_at[i - 1])) {
            memset(&s_limiter, 0, sizeof(s_limiter));
            return false;
        }
        ++s_limiter.count;
    }
    return true;
}

static esp_err_t send_sms(const char *phone, const char *message)
{
    char pdu[400]; unsigned length;
    if (!modem_encode_submit_pdu(phone, message, pdu, sizeof(pdu), &length)) return ESP_ERR_INVALID_ARG;
    char command[32]; snprintf(command, sizeof(command), "AT+CMGS=%u\r", length);
    esp_err_t err = esp_modem_at_raw(s_dce, command, s_response, ">", "ERROR", 5000);
    if (err == ESP_OK) {
        size_t bytes = strlen(pdu); pdu[bytes++] = 0x1a; pdu[bytes] = 0;
        err = esp_modem_at_raw(s_dce, pdu, s_response, "+CMGS:", "ERROR", 60000);
    }
    memset(pdu, 0, sizeof(pdu)); memset(s_response, 0, sizeof(s_response)); return err;
}

static bool complete_sms(modem_sms_t *sms)
{
    if (!sms->concat_total || sms->concat_total == 1) return true;
    multipart_t *buffer = NULL;
    int64_t now = esp_timer_get_time() / 1000000;
    for (unsigned i = 0; i < 2; ++i) {
        multipart_t *candidate = &s_multipart[i];
        if (candidate->expires < now) memset(candidate, 0, sizeof(*candidate));
        if (candidate->total && candidate->reference == sms->concat_ref &&
            candidate->total == sms->concat_total && strcmp(candidate->sender, sms->sender) == 0) { buffer = candidate; break; }
    }
    if (!buffer) for (unsigned i = 0; i < 2; ++i) if (!s_multipart[i].total) { buffer = &s_multipart[i]; break; }
    size_t part_length = strlen(sms->body);
    if (!buffer || part_length >= sizeof(buffer->parts[0])) return false;
    buffer->reference = sms->concat_ref; buffer->total = sms->concat_total; buffer->expires = now + 600;
    snprintf(buffer->sender, sizeof(buffer->sender), "%s", sms->sender);
    unsigned slot = sms->concat_part - 1;
    memcpy(buffer->parts[slot], sms->body, part_length + 1);
    buffer->mask |= 1u << slot;
    if (buffer->mask != (1u << buffer->total) - 1u) return false;
    size_t used = 0;
    for (unsigned i = 0; i < buffer->total; ++i) {
        size_t count = strlen(buffer->parts[i]);
        if (used + count >= sizeof(sms->body)) { memset(buffer, 0, sizeof(*buffer)); return false; }
        memcpy(sms->body + used, buffer->parts[i], count); used += count;
    }
    sms->body[used] = 0; memset(buffer, 0, sizeof(*buffer)); return true;
}

static void receive_sms(int slot)
{
    char command[32]; snprintf(command, sizeof(command), "AT+CMGR=%d", slot);
    if (at(command, 5000) != ESP_OK) return;
    char *header = strstr(s_response, "+CMGR:");
    char *pdu = header ? strchr(header, '\n') : NULL;
    if (!pdu) return;
    while (*pdu == '\r' || *pdu == '\n') ++pdu;
    char *end = strpbrk(pdu, "\r\n"); if (end) *end = 0;
    modem_sms_t *sms = calloc(1, sizeof(*sms));
    if (!sms) return;
    bool decoded = modem_decode_deliver_pdu(pdu, sms);
    memset(s_response, 0, sizeof(s_response));
    if (!decoded) { free(sms); return; } /* Preserve unsupported messages for diagnosis. */
    bool complete = complete_sms(sms);
    snprintf(command, sizeof(command), "AT+CMGD=%d", slot);
    at(command, 5000);
    if (!complete) { memset(sms, 0, sizeof(*sms)); free(sms); return; }
    char *body = malloc(strlen(sms->body) + sizeof(sms->sender) + 16);
    if (body) {
        sprintf(body, "发件人：%s\n%s", sms->sender, sms->body);
        bool queued = monitor_client_publish("sms.received", "短信提醒", body);
        if (!queued) ESP_LOGW(TAG, "SMS alert could not be queued; continuing authorized command handling");
        memset(body, 0, strlen(body)); free(body);
    }
    fw_config_t *config = malloc(sizeof(*config));
    if (config) {
        maintenance_config_snapshot(config);
        bool authorized = modem_phone_equal(sms->sender, config->admin_phone);
        memset(config, 0, sizeof(*config)); free(config);
        if (authorized && (strcmp(sms->body, "SMS:get ip") == 0 || strcmp(sms->body, "SMS:reset") == 0 || strcmp(sms->body, "SMS:factory reset") == 0)) {
            if (reserve_sms()) {
                char reply[71] = {0}; bool reboot = false;
                esp_err_t err = maintenance_sms_command(sms->sender, sms->body, reply, sizeof(reply), &reboot);
                if (err == ESP_OK) {
                    err = send_sms(sms->sender, reply);
                    monitor_client_publish("sms.command", "管理员短信命令", err == ESP_OK ? "管理员命令已执行，回复短信已受理。" : "管理员命令已执行，回复短信发送失败。");
                    if (reboot) app_request_reboot();
                }
            } else monitor_client_publish("sms.rate_limited", "短信发送受限", "管理员命令未执行：短信发送限额、时钟或持久化检查未通过。");
        }
    }
    memset(sms, 0, sizeof(*sms)); free(sms);
}

static void poll_unread(void)
{
    if (at("AT+CMGL=0", 5000) != ESP_OK) return;
    /* Keep an index list before receiving; the shared AT output is reused. */
    int slots[16], count = 0;
    char *pos = s_response;
    while (count < 16 && (pos = strstr(pos, "+CMGL:"))) {
        if (sscanf(pos, "+CMGL: %d", &slots[count]) == 1) ++count;
        ++pos;
    }
    for (int i=0; i<count; ++i) receive_sms(slots[i]);
}

static void modem_task(void *arg)
{
    (void)arg;
    int64_t next_poll = 0, next_data_retry = 0;
    while (true) {
        int64_t now = esp_timer_get_time() / 1000000;
        if (s_use_data && !atomic_load(&s_data_connected) && now >= next_data_retry) {
            esp_err_t err = esp_modem_set_mode(s_dce, ESP_MODEM_MODE_CMUX);
            if (err != ESP_OK) ESP_LOGW(TAG, "CMUX/PPP connection attempt failed; retaining command/USB maintenance");
            next_data_retry = now + 60;
        }
        int slot;
        if (xQueueReceive(s_sms_indices, &slot, pdMS_TO_TICKS(1000)) == pdTRUE) receive_sms(slot);
        if (now >= next_poll) { poll_unread(); next_poll = now + 60; }
    }
}
#endif

esp_err_t modem_service_start(void)
{
#if CONFIG_FW_MODEM_UART_NUM >= 0 && CONFIG_FW_MODEM_TX_GPIO >= 0 && CONFIG_FW_MODEM_RX_GPIO >= 0
    if (s_dce) return ESP_OK;
    s_sms_indices = xQueueCreate(24, sizeof(int));
    if (!s_sms_indices) return ESP_ERR_NO_MEM;
    esp_modem_dte_config_t dte = ESP_MODEM_DTE_DEFAULT_CONFIG();
    dte.uart_config.port_num = CONFIG_FW_MODEM_UART_NUM;
    dte.uart_config.tx_io_num = CONFIG_FW_MODEM_TX_GPIO;
    dte.uart_config.rx_io_num = CONFIG_FW_MODEM_RX_GPIO;
    dte.uart_config.rts_io_num = UART_PIN_NO_CHANGE;
    dte.uart_config.cts_io_num = UART_PIN_NO_CHANGE;
    dte.uart_config.baud_rate = CONFIG_FW_MODEM_BAUD;
    dte.dte_buffer_size = 2048;
    fw_config_t *config = malloc(sizeof(*config));
    if (!config) return ESP_ERR_NO_MEM;
    maintenance_config_snapshot(config);
    s_use_data = strcmp(config->mode, "wifi") != 0;
    esp_modem_dce_config_t dce = ESP_MODEM_DCE_DEFAULT_CONFIG(config->cellular_apn);
    esp_netif_inherent_config_t base = ESP_NETIF_INHERENT_DEFAULT_PPP();
    base.route_prio = 30; /* STA priority 100 wins in MIX mode; AP never becomes the uplink. */
    esp_netif_config_t netif = {.base = &base, .stack = ESP_NETIF_NETSTACK_DEFAULT_PPP};
    s_ppp = esp_netif_new(&netif);
    s_dce = s_ppp ? esp_modem_new_dev(ESP_MODEM_DCE_GENERIC, &dte, &dce, s_ppp) : NULL;
    memset(config, 0, sizeof(*config)); free(config);
    if (!s_dce) return ESP_FAIL;
    esp_err_t err = ESP_FAIL;
    for (unsigned i=0; i<5 && err!=ESP_OK; ++i) {
        err = esp_modem_sync(s_dce);
        if (err != ESP_OK) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (err != ESP_OK || at("ATI", 3000) != ESP_OK) return ESP_FAIL;
    if (strstr(s_response, "ML307A")) snprintf(s_variant, sizeof(s_variant), "ML307A");
    else if (strstr(s_response, "ML307C")) snprintf(s_variant, sizeof(s_variant), "ML307C");
    else { ESP_LOGE(TAG, "Unexpected modem model; leaving data/control disabled"); return ESP_ERR_NOT_SUPPORTED; }
    const char *commands[] = {"ATE0", "AT+CMEE=2", "AT+CLIP=1", "AT+CMGF=0", "AT+CPMS=\"SM\",\"SM\",\"SM\"", "AT+CNMI=2,1,0,0,0"};
    for (unsigned i=0; i<sizeof(commands)/sizeof(commands[0]); ++i)
        if (at(commands[i], 5000) != ESP_OK) return ESP_FAIL;
    bool pin_ready = false;
    if (esp_modem_read_pin(s_dce, &pin_ready) != ESP_OK || !pin_ready) return ESP_ERR_INVALID_STATE;
    s_sms_limiter_ready = load_sms_limiter();
    if (!s_sms_limiter_ready) ESP_LOGE(TAG, "SMS limiter NVS is unavailable or invalid; administrator SMS replies are disabled");
    esp_modem_set_urc(s_dce, urc);
    esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, ip_event, NULL);
    if (xTaskCreate(modem_task, "ml307", 12288, NULL, 4, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    atomic_store(&s_available, true);
    ESP_LOGI(TAG, "%s control channel ready; hardware acceptance still required for CMUX/PPP", s_variant);
    return ESP_OK;
#else
    ESP_LOGW(TAG, "Modem disabled: UART pins must be verified for the connected ML307A/C board");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

bool modem_service_available(void) { return atomic_load(&s_available); }
bool modem_service_data_connected(void) { return atomic_load(&s_data_connected); }
