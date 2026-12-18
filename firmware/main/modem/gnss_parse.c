#include "gnss_parse.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "modem_time_parse.h"

#define QGPSLOC_PREFIX "+QGPSLOC:"
#define QGPSLOC_FIELDS 11
#define QGPSLOC_FIELD_MAX 32

static int is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static int64_t pow10_int(int digits)
{
    int64_t value = 1;
    for (int i = 0; i < digits; i++) {
        value *= 10;
    }
    return value;
}

static int integer_digits(const char *s)
{
    int digits = 0;
    if (*s == '+' || *s == '-') {
        s++;
    }
    while (is_digit(*s)) {
        digits++;
        s++;
    }
    return digits;
}

/* 解析无符号十进制整数，要求整串都被消费。 */
static int parse_uint(const char *s, int max_digits, int *out)
{
    if (s == NULL || out == NULL || !is_digit(*s)) {
        return -1;
    }

    int value = 0;
    int digits = 0;
    while (is_digit(*s)) {
        if (++digits > max_digits) {
            return -1;
        }
        value = value * 10 + (*s - '0');
        s++;
    }
    if (*s != '\0') {
        return -1;
    }

    *out = value;
    return 0;
}

/* 解析十进制定点数，归一化到 10^scale_digits。 */
static int parse_fixed(const char *s, int max_int_digits, int scale_digits, int64_t *out)
{
    if (s == NULL || out == NULL) {
        return -1;
    }

    bool negative = false;
    if (*s == '+' || *s == '-') {
        negative = (*s == '-');
        s++;
    }
    if (!is_digit(*s)) {
        return -1;
    }

    int64_t value = 0;
    int digits = 0;
    while (is_digit(*s)) {
        if (++digits > max_int_digits) {
            return -1;
        }
        value = value * 10 + (*s - '0');
        s++;
    }

    int frac_digits = 0;
    int64_t frac = 0;
    bool round_up = false;
    bool saw_extra = false;
    if (*s == '.') {
        s++;
        while (is_digit(*s)) {
            if (frac_digits < scale_digits) {
                frac = frac * 10 + (*s - '0');
                frac_digits++;
            } else if (!saw_extra) {
                /* 模组固件版本可能输出多于预期的小数位（如海拔两位小数），
                 * 按首位多余数字四舍五入，不因精度更高而丢弃有效定位。 */
                round_up = (*s >= '5');
                saw_extra = true;
            }
            s++;
        }
        if (frac_digits == 0) {
            return -1;
        }
    }
    if (*s != '\0') {
        return -1;
    }

    while (frac_digits < scale_digits) {
        frac *= 10;
        frac_digits++;
    }

    int64_t result = value * pow10_int(scale_digits) + frac + (round_up ? 1 : 0);
    *out = negative ? -result : result;
    return 0;
}

static int split_fields(const char *payload, char fields[QGPSLOC_FIELDS][QGPSLOC_FIELD_MAX])
{
    int count = 0;
    const char *p = payload;

    while (*p != '\0' && *p != '\r' && *p != '\n') {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0' || *p == '\r' || *p == '\n') {
            break;
        }

        const char *start = p;
        while (*p != '\0' && *p != ',' && *p != '\r' && *p != '\n') {
            p++;
        }
        size_t len = (size_t)(p - start);
        while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t')) {
            len--;
        }
        /* 允许空字段：真机样本里 COG 可能为空（如 "3,,1.033"）。 */
        if (len >= QGPSLOC_FIELD_MAX || count >= QGPSLOC_FIELDS) {
            return -1;
        }
        memcpy(fields[count], start, len);
        fields[count][len] = '\0';
        count++;

        if (*p == ',') {
            p++;
            continue;
        }
        break;
    }

    if (count != QGPSLOC_FIELDS) {
        return -1;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    return *p == '\0' ? 0 : -1;
}

static int parse_lat(const char *field, bkl_e7_t *out)
{
    size_t len = strlen(field);
    if (len == 0) {
        return -1;
    }

    char suffix = field[len - 1];
    if (suffix == 'N' || suffix == 'S') {
        char buf[QGPSLOC_FIELD_MAX];
        if (len >= sizeof(buf)) {
            return -1;
        }
        memcpy(buf, field, len - 1);
        buf[len - 1] = '\0';
        if (integer_digits(buf) != 4) {
            return -1;
        }

        int64_t value = 0;
        if (parse_fixed(buf, 5, 7, &value) != 0 || value < 0) {
            return -1;
        }
        int64_t whole = value / 10000000;
        int64_t frac = value % 10000000;
        int64_t minutes = (whole % 100) * 10000000 + frac;
        int64_t degrees = whole / 100;
        if (degrees > 90 || minutes >= 60 * 10000000) {
            return -1;
        }

        int64_t e7 = degrees * 10000000 + (minutes + 30) / 60;
        if (suffix == 'S') {
            e7 = -e7;
        }
        if (e7 < -900000000 || e7 > 900000000) {
            return -1;
        }
        *out = (bkl_e7_t)e7;
        return 0;
    }

    int64_t value = 0;
    if (parse_fixed(field, 3, 7, &value) != 0) {
        return -1;
    }
    if (value < -900000000 || value > 900000000) {
        return -1;
    }
    *out = (bkl_e7_t)value;
    return 0;
}

static int parse_lon(const char *field, bkl_e7_t *out)
{
    size_t len = strlen(field);
    if (len == 0) {
        return -1;
    }

    char suffix = field[len - 1];
    if (suffix == 'E' || suffix == 'W') {
        char buf[QGPSLOC_FIELD_MAX];
        if (len >= sizeof(buf)) {
            return -1;
        }
        memcpy(buf, field, len - 1);
        buf[len - 1] = '\0';
        if (integer_digits(buf) != 5) {
            return -1;
        }

        int64_t value = 0;
        if (parse_fixed(buf, 6, 7, &value) != 0 || value < 0) {
            return -1;
        }
        int64_t whole = value / 10000000;
        int64_t frac = value % 10000000;
        int64_t minutes = (whole % 100) * 10000000 + frac;
        int64_t degrees = whole / 100;
        if (degrees > 180 || minutes >= 60 * 10000000) {
            return -1;
        }

        int64_t e7 = degrees * 10000000 + (minutes + 30) / 60;
        if (suffix == 'W') {
            e7 = -e7;
        }
        if (e7 < -1800000000LL || e7 > 1800000000LL) {
            return -1;
        }
        *out = (bkl_e7_t)e7;
        return 0;
    }

    int64_t value = 0;
    if (parse_fixed(field, 3, 7, &value) != 0) {
        return -1;
    }
    if (value < -1800000000LL || value > 1800000000LL) {
        return -1;
    }
    *out = (bkl_e7_t)value;
    return 0;
}

static int parse_utc_date(const char *utc, const char *date, int64_t *ts)
{
    if (utc == NULL || date == NULL || ts == NULL) {
        return -1;
    }
    if (strlen(utc) < 6 || strlen(date) != 6) {
        return -1;
    }
    for (int i = 0; i < 6; i++) {
        if (!is_digit(utc[i]) || !is_digit(date[i])) {
            return -1;
        }
    }

    int hour = (utc[0] - '0') * 10 + (utc[1] - '0');
    int minute = (utc[2] - '0') * 10 + (utc[3] - '0');
    int second = (utc[4] - '0') * 10 + (utc[5] - '0');

    if (utc[6] == '.') {
        if (!is_digit(utc[7])) {
            return -1;
        }
        for (int i = 7; utc[i] != '\0'; i++) {
            if (!is_digit(utc[i])) {
                return -1;
            }
        }
    } else if (utc[6] != '\0') {
        return -1;
    }

    int day = (date[0] - '0') * 10 + (date[1] - '0');
    int month = (date[2] - '0') * 10 + (date[3] - '0');
    int year = 2000 + (date[4] - '0') * 10 + (date[5] - '0');

    return bkl_time_epoch_utc(year, month, day, hour, minute, second, ts);
}

esp_err_t bkl_gnss_parse_qgpsloc(const char *response, bkl_point_t *out,
                                 uint8_t *satellites)
{
    if (response == NULL || out == NULL || satellites == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    out->fix = BKL_FIX_NONE;
    *satellites = 0;

    const char *payload = strstr(response, QGPSLOC_PREFIX);
    if (payload == NULL) {
        if (strstr(response, "CME ERROR") != NULL && strstr(response, "516") != NULL) {
            return ESP_ERR_NOT_FOUND;
        }
        return ESP_ERR_INVALID_ARG;
    }
    payload += strlen(QGPSLOC_PREFIX);

    char fields[QGPSLOC_FIELDS][QGPSLOC_FIELD_MAX];
    if (split_fields(payload, fields) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    int64_t ts = 0;
    if (parse_utc_date(fields[0], fields[9], &ts) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    bkl_e7_t lat = 0;
    bkl_e7_t lon = 0;
    if (parse_lat(fields[1], &lat) != 0 || parse_lon(fields[2], &lon) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    int64_t hdop = 0;
    int64_t altitude = 0;
    int fix = 0;
    int64_t course = 0;
    int64_t speed_kmh = 0;
    int64_t speed_knots = 0;
    int nsat = 0;

    /* HDOP 真机为 2 位小数（如 4.72）；统一按 x100 解析再换算 x10。 */
    int64_t hdop100 = 0;
    if (parse_fixed(fields[3], 3, 2, &hdop100) != 0 || hdop100 < 0 || hdop100 > 99999) {
        return ESP_ERR_INVALID_ARG;
    }
    hdop = (hdop100 + 5) / 10;
    if (fields[4][0] != '\0') {
        if (parse_fixed(fields[4], 6, 1, &altitude) != 0) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    if (parse_uint(fields[5], 1, &fix) != 0 || (fix != 2 && fix != 3)) {
        return ESP_ERR_INVALID_ARG;
    }
    /* COG 可能为空（真机 "3,,1.033"），按 0 处理；部分接收机把正北报成 360.00。 */
    if (fields[6][0] != '\0') {
        if (parse_fixed(fields[6], 3, 2, &course) != 0 || course < 0 || course > 36000) {
            return ESP_ERR_INVALID_ARG;
        }
        if (course == 36000) {
            course = 0;
        }
    }
    /* 对地速度 km/h，真机为 3 位小数（如 1.033）。 */
    if (fields[7][0] != '\0') {
        if (parse_fixed(fields[7], 5, 3, &speed_kmh) != 0 || speed_kmh < 0) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    if (fields[8][0] != '\0') {
        if (parse_fixed(fields[8], 5, 3, &speed_knots) != 0) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    if (parse_uint(fields[10], 3, &nsat) != 0 || nsat > 255) {
        return ESP_ERR_INVALID_ARG;
    }

    int64_t alt_cm = (fields[4][0] != '\0') ? altitude * 10 : BKL_ALT_UNKNOWN;
    if (alt_cm < INT32_MIN || alt_cm > INT32_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    /* speed_kmh 是 0.001 km/h；mm/s = km/h * 1e6 / 3600 = mkmh * 10 / 36。 */
    uint64_t speed_mm_s = ((uint64_t)speed_kmh * 10 + 18) / 36;
    if (speed_mm_s > UINT32_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    out->ts_s = ts;
    out->lat = lat;
    out->lon = lon;
    out->alt_cm = (int32_t)alt_cm;
    out->speed_mm_s = (uint32_t)speed_mm_s;
    out->course_cdeg = (uint16_t)course;
    out->hdop_x10 = (uint16_t)hdop;
    out->acc_dm = 0;
    out->fix = (uint8_t)fix;
    *satellites = (uint8_t)nsat;
    return ESP_OK;
}
