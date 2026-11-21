#include "web_server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_state.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "maintenance.h"

#define API_BODY_LIMIT 8192

static const char *TAG = "web";
static httpd_handle_t s_server;

static bool read_admin_password(httpd_req_t *request, char *buffer, size_t size)
{
    return httpd_req_get_hdr_value_len(request, "X-Admin-Password") < size &&
           httpd_req_get_hdr_value_str(request, "X-Admin-Password", buffer, size) == ESP_OK;
}

static bool recovery_client_on_device_ap(httpd_req_t *request)
{
    struct sockaddr_storage peer = {0};
    socklen_t peer_size = sizeof(peer);
    int fd = httpd_req_to_sockfd(request);
    int peer_result = getpeername(fd, (struct sockaddr *)&peer, &peer_size);
    if (peer_result != 0) {
        ESP_LOGW(TAG, "Recovery AP peer lookup failed: rc=%d", peer_result);
        return false;
    }

    uint32_t peer_addr;
    if (peer.ss_family == AF_INET) {
        const struct sockaddr_in *peer4 = (const struct sockaddr_in *)&peer;
        peer_addr = peer4->sin_addr.s_addr;
    } else if (peer.ss_family == AF_INET6) {
        const struct sockaddr_in6 *peer6 = (const struct sockaddr_in6 *)&peer;
        if (!IN6_IS_ADDR_V4MAPPED(&peer6->sin6_addr)) return false;
        memcpy(&peer_addr, &peer6->sin6_addr.s6_addr[12], sizeof(peer_addr));
    } else {
        return false;
    }

    struct sockaddr_storage local = {0};
    socklen_t local_size = sizeof(local);
    if (getsockname(fd, (struct sockaddr *)&local, &local_size) != 0) return false;
    uint32_t local_addr;
    if (local.ss_family == AF_INET) {
        local_addr = ((const struct sockaddr_in *)&local)->sin_addr.s_addr;
    } else if (local.ss_family == AF_INET6) {
        const struct sockaddr_in6 *local6 = (const struct sockaddr_in6 *)&local;
        if (!IN6_IS_ADDR_V4MAPPED(&local6->sin6_addr)) return false;
        memcpy(&local_addr, &local6->sin6_addr.s6_addr[12], sizeof(local_addr));
    } else {
        return false;
    }
    if (ntohl(local_addr) != 0xC0A80401u) return false;
    uint32_t peer_host = ntohl(peer_addr);
    bool on_device_ap = (peer_host & 0xFFFFFF00u) == 0xC0A80400u;
    ESP_LOGD(TAG, "Recovery AP peer=%08lx allowed=%d",
             (unsigned long)peer_host, on_device_ap);
    return on_device_ap;
}

static esp_err_t send_json(httpd_req_t *request, cJSON *json)
{
    if (!json) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    char *body = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!body) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "serialization failed");
    httpd_resp_set_type(request, "application/json; charset=utf-8");
    esp_err_t err = httpd_resp_send(request, body, HTTPD_RESP_USE_STRLEN);
    free(body);
    return err;
}

static char *read_request_body(httpd_req_t *request, size_t limit)
{
    if (request->content_len == 0 || request->content_len > limit) return NULL;
    char *body = calloc(1, request->content_len + 1);
    if (!body) return NULL;
    size_t received = 0;
    while (received < request->content_len) {
        int count = httpd_req_recv(request, body + received, request->content_len - received);
        if (count == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (count <= 0) {
            free(body);
            return NULL;
        }
        received += (size_t)count;
    }
    return body;
}

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");
extern const char style_css_start[] asm("_binary_style_css_start");
extern const char style_css_end[] asm("_binary_style_css_end");
extern const char app_js_start[] asm("_binary_app_js_start");
extern const char app_js_end[] asm("_binary_app_js_end");

static esp_err_t asset_handler(httpd_req_t *request)
{
    const char *start;
    const char *end;
    const char *content_type;
    if (strcmp(request->uri, "/") == 0) {
        start = index_html_start;
        end = index_html_end;
        content_type = "text/html; charset=utf-8";
    } else if (strcmp(request->uri, "/style.css") == 0) {
        start = style_css_start;
        end = style_css_end;
        content_type = "text/css; charset=utf-8";
    } else if (strcmp(request->uri, "/app.js") == 0) {
        start = app_js_start;
        end = app_js_end;
        content_type = "application/javascript; charset=utf-8";
    } else {
        return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "asset not found");
    }
    httpd_resp_set_type(request, content_type);
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, start, end - start);
}

static esp_err_t maintenance_handler(httpd_req_t *request)
{
    char *body = read_request_body(request, API_BODY_LIMIT);
    if (!body) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "invalid request body");
    cJSON *input = cJSON_Parse(body);
    free(body);
    if (!input) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "invalid JSON");
    char supplied[96];
    const char *password = read_admin_password(request, supplied, sizeof(supplied)) ? supplied : NULL;
    bool permitted;
    cJSON *response = maintenance_handle_web_json(input, password,
        recovery_client_on_device_ap(request), &permitted);
    cJSON_Delete(input);
    if (!permitted) {
        return httpd_resp_send_err(request, HTTPD_401_UNAUTHORIZED, "administrator password required");
    }
    return send_json(request, response);
}

static esp_err_t ota_handler(httpd_req_t *request)
{
    char supplied[96];
    if (!read_admin_password(request, supplied, sizeof(supplied)) ||
        !maintenance_admin_password_matches(supplied)) {
        return httpd_resp_send_err(request, HTTPD_401_UNAUTHORIZED, "administrator password required");
    }
    if (request->content_len < 4096 || request->content_len > 0x140000) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "firmware image size is invalid");
    }
    const esp_partition_t *update_partition = esp_ota_get_next_update_partition(NULL);
    if (!update_partition || request->content_len > update_partition->size) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "firmware image does not fit update slot");
    }
    esp_ota_handle_t handle;
    esp_err_t err = esp_ota_begin(update_partition, request->content_len, &handle);
    if (err != ESP_OK) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "cannot begin OTA write");

    uint8_t buffer[1024];
    size_t remaining = request->content_len;
    while (remaining) {
        size_t chunk = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        int count = httpd_req_recv(request, (char *)buffer, chunk);
        if (count == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (count <= 0) {
            esp_ota_abort(handle);
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "firmware transfer interrupted");
        }
        err = esp_ota_write(handle, buffer, (size_t)count);
        if (err != ESP_OK) {
            esp_ota_abort(handle);
            return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "firmware write failed");
        }
        remaining -= (size_t)count;
    }
    err = esp_ota_end(handle);
    if (err != ESP_OK) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "firmware image validation failed");
    err = esp_ota_set_boot_partition(update_partition);
    if (err != ESP_OK) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "cannot select update image");

    httpd_resp_set_type(request, "application/json");
    httpd_resp_sendstr(request, "{\"ok\":true,\"rebooting\":true}");
    ESP_LOGI(TAG, "OTA image verified; restarting into update slot");
    vTaskDelay(pdMS_TO_TICKS(700));
    esp_restart();
    return ESP_OK;
}

esp_err_t web_server_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 8;
    config.stack_size = 7168;
    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) return err;

    httpd_uri_t index = {.uri = "/", .method = HTTP_GET, .handler = asset_handler};
    httpd_uri_t style = {.uri = "/style.css", .method = HTTP_GET, .handler = asset_handler};
    httpd_uri_t script = {.uri = "/app.js", .method = HTTP_GET, .handler = asset_handler};
    httpd_uri_t api = {.uri = "/api/maintenance", .method = HTTP_POST, .handler = maintenance_handler};
    httpd_uri_t ota = {.uri = "/api/ota", .method = HTTP_POST, .handler = ota_handler};
    if ((err = httpd_register_uri_handler(s_server, &index)) != ESP_OK ||
        (err = httpd_register_uri_handler(s_server, &style)) != ESP_OK ||
        (err = httpd_register_uri_handler(s_server, &script)) != ESP_OK ||
        (err = httpd_register_uri_handler(s_server, &api)) != ESP_OK ||
        (err = httpd_register_uri_handler(s_server, &ota)) != ESP_OK) {
        httpd_stop(s_server);
        s_server = NULL;
        return err;
    }
    ESP_LOGI(TAG, "Configuration page ready at http://192.168.4.1/");
    return ESP_OK;
}
