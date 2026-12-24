#include "ble_proto.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static int format_utc_rfc3339(int64_t ts_s, char *out, size_t cap)
{
    if (!out || cap < 21 || ts_s <= 0) {
        return -1;
    }
    int64_t days = ts_s / 86400;
    int64_t rem = ts_s % 86400;
    if (rem < 0) {
        rem += 86400;
        days -= 1;
    }
    int hour = (int)(rem / 3600);
    int minute = (int)((rem % 3600) / 60);
    int second = (int)(rem % 60);

    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    int day = (int)(doy - (153 * mp + 2) / 5 + 1);
    int month = (int)((mp < 10) ? mp + 3 : mp - 9);
    int year = (int)(y + (month <= 2));

    int n = snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02dZ",
                     year, month, day, hour, minute, second);
    return (n == 20) ? n : -1;
}

int bkl_ble_format_adv_name(const char *device_id, char *out, size_t cap)
{
    if (!device_id || !out || cap < 9) {
        return -1;
    }
    size_t len = strlen(device_id);
    if (len < 4) {
        return -1;
    }
    int n = snprintf(out, cap, "BKL-%s", device_id + (len - 4));
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    return n;
}

void bkl_ble_reasm_reset(bkl_ble_reasm_t *r)
{
    if (!r) {
        return;
    }
    r->len = 0;
    r->next_seq = 0;
    r->active = false;
    r->start_ms = 0;
}

bool bkl_ble_reasm_expired(bkl_ble_reasm_t *r, uint64_t now_ms)
{
    if (!r || !r->active) {
        return false;
    }
    if (now_ms >= r->start_ms && (now_ms - r->start_ms) > BKL_BLE_REASM_TIMEOUT_MS) {
        bkl_ble_reasm_reset(r);
        return true;
    }
    return false;
}

bkl_ble_reasm_status_t bkl_ble_reasm_feed(bkl_ble_reasm_t *r,
                                          const uint8_t *frame, size_t frame_len,
                                          uint64_t now_ms)
{
    if (!r || !frame || frame_len < BKL_BLE_FRAME_HDR_LEN) {
        return BKL_BLE_REASM_ERROR;
    }

    uint8_t seq = frame[0];
    uint8_t flags = frame[1];
    size_t chunk_len = frame_len - BKL_BLE_FRAME_HDR_LEN;
    if (chunk_len > BKL_BLE_FRAME_MAX_PAYLOAD) {
        bkl_ble_reasm_reset(r);
        return BKL_BLE_REASM_ERROR;
    }

    if (r->active && now_ms >= r->start_ms &&
        (now_ms - r->start_ms) > BKL_BLE_REASM_TIMEOUT_MS) {
        bkl_ble_reasm_reset(r);
        if (seq != 0) {
            return BKL_BLE_REASM_TIMEOUT;
        }
    }

    if (seq == 0) {
        r->len = 0;
        r->next_seq = 0;
        r->active = true;
        r->start_ms = now_ms;
    } else if (!r->active || seq != r->next_seq) {
        bkl_ble_reasm_reset(r);
        return BKL_BLE_REASM_ERROR;
    }

    if (chunk_len >= sizeof(r->buf) - r->len) {
        bkl_ble_reasm_reset(r);
        return BKL_BLE_REASM_ERROR;
    }

    if (chunk_len > 0) {
        memcpy(r->buf + r->len, frame + BKL_BLE_FRAME_HDR_LEN, chunk_len);
        r->len += chunk_len;
    }
    r->buf[r->len] = '\0';
    r->next_seq = (uint8_t)(seq + 1U);

    if (flags & BKL_BLE_FRAME_FLAG_LAST) {
        r->active = false;
        return BKL_BLE_REASM_COMPLETE;
    }
    return BKL_BLE_REASM_NEED_MORE;
}

int bkl_ble_frame_slice(const uint8_t *payload, size_t payload_len,
                        uint8_t seq, size_t max_payload,
                        uint8_t *out, size_t out_cap)
{
    if (!payload || !out || max_payload == 0 || max_payload > BKL_BLE_FRAME_MAX_PAYLOAD) {
        return -1;
    }
    size_t offset = (size_t)seq * max_payload;
    if (payload_len == 0) {
        if (seq > 0) {
            return 0;
        }
        if (out_cap < BKL_BLE_FRAME_HDR_LEN) {
            return -1;
        }
        out[0] = 0;
        out[1] = BKL_BLE_FRAME_FLAG_LAST;
        return BKL_BLE_FRAME_HDR_LEN;
    }
    if (offset >= payload_len) {
        return 0;
    }
    size_t rem = payload_len - offset;
    size_t chunk = rem > max_payload ? max_payload : rem;
    if (out_cap < BKL_BLE_FRAME_HDR_LEN + chunk) {
        return -1;
    }
    out[0] = seq;
    out[1] = (offset + chunk >= payload_len) ? BKL_BLE_FRAME_FLAG_LAST : 0;
    memcpy(out + BKL_BLE_FRAME_HDR_LEN, payload + offset, chunk);
    return (int)(BKL_BLE_FRAME_HDR_LEN + chunk);
}

static bool extract_json_string(const char *json, size_t len, const char *key,
                                char *out, size_t cap)
{
    char pat[32];
    int pn = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (pn <= 0 || (size_t)pn >= sizeof(pat)) {
        return false;
    }

    const char *end = json + len;
    const char *p = json;
    while (p < end) {
        const char *hit = strstr(p, pat);
        if (!hit || hit >= end) {
            return false;
        }
        const char *q = hit + pn;
        while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) {
            q++;
        }
        if (q >= end || *q != ':') {
            p = hit + 1;
            continue;
        }
        q++;
        while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) {
            q++;
        }
        if (q >= end || *q != '"') {
            return false;
        }
        q++;
        size_t out_len = 0;
        while (q < end && *q != '"') {
            if (*q == '\\' || (unsigned char)*q < 0x20) {
                return false;
            }
            if (out_len + 1 >= cap) {
                return false;
            }
            out[out_len++] = *q++;
        }
        if (q >= end || *q != '"') {
            return false;
        }
        out[out_len] = '\0';
        return true;
    }
    return false;
}

static bool extract_json_int(const char *json, size_t len, const char *key,
                             int32_t *out)
{
    char pat[32];
    int pn = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (pn <= 0 || (size_t)pn >= sizeof(pat)) {
        return false;
    }

    const char *end = json + len;
    const char *hit = strstr(json, pat);
    if (!hit || hit >= end) {
        return false;
    }
    const char *q = hit + pn;
    while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) {
        q++;
    }
    if (q >= end || *q != ':') {
        return false;
    }
    q++;
    while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) {
        q++;
    }
    if (q >= end || !isdigit((unsigned char)*q)) {
        return false;
    }
    int32_t val = 0;
    while (q < end && isdigit((unsigned char)*q)) {
        if (val > 100000) {
            return false;
        }
        val = val * 10 + (*q - '0');
        q++;
    }
    *out = val;
    return true;
}

int bkl_ble_parse_cmd(const char *json, size_t len, bkl_ble_cmd_t *out)
{
    if (!json || !out || len == 0 || len >= BKL_BLE_REASM_BUF_SIZE) {
        return -1;
    }
    /* 用本地 NUL 结尾拷贝保证 strstr 不越界。 */
    char copy[BKL_BLE_REASM_BUF_SIZE];
    memcpy(copy, json, len);
    copy[len] = '\0';

    char op_str[32];
    char id_str[BKL_BLE_CMD_ID_MAX];
    if (!extract_json_string(copy, len, "op", op_str, sizeof(op_str)) ||
        !extract_json_string(copy, len, "id", id_str, sizeof(id_str))) {
        return -1;
    }
    if (op_str[0] == '\0' || id_str[0] == '\0') {
        return -1;
    }

    memset(out, 0, sizeof(*out));
    memcpy(out->id, id_str, strlen(id_str) + 1);
    out->dur_s = 10;

    if (strcmp(op_str, "find") == 0) {
        out->op = BKL_BLE_CMD_FIND;
        int32_t dur = 10;
        if (extract_json_int(copy, len, "dur_s", &dur)) {
            if (dur < 1) {
                dur = 1;
            } else if (dur > 60) {
                dur = 60;
            }
            out->dur_s = dur;
        }
    } else if (strcmp(op_str, "locate") == 0) {
        out->op = BKL_BLE_CMD_LOCATE;
    } else if (strcmp(op_str, "read_battery") == 0) {
        out->op = BKL_BLE_CMD_READ_BATTERY;
    } else if (strcmp(op_str, "reboot") == 0) {
        out->op = BKL_BLE_CMD_REBOOT;
    } else {
        out->op = BKL_BLE_CMD_UNKNOWN;
    }
    return 0;
}

int bkl_ble_encode_info(char *out, size_t cap, const bkl_ble_info_t *info)
{
    if (!out || cap == 0 || !info || !info->device_id || !info->model ||
        !info->firmware || !info->state) {
        return -1;
    }

    char ts_buf[24] = {0};
    bool has_ts = false;
    if (info->ts_s > 0 && format_utc_rfc3339(info->ts_s, ts_buf, sizeof(ts_buf)) > 0) {
        has_ts = true;
    }

    int n = 0;
    if (info->has_battery && has_ts) {
        n = snprintf(out, cap,
                     "{\"id\":\"%s\",\"model\":\"%s\",\"fw\":\"%s\","
                     "\"battery\":{\"mv\":%u,\"pct\":%u},"
                     "\"gpsFix\":%s,\"online\":%s,\"state\":\"%s\",\"ts\":\"%s\"}",
                     info->device_id, info->model, info->firmware,
                     (unsigned)info->battery_mv, (unsigned)info->battery_pct,
                     info->gps_fix ? "true" : "false",
                     info->online ? "true" : "false",
                     info->state, ts_buf);
    } else if (info->has_battery) {
        n = snprintf(out, cap,
                     "{\"id\":\"%s\",\"model\":\"%s\",\"fw\":\"%s\","
                     "\"battery\":{\"mv\":%u,\"pct\":%u},"
                     "\"gpsFix\":%s,\"online\":%s,\"state\":\"%s\"}",
                     info->device_id, info->model, info->firmware,
                     (unsigned)info->battery_mv, (unsigned)info->battery_pct,
                     info->gps_fix ? "true" : "false",
                     info->online ? "true" : "false",
                     info->state);
    } else if (has_ts) {
        n = snprintf(out, cap,
                     "{\"id\":\"%s\",\"model\":\"%s\",\"fw\":\"%s\","
                     "\"gpsFix\":%s,\"online\":%s,\"state\":\"%s\",\"ts\":\"%s\"}",
                     info->device_id, info->model, info->firmware,
                     info->gps_fix ? "true" : "false",
                     info->online ? "true" : "false",
                     info->state, ts_buf);
    } else {
        n = snprintf(out, cap,
                     "{\"id\":\"%s\",\"model\":\"%s\",\"fw\":\"%s\","
                     "\"gpsFix\":%s,\"online\":%s,\"state\":\"%s\"}",
                     info->device_id, info->model, info->firmware,
                     info->gps_fix ? "true" : "false",
                     info->online ? "true" : "false",
                     info->state);
    }

    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    return n;
}

int bkl_ble_encode_ack(char *out, size_t cap, const char *cmd_id,
                       bool ok, const char *error)
{
    if (!out || cap == 0 || !cmd_id || *cmd_id == '\0') {
        return -1;
    }
    int n;
    if (ok || !error || *error == '\0') {
        n = snprintf(out, cap, "{\"id\":\"%s\",\"ok\":%s,\"error\":null}",
                     cmd_id, ok ? "true" : "false");
    } else {
        n = snprintf(out, cap, "{\"id\":\"%s\",\"ok\":false,\"error\":\"%s\"}",
                     cmd_id, error);
    }
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    return n;
}
