#include "modem_protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool normalized_phone(const char *phone, char *result, size_t capacity)
{
    if (!phone || !phone[0]) return false;
    size_t count = 0;
    for (const char *p = phone; *p; ++p) {
        if (*p == '+' && p == phone) continue;
        if (*p == ' ' || *p == '-' || *p == '(' || *p == ')') continue;
        if (*p < '0' || *p > '9' || count + 1 >= capacity) return false;
        result[count++] = *p;
    }
    result[count] = 0;
    if (count > 2 && result[0] == '0' && result[1] == '0') {
        memmove(result, result + 2, count - 1); count -= 2;
    }
    /* The supported product is deployed on Chinese SIMs. Never use suffix matching. */
    if (count == 13 && result[0] == '8' && result[1] == '6' && result[2] == '1') {
        memmove(result, result + 2, 12); count -= 2;
    }
    return count >= 7 && count <= 20;
}

bool modem_phone_equal(const char *left, const char *right)
{
    char a[24], b[24];
    return normalized_phone(left, a, sizeof(a)) && normalized_phone(right, b, sizeof(b)) && strcmp(a, b) == 0;
}

static int nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool append_utf8(uint32_t codepoint, char *out, size_t capacity, size_t *used)
{
    uint8_t encoded[4]; size_t count;
    if (codepoint < 0x80) { encoded[0] = codepoint; count = 1; }
    else if (codepoint < 0x800) { encoded[0] = 0xc0 | (codepoint >> 6); encoded[1] = 0x80 | (codepoint & 63); count = 2; }
    else if (codepoint <= 0xffff && !(codepoint >= 0xd800 && codepoint <= 0xdfff)) {
        encoded[0] = 0xe0 | (codepoint >> 12); encoded[1] = 0x80 | ((codepoint >> 6) & 63); encoded[2] = 0x80 | (codepoint & 63); count = 3;
    } else if (codepoint > 0xffff && codepoint <= 0x10ffff) {
        encoded[0] = 0xf0 | (codepoint >> 18); encoded[1] = 0x80 | ((codepoint >> 12) & 63); encoded[2] = 0x80 | ((codepoint >> 6) & 63); encoded[3] = 0x80 | (codepoint & 63); count = 4;
    } else return false;
    if (*used + count >= capacity || codepoint == 0) return false;
    memcpy(out + *used, encoded, count); *used += count; out[*used] = 0; return true;
}

static const uint16_t gsm7[128] = {
    '@',0xa3,'$',0xa5,0xe8,0xe9,0xf9,0xec,0xf2,0xc7,'\n',0xd8,0xf8,'\r',0xc5,0xe5,
    0x394,'_',0x3a6,0x393,0x39b,0x3a9,0x3a0,0x3a8,0x3a3,0x398,0x39e,0,0xc6,0xe6,0xdf,0xc9,
    ' ','!', '"','#',0xa4,'%', '&', '\'', '(',')','*','+',',','-','.','/',
    '0','1','2','3','4','5','6','7','8','9',':',';','<','=','>','?',
    0xa1,'A','B','C','D','E','F','G','H','I','J','K','L','M','N','O',
    'P','Q','R','S','T','U','V','W','X','Y','Z',0xc4,0xd6,0xd1,0xdc,0xa7,
    0xbf,'a','b','c','d','e','f','g','h','i','j','k','l','m','n','o',
    'p','q','r','s','t','u','v','w','x','y','z',0xe4,0xf6,0xf1,0xfc,0xe0
};

static uint32_t escape7(unsigned c)
{
    switch (c) {
        case 10: return 12; case 20: return '^'; case 40: return '{'; case 41: return '}';
        case 47: return '\\'; case 60: return '['; case 61: return '~'; case 62: return ']';
        case 64: return '|'; case 101: return 0x20ac; default: return 0xfffd;
    }
}

bool modem_decode_deliver_pdu(const char *hex, modem_sms_t *sms)
{
    if (!hex || !sms) return false;
    uint8_t data[512]; size_t length = strlen(hex);
    if (!length || length % 2 || length / 2 > sizeof(data)) return false;
    for (size_t i = 0; i < length / 2; ++i) {
        int high = nibble(hex[2*i]), low = nibble(hex[2*i+1]);
        if (high < 0 || low < 0) return false;
        data[i] = (high << 4) | low;
    }
    length /= 2;
    size_t pos = (size_t)data[0] + 1;
    if (pos + 3 > length) return false;
    unsigned first = data[pos++];
    if ((first & 3) != 0) return false;
    unsigned digits = data[pos++], type = data[pos++];
    size_t address_bytes = (digits + 1) / 2;
    if (digits > 20 || pos + address_bytes + 10 > length) return false;
    memset(sms, 0, sizeof(*sms));
    if ((type & 0x70) == 0x50) return false; /* Alphanumeric senders are not administrator numbers. */
    size_t out = 0;
    if ((type & 0x70) == 0x10) sms->sender[out++] = '+';
    for (unsigned i = 0; i < digits; ++i) {
        unsigned value = (data[pos+i/2] >> ((i%2)*4)) & 15;
        if (value > 9) return false;
        sms->sender[out++] = '0' + value;
    }
    pos += address_bytes;
    pos++; /* PID */
    unsigned dcs = data[pos++];
    pos += 7; /* service centre timestamp */
    unsigned udl = data[pos++];
    bool ucs2 = (dcs & 0x0c) == 8;
    bool seven_bit = (dcs & 0x0c) == 0;
    if ((!ucs2 && !seven_bit) || (dcs & 0x20)) return false;
    size_t payload_size = seven_bit ? (udl * 7 + 7) / 8 : udl;
    if (pos + payload_size > length || payload_size > 140) return false;
    const uint8_t *payload = data + pos;
    size_t header = 0;
    if (first & 0x40) {
        if (!payload_size) return false;
        header = payload[0] + 1;
        if (header > payload_size) return false;
        bool concatenated = false;
        for (size_t i = 1; i < header;) {
            if (header - i < 2) return false;
            unsigned iei = payload[i++], size = payload[i++];
            if (i + size > header) return false;
            if (iei == 0 || iei == 8) {
                if (concatenated || size != (iei == 0 ? 3u : 4u)) return false;
                concatenated = true;
                size_t offset = iei == 0 ? 1 : 2;
                sms->concat_ref = iei == 0 ? payload[i] : (payload[i] << 8) | payload[i+1];
                sms->concat_total = payload[i+offset];
                sms->concat_part = payload[i+offset+1];
                if (!sms->concat_total || !sms->concat_part ||
                    sms->concat_part > sms->concat_total || sms->concat_total > 8) return false;
            }
            i += size;
        }
    }
    out = 0;
    if (ucs2) {
        if ((payload_size - header) % 2) return false;
        for (size_t i = header; i < payload_size; i += 2) {
            uint32_t cp = (payload[i] << 8) | payload[i+1];
            if (cp >= 0xd800 && cp <= 0xdbff) {
                if (i + 3 >= payload_size) return false;
                uint32_t low = (payload[i+2] << 8) | payload[i+3];
                if (low < 0xdc00 || low > 0xdfff) return false;
                cp = 0x10000 + ((cp - 0xd800) << 10) + low - 0xdc00; i += 2;
            }
            if (!append_utf8(cp, sms->body, sizeof(sms->body), &out)) return false;
        }
    } else {
        bool escaped = false;
        size_t skip = (header * 8 + 6) / 7;
        for (size_t i = skip; i < udl; ++i) {
            size_t bit = i * 7;
            unsigned value = payload[bit / 8] >> (bit % 8);
            if (bit % 8 > 1 && bit / 8 + 1 < payload_size) value |= (unsigned)payload[bit/8+1] << (8 - bit%8);
            value &= 127;
            if (value == 27 && !escaped) { escaped = true; continue; }
            uint32_t cp = escaped ? escape7(value) : gsm7[value]; escaped = false;
            if (!append_utf8(cp, sms->body, sizeof(sms->body), &out)) return false;
        }
        if (escaped) return false;
    }
    return sms->body[0] != 0;
}

bool modem_encode_submit_pdu(const char *phone, const char *ascii, char *hex, size_t capacity, unsigned *tpdu_octets)
{
    if (!phone || !ascii || !hex || !tpdu_octets) return false;
    size_t digits = strlen(phone); unsigned type = 0x81;
    if (phone[0] == '+') { ++phone; --digits; type = 0x91; }
    size_t chars = strlen(ascii);
    if (digits < 3 || digits > 20 || !chars || chars > 70) return false;
    for (size_t i=0; i<digits; ++i) if (phone[i]<'0' || phone[i]>'9') return false;
    for (size_t i=0; i<chars; ++i) if ((unsigned char)ascii[i] < 32 || (unsigned char)ascii[i] > 126) return false;
    uint8_t pdu[180] = {0, 0x01, 0x00, digits, type}; size_t size = 5;
    for (size_t i=0; i<digits; i+=2) pdu[size++] = (i+1<digits ? phone[i+1]-'0' : 15) << 4 | (phone[i]-'0');
    pdu[size++] = 0; pdu[size++] = 8; pdu[size++] = chars * 2;
    for (size_t i=0; i<chars; ++i) { pdu[size++] = 0; pdu[size++] = ascii[i]; }
    if (capacity < size*2+1) return false;
    for (size_t i=0; i<size; ++i) snprintf(hex+2*i, capacity-2*i, "%02X", pdu[i]);
    *tpdu_octets = size - 1; return true;
}

bool modem_sms_reserve(modem_sms_limiter_t *limiter, uint64_t now, uint64_t uptime)
{
    if (!limiter || limiter->count > 10 || now < uptime) return false;
    size_t used = 0;
    unsigned this_boot_window = 0;
    uint64_t boot_started_at = now - uptime;
    for (size_t i = 0; i < limiter->count && i < 10; ++i) {
        if (limiter->sent_at[i] > now) return false;
    }
    for (size_t i=0; i<limiter->count && i<10; ++i) {
        if (limiter->sent_at[i] && now - limiter->sent_at[i] < 3600) {
            limiter->sent_at[used++] = limiter->sent_at[i];
            if (uptime < 600 && limiter->sent_at[i] >= boot_started_at &&
                now - limiter->sent_at[i] < 600) ++this_boot_window;
        }
    }
    for (size_t i=used; i<10; ++i) limiter->sent_at[i] = 0;
    limiter->count = used;
    if ((uptime < 600 && this_boot_window >= 3) || used >= 10) return false;
    limiter->sent_at[limiter->count++] = now;
    return true;
}
