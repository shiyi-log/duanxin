#include "notification_smtp.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_tls.h"
#include "esp_tls_errors.h"
#include "esp_timer.h"
#include "lwip/sockets.h"

#define SMTP_TIMEOUT_MS 10000
#define SMTP_TRANSACTION_TIMEOUT_MS 45000
#define SMTP_LINE_MAX 512
#define SMTP_RX_SIZE 256
#define SMTP_RESPONSE_LINES_MAX 16
#define SMTP_TITLE_MAX 128
#define SMTP_BODY_MAX 1024
#define SMTP_AUTH_ENCODED_MAX 160
#define SMTP_SUBJECT_CHUNK_MAX 42

typedef struct {
    esp_tls_t *tls;
    int socket_fd;
    int64_t deadline_us;
    uint8_t rx[SMTP_RX_SIZE];
    size_t rx_offset;
    size_t rx_length;
} smtp_connection_t;

static bool text_present(const char *text)
{
    return text && text[0] != '\0';
}

static bool valid_host(const char *host)
{
    if (!text_present(host)) return false;
    size_t length = strnlen(host, sizeof(((fw_config_t *)0)->smtp_host));
    if (length == 0 || length >= sizeof(((fw_config_t *)0)->smtp_host) ||
        host[0] == '.' || host[length - 1] == '.') return false;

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

static bool valid_email_address(const char *address, size_t capacity)
{
    if (!text_present(address)) return false;
    size_t length = strnlen(address, capacity);
    if (length == 0 || length >= capacity) return false;
    const char *at = NULL;
    for (size_t i = 0; i < length; ++i) {
        unsigned char ch = (unsigned char)address[i];
        if (ch == '@') {
            if (at || i == 0 || i + 1 == length) return false;
            at = address + i;
        } else if (ch < 33 || ch > 126 || ch == '<' || ch == '>' || ch == '"' ||
                   ch == '\\' || ch == ',' || ch == ';' || ch == ':') {
            return false;
        }
    }
    if (!at || at == address || at + 1 == address + length) return false;
    return true;
}

static esp_err_t wait_socket(smtp_connection_t *connection, bool writing, int64_t deadline_us)
{
    if (connection->deadline_us && deadline_us > connection->deadline_us) {
        deadline_us = connection->deadline_us;
    }
    while (esp_timer_get_time() < deadline_us) {
        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(connection->socket_fd, &ready);
        struct timeval timeout = {.tv_sec = 0, .tv_usec = 200000};
        int result = select(connection->socket_fd + 1,
                            writing ? NULL : &ready,
                            writing ? &ready : NULL,
                            NULL,
                            &timeout);
        if (result > 0) return ESP_OK;
        if (result < 0 && errno != EINTR) return ESP_FAIL;
    }
    return ESP_ERR_TIMEOUT;
}

static int tls_read_some(smtp_connection_t *connection, void *buffer, size_t size)
{
    int64_t deadline_us = esp_timer_get_time() + (int64_t)SMTP_TIMEOUT_MS * 1000;
    if (connection->deadline_us && deadline_us > connection->deadline_us) {
        deadline_us = connection->deadline_us;
    }
    while (esp_timer_get_time() < deadline_us) {
        int result = esp_tls_conn_read(connection->tls, buffer, (int)size);
        if (result > 0) return result;
        if (result == ESP_TLS_ERR_SSL_WANT_READ || result == ESP_TLS_ERR_SSL_WANT_WRITE) {
            esp_err_t wait_err = wait_socket(connection,
                                             result == ESP_TLS_ERR_SSL_WANT_WRITE,
                                             deadline_us);
            if (wait_err != ESP_OK) return -1;
            continue;
        }
        return -1;
    }
    return -1;
}

static esp_err_t tls_write_all(smtp_connection_t *connection, const void *data, size_t length)
{
    const uint8_t *bytes = data;
    size_t offset = 0;
    int64_t deadline_us = esp_timer_get_time() + (int64_t)SMTP_TIMEOUT_MS * 1000;
    if (connection->deadline_us && deadline_us > connection->deadline_us) {
        deadline_us = connection->deadline_us;
    }
    while (offset < length && esp_timer_get_time() < deadline_us) {
        int result = esp_tls_conn_write(connection->tls, bytes + offset,
                                        (int)(length - offset));
        if (result > 0) {
            offset += (size_t)result;
            continue;
        }
        if (result == ESP_TLS_ERR_SSL_WANT_READ || result == ESP_TLS_ERR_SSL_WANT_WRITE) {
            esp_err_t wait_err = wait_socket(connection,
                                             result == ESP_TLS_ERR_SSL_WANT_WRITE,
                                             deadline_us);
            if (wait_err != ESP_OK) return wait_err;
            continue;
        }
        return ESP_FAIL;
    }
    return offset == length ? ESP_OK : ESP_ERR_TIMEOUT;
}

static int read_byte(smtp_connection_t *connection)
{
    if (connection->rx_offset == connection->rx_length) {
        int length = tls_read_some(connection, connection->rx, sizeof(connection->rx));
        if (length <= 0) return -1;
        connection->rx_offset = 0;
        connection->rx_length = (size_t)length;
    }
    return connection->rx[connection->rx_offset++];
}

static esp_err_t read_line(smtp_connection_t *connection, char *line, size_t capacity)
{
    if (!line || capacity < 2) return ESP_ERR_INVALID_ARG;
    size_t length = 0;
    while (length + 1 < capacity) {
        int ch = read_byte(connection);
        if (ch < 0) return ESP_FAIL;
        if (ch == '\n') {
            if (length && line[length - 1] == '\r') --length;
            line[length] = '\0';
            return length ? ESP_OK : ESP_FAIL;
        }
        line[length++] = (char)ch;
    }
    return ESP_ERR_INVALID_SIZE;
}

static esp_err_t read_response(smtp_connection_t *connection, int *smtp_code)
{
    char line[SMTP_LINE_MAX];
    int response_code = 0;
    for (size_t count = 0; count < SMTP_RESPONSE_LINES_MAX; ++count) {
        esp_err_t err = read_line(connection, line, sizeof(line));
        if (err != ESP_OK) return err;
        size_t length = strlen(line);
        if (length < 4 || line[0] < '0' || line[0] > '9' ||
            line[1] < '0' || line[1] > '9' || line[2] < '0' || line[2] > '9' ||
            (line[3] != '-' && line[3] != ' ')) {
            return ESP_FAIL;
        }
        int code = (line[0] - '0') * 100 + (line[1] - '0') * 10 + (line[2] - '0');
        if (response_code && response_code != code) return ESP_FAIL;
        response_code = code;
        if (line[3] == ' ') {
            if (smtp_code) *smtp_code = response_code;
            return ESP_OK;
        }
    }
    return ESP_ERR_INVALID_SIZE;
}

static esp_err_t expect_response(smtp_connection_t *connection, int expected,
                                 int *smtp_code)
{
    int code = 0;
    esp_err_t err = read_response(connection, &code);
    if (smtp_code) *smtp_code = code;
    if (err != ESP_OK) return err;
    return code == expected ? ESP_OK : ESP_FAIL;
}

static esp_err_t send_command(smtp_connection_t *connection, const char *command,
                              int expected, int *smtp_code)
{
    esp_err_t err = tls_write_all(connection, command, strlen(command));
    if (err == ESP_OK) err = tls_write_all(connection, "\r\n", 2);
    if (err == ESP_OK) err = expect_response(connection, expected, smtp_code);
    return err;
}

static size_t base64_encode(const uint8_t *input, size_t input_length,
                            char *output, size_t output_capacity)
{
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t output_length = ((input_length + 2) / 3) * 4;
    if (!output || output_capacity <= output_length) return 0;
    size_t in = 0;
    size_t out = 0;
    while (in < input_length) {
        uint32_t a = input[in++];
        bool have_b = in < input_length;
        uint32_t b = have_b ? input[in++] : 0;
        bool have_c = in < input_length;
        uint32_t c = have_c ? input[in++] : 0;
        uint32_t triple = (a << 16) | (b << 8) | c;
        output[out++] = alphabet[(triple >> 18) & 0x3f];
        output[out++] = alphabet[(triple >> 12) & 0x3f];
        output[out++] = have_b ? alphabet[(triple >> 6) & 0x3f] : '=';
        output[out++] = have_c ? alphabet[triple & 0x3f] : '=';
    }
    output[out] = '\0';
    return out;
}

static esp_err_t send_auth_value(smtp_connection_t *connection, const char *value,
                                 int expected, int *smtp_code)
{
    char encoded[SMTP_AUTH_ENCODED_MAX];
    size_t value_length = strlen(value);
    size_t encoded_length = base64_encode((const uint8_t *)value, value_length,
                                          encoded, sizeof(encoded));
    esp_err_t err = encoded_length ? send_command(connection, encoded, expected, smtp_code)
                                   : ESP_ERR_INVALID_SIZE;
    memset(encoded, 0, sizeof(encoded));
    return err;
}

static size_t utf8_character_length(const uint8_t *text, size_t remaining)
{
    uint8_t lead = text[0];
    if (lead < 0x80) return 1;
    if (lead >= 0xc2 && lead <= 0xdf) {
        return remaining >= 2 && text[1] >= 0x80 && text[1] <= 0xbf ? 2 : 0;
    }
    if (lead >= 0xe0 && lead <= 0xef) {
        if (remaining < 3 || text[2] < 0x80 || text[2] > 0xbf) return 0;
        if ((lead == 0xe0 && (text[1] < 0xa0 || text[1] > 0xbf)) ||
            (lead == 0xed && (text[1] < 0x80 || text[1] > 0x9f)) ||
            (lead != 0xe0 && lead != 0xed && (text[1] < 0x80 || text[1] > 0xbf))) return 0;
        return 3;
    }
    if (lead >= 0xf0 && lead <= 0xf4) {
        if (remaining < 4 || text[2] < 0x80 || text[2] > 0xbf ||
            text[3] < 0x80 || text[3] > 0xbf) return 0;
        if ((lead == 0xf0 && (text[1] < 0x90 || text[1] > 0xbf)) ||
            (lead == 0xf4 && (text[1] < 0x80 || text[1] > 0x8f)) ||
            (lead != 0xf0 && lead != 0xf4 && (text[1] < 0x80 || text[1] > 0xbf))) return 0;
        return 4;
    }
    return 0;
}

static bool valid_utf8(const char *text, size_t length)
{
    const uint8_t *bytes = (const uint8_t *)text;
    size_t offset = 0;
    while (offset < length) {
        size_t character_length = utf8_character_length(bytes + offset, length - offset);
        if (!character_length) return false;
        offset += character_length;
    }
    return true;
}

static esp_err_t send_subject(smtp_connection_t *connection, const char *title)
{
    const uint8_t *text = (const uint8_t *)title;
    size_t length = strlen(title);
    size_t offset = 0;
    esp_err_t err = tls_write_all(connection, "Subject: ", sizeof("Subject: ") - 1);
    bool first = true;
    while (err == ESP_OK && offset < length) {
        size_t chunk_length = 0;
        while (offset + chunk_length < length) {
            size_t char_length = utf8_character_length(text + offset + chunk_length,
                                                       length - offset - chunk_length);
            if (!char_length) return ESP_ERR_INVALID_ARG;
            if (chunk_length + char_length > SMTP_SUBJECT_CHUNK_MAX) break;
            chunk_length += char_length;
        }
        if (!chunk_length) return ESP_ERR_INVALID_ARG;

        char encoded[SMTP_SUBJECT_CHUNK_MAX * 2];
        size_t encoded_length = base64_encode(text + offset, chunk_length,
                                              encoded, sizeof(encoded));
        if (!encoded_length) return ESP_ERR_INVALID_SIZE;
        if (!first) err = tls_write_all(connection, "\r\n ", 3);
        if (err == ESP_OK) err = tls_write_all(connection, "=?UTF-8?B?", 10);
        if (err == ESP_OK) err = tls_write_all(connection, encoded, encoded_length);
        if (err == ESP_OK) err = tls_write_all(connection, "?=", 2);
        memset(encoded, 0, sizeof(encoded));
        offset += chunk_length;
        first = false;
    }
    if (err == ESP_OK) err = tls_write_all(connection, "\r\n", 2);
    return err;
}

static esp_err_t send_body_base64(smtp_connection_t *connection, const char *body)
{
    size_t length = strlen(body);
    size_t offset = 0;
    char encoded[77];
    while (offset < length) {
        size_t chunk_length = length - offset;
        if (chunk_length > 57) chunk_length = 57;
        size_t encoded_length = base64_encode((const uint8_t *)body + offset,
                                              chunk_length, encoded, sizeof(encoded));
        if (!encoded_length) return ESP_ERR_INVALID_SIZE;
        esp_err_t err = tls_write_all(connection, encoded, encoded_length);
        if (err == ESP_OK) err = tls_write_all(connection, "\r\n", 2);
        if (err != ESP_OK) {
            memset(encoded, 0, sizeof(encoded));
            return err;
        }
        offset += chunk_length;
    }
    memset(encoded, 0, sizeof(encoded));
    return ESP_OK;
}

static esp_err_t send_message(smtp_connection_t *connection, const fw_config_t *config,
                              const char *title, const char *body, int *smtp_code)
{
    char command[SMTP_LINE_MAX];
    int written = snprintf(command, sizeof(command), "MAIL FROM:<%s>", config->smtp_user);
    if (written < 0 || (size_t)written >= sizeof(command)) return ESP_ERR_INVALID_SIZE;
    esp_err_t err = send_command(connection, command, 250, smtp_code);
    memset(command, 0, sizeof(command));

    if (err == ESP_OK) {
        written = snprintf(command, sizeof(command), "RCPT TO:<%s>", config->smtp_to);
        if (written < 0 || (size_t)written >= sizeof(command)) return ESP_ERR_INVALID_SIZE;
        err = send_command(connection, command, 250, smtp_code);
        if (err == ESP_FAIL && smtp_code && (*smtp_code == 251 || *smtp_code == 252)) {
            err = ESP_OK;
        }
        memset(command, 0, sizeof(command));
    }
    if (err == ESP_OK) err = send_command(connection, "DATA", 354, smtp_code);
    if (err != ESP_OK) return err;

    char header[SMTP_LINE_MAX];
    written = snprintf(header, sizeof(header), "From: <%s>\r\nTo: <%s>\r\n",
                       config->smtp_user, config->smtp_to);
    if (written < 0 || (size_t)written >= sizeof(header)) return ESP_ERR_INVALID_SIZE;
    err = tls_write_all(connection, header, (size_t)written);
    memset(header, 0, sizeof(header));
    if (err == ESP_OK) err = send_subject(connection, title);
    static const char content_headers[] =
        "MIME-Version: 1.0\r\n"
        "Content-Type: text/plain; charset=UTF-8\r\n"
        "Content-Transfer-Encoding: base64\r\n"
        "\r\n";
    if (err == ESP_OK) err = tls_write_all(connection, content_headers,
                                           sizeof(content_headers) - 1);
    if (err == ESP_OK) err = send_body_base64(connection, body);
    if (err == ESP_OK) err = tls_write_all(connection, ".\r\n", 3);
    if (err == ESP_OK) err = expect_response(connection, 250, smtp_code);
    return err;
}

esp_err_t notification_smtp_send(const fw_config_t *config,
                                 const char *title,
                                 const char *body,
                                 int *smtp_code)
{
    if (smtp_code) *smtp_code = 0;
    if (!config || !title || !body || !smtp_code) return ESP_ERR_INVALID_ARG;
    size_t title_length = strnlen(title, SMTP_TITLE_MAX);
    size_t body_length = strnlen(body, SMTP_BODY_MAX);
    if (title_length == 0 || title_length >= SMTP_TITLE_MAX ||
        body_length == 0 || body_length >= SMTP_BODY_MAX) return ESP_ERR_INVALID_SIZE;
    if (!valid_utf8(title, title_length) || !valid_utf8(body, body_length)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!valid_host(config->smtp_host) ||
        !valid_email_address(config->smtp_user, sizeof(config->smtp_user)) ||
        !valid_email_address(config->smtp_to, sizeof(config->smtp_to)) ||
        !text_present(config->smtp_password) ||
        strnlen(config->smtp_password, sizeof(config->smtp_password)) >=
            sizeof(config->smtp_password)) return ESP_ERR_INVALID_ARG;
    if (strnlen(config->smtp_port, sizeof(config->smtp_port)) != 3 ||
        memcmp(config->smtp_port, "465", 3) != 0) return ESP_ERR_NOT_SUPPORTED;

    smtp_connection_t connection = {0};
    connection.tls = esp_tls_init();
    if (!connection.tls) return ESP_ERR_NO_MEM;

    esp_tls_cfg_t tls_config = {
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = SMTP_TIMEOUT_MS,
    };
    int connected = esp_tls_conn_new_sync(config->smtp_host,
                                          (int)strlen(config->smtp_host),
                                          465,
                                          &tls_config,
                                          connection.tls);
    esp_err_t err = connected == 1 ? ESP_OK : ESP_FAIL;
    if (err == ESP_OK) {
        err = esp_tls_get_conn_sockfd(connection.tls, &connection.socket_fd);
    }
    if (err == ESP_OK) {
        int flags = fcntl(connection.socket_fd, F_GETFL, 0);
        if (flags < 0 || fcntl(connection.socket_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            err = ESP_FAIL;
        }
    }
    if (err == ESP_OK) {
        connection.deadline_us = esp_timer_get_time() +
            (int64_t)SMTP_TRANSACTION_TIMEOUT_MS * 1000;
    }
    if (err == ESP_OK) err = expect_response(&connection, 220, smtp_code);
    if (err == ESP_OK) err = send_command(&connection, "EHLO esp32-c3.local", 250, smtp_code);
    if (err == ESP_OK) err = send_command(&connection, "AUTH LOGIN", 334, smtp_code);
    if (err == ESP_OK) err = send_auth_value(&connection, config->smtp_user, 334, smtp_code);
    if (err == ESP_OK) err = send_auth_value(&connection, config->smtp_password, 235, smtp_code);
    if (err == ESP_OK) err = send_message(&connection, config, title, body, smtp_code);

    if (err == ESP_OK) {
        int ignored_code = 0;
        (void)send_command(&connection, "QUIT", 221, &ignored_code);
    }
    esp_tls_conn_destroy(connection.tls);
    connection.tls = NULL;
    memset(connection.rx, 0, sizeof(connection.rx));
    return err;
}
