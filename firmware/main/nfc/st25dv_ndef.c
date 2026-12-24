#include "st25dv_ndef.h"

#include <stdio.h>
#include <string.h>

#define NDEF_TLV_NULL       0x00
#define NDEF_TLV_TYPE       0x03
#define NDEF_TLV_TERMINATOR 0xFE
#define NDEF_RECORD_HEADER  0xD1 /* MB|ME|SR|TNF=well-known */
#define NDEF_TYPE_URI       'U'
#define URI_PREFIX_HTTPS    0x04
#define URI_PREFIX_NONE     0x00
#define URI_SCHEME_HTTPS    "https://"
#define URI_SCHEME_LEN      8

static bool is_valid_token(const char *s, bool allow_dots)
{
    if (!s || *s == '\0') {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        unsigned char c = *p;
        if (c <= 0x20 || c >= 0x7F) {
            return false;
        }
        if (c == '?' || c == '&' || c == '#' || c == '/' || c == '\\' ||
            c == '"' || c == '\'') {
            return false;
        }
        if (!allow_dots && c == '.') {
            return false;
        }
    }
    return true;
}

int bkl_st25dv_cc_encode(uint8_t out[4], uint32_t mem_bytes)
{
    if (!out || mem_bytes < 12) {
        return -1;
    }

    uint32_t mlen = (mem_bytes - 4) / 8;
    if (mlen > 0xFF) {
        mlen = 0xFF;
    }

    out[0] = 0xE1;
    out[1] = 0x40;
    out[2] = (uint8_t)mlen;
    out[3] = 0x00;
    return 0;
}

int bkl_st25dv_ndef_encode_uri(uint8_t *out, size_t cap, const char *host,
                               const char *device_id, const char *claim_code)
{
    if (!out || !is_valid_token(host, true) ||
        !is_valid_token(device_id, false) ||
        !is_valid_token(claim_code, false)) {
        return -1;
    }

    char uri[BKL_NDEF_URI_MAX + 1];
    int uri_len = snprintf(uri, sizeof(uri), "%s%s/bind?d=%s&c=%s",
                           URI_SCHEME_HTTPS, host, device_id, claim_code);
    if (uri_len < 0 || uri_len > BKL_NDEF_URI_MAX) {
        return -1;
    }

    size_t payload_len = (size_t)uri_len - URI_SCHEME_LEN + 1;
    size_t record_len = 4 + payload_len;
    size_t total = 2 + record_len + 1;
    if (record_len >= 0xFF || total > cap) {
        return -1;
    }

    uint8_t *p = out;
    *p++ = NDEF_TLV_TYPE;
    *p++ = (uint8_t)record_len;
    *p++ = NDEF_RECORD_HEADER;
    *p++ = 0x01; /* type length */
    *p++ = (uint8_t)payload_len;
    *p++ = NDEF_TYPE_URI;
    *p++ = URI_PREFIX_HTTPS;
    memcpy(p, uri + URI_SCHEME_LEN, payload_len - 1);
    p += payload_len - 1;
    *p++ = NDEF_TLV_TERMINATOR;
    return (int)(p - out);
}

int bkl_st25dv_ndef_decode_uri(const uint8_t *buf, size_t len, char *out,
                               size_t cap)
{
    if (!buf || !out || cap == 0 || len < 2) {
        return -1;
    }

    size_t pos = 0;
    while (pos < len && buf[pos] == NDEF_TLV_NULL) {
        pos++;
    }
    if (pos >= len || buf[pos] == NDEF_TLV_TERMINATOR ||
        buf[pos] != NDEF_TLV_TYPE) {
        return -1;
    }
    pos++;

    if (pos >= len) {
        return -1;
    }
    size_t tlv_len = buf[pos++];
    if (tlv_len == 0xFF) {
        if (len - pos < 2) {
            return -1;
        }
        tlv_len = ((size_t)buf[pos] << 8) | (size_t)buf[pos + 1];
        pos += 2;
    }
    if (tlv_len < 5 || tlv_len > len - pos) {
        return -1;
    }

    const uint8_t *rec = &buf[pos];
    if ((rec[0] & 0x3F) != 0x11) { /* SR=1, IL=0, TNF=well-known */
        return -1;
    }
    if (rec[1] != 0x01 || rec[3] != NDEF_TYPE_URI) {
        return -1;
    }

    size_t payload_len = rec[2];
    if (payload_len < 2 || 4 + payload_len != tlv_len) {
        return -1;
    }

    const char *prefix;
    switch (rec[4]) {
    case URI_PREFIX_HTTPS:
        prefix = URI_SCHEME_HTTPS;
        break;
    case URI_PREFIX_NONE:
        prefix = "";
        break;
    default:
        return -1;
    }

    size_t prefix_len = strlen(prefix);
    size_t text_len = payload_len - 1;
    size_t need = prefix_len + text_len + 1;
    if (need > cap) {
        return -2;
    }

    memcpy(out, prefix, prefix_len);
    memcpy(out + prefix_len, rec + 5, text_len);
    out[need - 1] = '\0';
    return 0;
}

int bkl_st25dv_redact_uri(const char *uri, char *out, size_t cap)
{
    if (!uri || !out || cap == 0) {
        return -1;
    }
    const char *c_param = strstr(uri, "&c=");
    if (!c_param) {
        c_param = strstr(uri, "?c=");
    }
    if (!c_param) {
        size_t n = strlen(uri);
        if (n + 1 > cap) {
            return -1;
        }
        memcpy(out, uri, n + 1);
        return 0;
    }

    size_t head_len = (size_t)(c_param - uri) + 3; /* 包含 "&c=" 或 "?c=" */
    const char *tail = strchr(c_param + 3, '&');
    size_t tail_len = tail ? strlen(tail) : 0;
    const char *mask = "***";
    size_t mask_len = 3;
    if (head_len + mask_len + tail_len + 1 > cap) {
        return -1;
    }
    memcpy(out, uri, head_len);
    memcpy(out + head_len, mask, mask_len);
    if (tail_len > 0) {
        memcpy(out + head_len + mask_len, tail, tail_len);
    }
    out[head_len + mask_len + tail_len] = '\0';
    return 0;
}
