#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char sender[24];
    char body[2048];
    uint16_t concat_ref;
    uint8_t concat_total;
    uint8_t concat_part;
} modem_sms_t;

typedef struct {
    uint64_t sent_at[10];
    size_t count;
} modem_sms_limiter_t;

bool modem_phone_equal(const char *left, const char *right);
bool modem_decode_deliver_pdu(const char *hex, modem_sms_t *sms);
bool modem_encode_submit_pdu(const char *phone, const char *ascii, char *hex, size_t capacity, unsigned *tpdu_octets);
bool modem_sms_reserve(modem_sms_limiter_t *limiter, uint64_t now_sec, uint64_t uptime_sec);
