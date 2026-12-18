#include "mqtt_at.h"

#include <stdio.h>
#include <string.h>

#define BKL_MQTT_ID_MAX 5
#define BKL_MQTT_QOS_MAX 2

static int safe_str(const char *s)
{
    if (s == NULL) {
        return 0;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        if (*p < 0x20 || *p == 0x7f || *p == '"' || *p == '\\') {
            return 0;
        }
    }
    return 1;
}

static int valid_id(int id)
{
    return id >= 0 && id <= BKL_MQTT_ID_MAX;
}

static int finish(size_t cap, int n)
{
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    return n;
}

int bkl_mqtt_at_open(char *buf, size_t cap, int link, const char *host, uint16_t port)
{
    if (buf == NULL || cap == 0 || !valid_id(link) || !safe_str(host) ||
        *host == '\0' || port == 0) {
        return -1;
    }
    return finish(cap,
                  snprintf(buf, cap, "AT+QMTOPEN=%d,\"%s\",%u", link, host,
                           (unsigned)port));
}

int bkl_mqtt_at_conn(char *buf, size_t cap, int link, const char *client_id,
                     const char *user, const char *password)
{
    if (buf == NULL || cap == 0 || !valid_id(link) ||
        !safe_str(client_id) || *client_id == '\0' ||
        !safe_str(user) || *user == '\0' || !safe_str(password)) {
        return -1;
    }
    return finish(cap,
                  snprintf(buf, cap, "AT+QMTCONN=%d,\"%s\",\"%s\",\"%s\"", link,
                           client_id, user, password));
}

int bkl_mqtt_at_willex(char *buf, size_t cap, int link, const char *topic,
                       size_t payload_len)
{
    if (buf == NULL || cap == 0 || !valid_id(link) ||
        !safe_str(topic) || *topic == '\0' || strlen(topic) > 256U ||
        payload_len == 0 || payload_len > 256U) {
        return -1;
    }

    /* 参数顺序：<client_idx>,<will_fg>,<will_qos>,<will_retain>,<will_topic>,<will_len>。
     * QoS 与 retain 固定为 1，见 docs/protocol.md §2.1。 */
    return finish(cap,
                  snprintf(buf, cap, "AT+QMTCFG=\"willex\",%d,1,1,1,\"%s\",%lu",
                           link, topic, (unsigned long)payload_len));
}

int bkl_mqtt_at_pubex(char *buf, size_t cap, int link, uint16_t msg_id, uint8_t qos,
                      bool retain, const char *topic, size_t payload_len)
{
    if (buf == NULL || cap == 0 || !valid_id(link) || msg_id == 0 ||
        qos > BKL_MQTT_QOS_MAX || !safe_str(topic) || *topic == '\0') {
        return -1;
    }
    return finish(cap,
                  snprintf(buf, cap, "AT+QMTPUBEX=%d,%u,%u,%d,\"%s\",%lu", link,
                           (unsigned)msg_id, (unsigned)qos, retain ? 1 : 0, topic,
                           (unsigned long)payload_len));
}

int bkl_mqtt_at_qfupl(char *buf, size_t cap, const char *path, size_t size,
                      uint16_t timeout_s)
{
    if (buf == NULL || cap == 0 || !safe_str(path) || *path == '\0' ||
        size == 0 || timeout_s == 0) {
        return -1;
    }
    return finish(cap,
                  snprintf(buf, cap, "AT+QFUPL=\"%s\",%lu,%u", path,
                           (unsigned long)size, (unsigned)timeout_s));
}

int bkl_mqtt_at_cacert(char *buf, size_t cap, int ctx, const char *path)
{
    if (buf == NULL || cap == 0 || !valid_id(ctx) || !safe_str(path) ||
        *path == '\0') {
        return -1;
    }
    return finish(cap,
                  snprintf(buf, cap, "AT+QSSLCFG=\"cacert\",%d,\"%s\"", ctx, path));
}

static const char *after_prefix(const char *line, const char *prefix)
{
    const char *p = strstr(line, prefix);
    if (p == NULL) {
        return NULL;
    }
    p += strlen(prefix);
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

static int read_ll(const char **pp, long long *out)
{
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') {
        p++;
    }

    int neg = 0;
    if (*p == '-') {
        neg = 1;
        p++;
    }
    if (*p < '0' || *p > '9') {
        return -1;
    }

    long long value = 0;
    int digits = 0;
    while (*p >= '0' && *p <= '9') {
        if (++digits > 18) {
            return -1;
        }
        value = value * 10 + (*p - '0');
        p++;
    }

    *out = neg ? -value : value;
    *pp = p;
    return 0;
}

static int parse_fields(const char *line, const char *prefix, int count,
                        long long *values)
{
    if (line == NULL) {
        return -1;
    }
    const char *p = after_prefix(line, prefix);
    if (p == NULL) {
        return -1;
    }

    for (int i = 0; i < count; i++) {
        if (i > 0) {
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            if (*p != ',') {
                return -1;
            }
            p++;
        }
        if (read_ll(&p, &values[i]) != 0) {
            return -1;
        }
    }

    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    return *p == '\0' ? 0 : -1;
}

int bkl_mqtt_at_parse_open(const char *line, int *link, int *result)
{
    if (link == NULL || result == NULL) {
        return -1;
    }
    long long v[2];
    if (parse_fields(line, "+QMTOPEN:", 2, v) != 0 ||
        v[0] < 0 || v[0] > BKL_MQTT_ID_MAX ||
        v[1] < INT32_MIN || v[1] > INT32_MAX) {
        return -1;
    }
    *link = (int)v[0];
    *result = (int)v[1];
    return 0;
}

int bkl_mqtt_at_parse_conn(const char *line, int *link, int *result, int *state)
{
    if (link == NULL || result == NULL || state == NULL) {
        return -1;
    }
    long long v[3];
    if (parse_fields(line, "+QMTCONN:", 3, v) != 0 ||
        v[0] < 0 || v[0] > BKL_MQTT_ID_MAX ||
        v[1] < INT32_MIN || v[1] > INT32_MAX ||
        v[2] < INT32_MIN || v[2] > INT32_MAX) {
        return -1;
    }
    *link = (int)v[0];
    *result = (int)v[1];
    *state = (int)v[2];
    return 0;
}

int bkl_mqtt_at_parse_conn_query(const char *line, int *link, int *state)
{
    if (link == NULL || state == NULL) {
        return -1;
    }
    long long v[2];
    if (parse_fields(line, "+QMTCONN:", 2, v) != 0 ||
        v[0] < 0 || v[0] > BKL_MQTT_ID_MAX ||
        v[1] < INT32_MIN || v[1] > INT32_MAX) {
        return -1;
    }
    *link = (int)v[0];
    *state = (int)v[1];
    return 0;
}

int bkl_mqtt_at_parse_pub(const char *line, int *link, uint16_t *msg_id, int *result)
{
    if (line == NULL || link == NULL || msg_id == NULL || result == NULL) {
        return -1;
    }
    /* EC800M 实际回报 +QMTPUBEX:，旧固件可能回报 +QMTPUB:，两种都要认。 */
    const char *p = after_prefix(line, "+QMTPUBEX:");
    if (p == NULL) {
        p = after_prefix(line, "+QMTPUB:");
    }
    if (p == NULL) {
        return -1;
    }

    long long v[3];
    for (int i = 0; i < 3; i++) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (i > 0) {
            if (*p != ',') {
                return -1;
            }
            p++;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
        }
        if (read_ll(&p, &v[i]) != 0) {
            return -1;
        }
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p != '\0') {
        return -1;
    }
    if (v[0] < 0 || v[0] > BKL_MQTT_ID_MAX ||
        v[1] < 1 || v[1] > UINT16_MAX ||
        v[2] < INT32_MIN || v[2] > INT32_MAX) {
        return -1;
    }
    *link = (int)v[0];
    *msg_id = (uint16_t)v[1];
    *result = (int)v[2];
    return 0;
}

int bkl_mqtt_at_parse_stat(const char *line, int *link, int *result)
{
    if (line == NULL || link == NULL || result == NULL) {
        return -1;
    }
    long long v[2];
    if (parse_fields(line, "+QMTSTAT:", 2, v) != 0 ||
        v[0] < 0 || v[0] > BKL_MQTT_ID_MAX ||
        v[1] < INT32_MIN || v[1] > INT32_MAX) {
        return -1;
    }
    *link = (int)v[0];
    *result = (int)v[1];
    return 0;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

int bkl_mqtt_at_parse_qfupl(const char *line, size_t *size, uint32_t *checksum)
{
    if (line == NULL || size == NULL || checksum == NULL) {
        return -1;
    }
    const char *p = after_prefix(line, "+QFUPL:");
    if (p == NULL) {
        return -1;
    }

    long long sz = 0;
    if (read_ll(&p, &sz) != 0 || sz < 0 ||
        (unsigned long long)sz > (unsigned long long)SIZE_MAX) {
        return -1;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p != ',') {
        return -1;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }

    /* Quectel +QFUPL 的校验和是 16 位十六进制（如 2d19），可选 0x 前缀。 */
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
    }
    uint32_t cksum = 0;
    int digits = 0;
    int hv;
    while ((hv = hex_val(*p)) >= 0) {
        if (++digits > 8) {
            return -1;
        }
        cksum = (cksum << 4) | (uint32_t)hv;
        p++;
    }
    if (digits == 0) {
        return -1;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p != '\0') {
        return -1;
    }

    *size = (size_t)sz;
    *checksum = cksum;
    return 0;
}
