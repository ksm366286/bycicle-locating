#include "modem_time_parse.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

bool bkl_time_is_valid(int64_t epoch_s)
{
    return epoch_s >= BKL_TIME_MIN_VALID_S && epoch_s < BKL_TIME_MAX_VALID_S;
}

static int is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static const char *find_payload(const char *line)
{
    const char *p = strstr(line, "QLTS:");
    if (p == NULL) {
        p = strstr(line, "CCLK:");
    }
    return p == NULL ? line : p + 5;
}

static const char *find_first_digit(const char *s)
{
    while (*s != '\0' && !is_digit(*s)) {
        s++;
    }
    return *s == '\0' ? NULL : s;
}

static int read_uint(const char **pp, char delim, int max_digits, int *out)
{
    const char *p = *pp;
    int value = 0;
    int digits = 0;

    while (is_digit(*p)) {
        if (++digits > max_digits) {
            return -1;
        }
        value = value * 10 + (*p - '0');
        p++;
    }
    if (digits == 0) {
        return -1;
    }
    if (delim != '\0') {
        if (*p != delim) {
            return -1;
        }
        p++;
    }
    *pp = p;
    *out = value;
    return 0;
}

static bool is_leap(int year)
{
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

static int days_in_month(int year, int month)
{
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12) {
        return 0;
    }
    return (month == 2 && is_leap(year)) ? 29 : days[month - 1];
}

/* Howard Hinnant 的 civil calendar 算法：1970-01-01 为 0。 */
static int64_t days_from_civil(int y, int m, int d)
{
    if (m <= 2) {
        y--;
    }
    int era = (y >= 0 ? y : y - 399) / 400;
    int yoe = y - era * 400;
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + doe - 719468;
}

static void civil_from_days(int64_t z, int *y, int *m, int *d)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int doe = (int)(z - era * 146097);
    int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int yy = yoe + (int)(era * 400);
    int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int mp = (5 * doy + 2) / 153;

    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp + (mp < 10 ? 3 : -9);
    *y = yy + (*m <= 2 ? 1 : 0);
}

void bkl_time_split_budget(uint32_t total_ms, uint32_t *qlts_ms, uint32_t *cclk_ms,
                           uint32_t *gnss_ms)
{
    uint32_t third = total_ms / 3;
    if (qlts_ms != NULL) {
        *qlts_ms = third;
    }
    if (cclk_ms != NULL) {
        *cclk_ms = third;
    }
    if (gnss_ms != NULL) {
        /* 余数全部留给 GNSS，保证前两个源超时后仍有机会定位。 */
        *gnss_ms = total_ms - third * 2;
    }
}

int bkl_time_epoch_utc(int year, int month, int day, int hour, int minute, int second,
                       int64_t *epoch_s)
{
    if (epoch_s == NULL || month < 1 || month > 12 || day < 1 ||
        day > days_in_month(year, month) || hour < 0 || hour > 23 ||
        minute < 0 || minute > 59 || second < 0 || second > 59) {
        return -1;
    }

    int64_t epoch = days_from_civil(year, month, day) * 86400 +
                    (int64_t)hour * 3600 + (int64_t)minute * 60 + second;
    if (!bkl_time_is_valid(epoch)) {
        return -1;
    }

    *epoch_s = epoch;
    return 0;
}

static int parse_datetime(const char *line, bool is_local_time, int64_t *epoch_s)
{
    if (line == NULL || epoch_s == NULL) {
        return -1;
    }

    const char *p = find_first_digit(find_payload(line));
    if (p == NULL) {
        return -1;
    }

    int year;
    int month;
    int day;
    int hour;
    int minute;
    int second;
    int tz_quarters;

    if (read_uint(&p, '/', 4, &year) != 0 || read_uint(&p, '/', 2, &month) != 0 ||
        read_uint(&p, ',', 2, &day) != 0 || read_uint(&p, ':', 2, &hour) != 0 ||
        read_uint(&p, ':', 2, &minute) != 0 || read_uint(&p, '\0', 2, &second) != 0) {
        return -1;
    }
    if (*p != '+' && *p != '-') {
        return -1;
    }
    int sign = (*p == '-') ? -1 : 1;
    p++;
    if (read_uint(&p, '\0', 2, &tz_quarters) != 0 || tz_quarters > 56) {
        return -1;
    }
    tz_quarters *= sign;

    if (year < 100) {
        year += (year >= 70) ? 1900 : 2000;
    }
    if (month < 1 || month > 12 || day < 1 || day > days_in_month(year, month) ||
        hour > 23 || minute > 59 || second > 59) {
        return -1;
    }

    int64_t epoch = days_from_civil(year, month, day) * 86400 +
                    (int64_t)hour * 3600 + (int64_t)minute * 60 + second;
    if (is_local_time) {
        epoch -= (int64_t)tz_quarters * 900;
    }
    if (!bkl_time_is_valid(epoch)) {
        return -1;
    }

    *epoch_s = epoch;
    return 0;
}

int bkl_time_parse_qlts(const char *line, int64_t *epoch_s)
{
    return parse_datetime(line, true, epoch_s);
}

int bkl_time_parse_cclk(const char *line, int64_t *epoch_s)
{
    return parse_datetime(line, false, epoch_s);
}

int bkl_time_format_cclk(int64_t epoch_s, char *out, size_t out_cap)
{
    if (out == NULL || out_cap == 0 || !bkl_time_is_valid(epoch_s)) {
        return -1;
    }

    int64_t days = epoch_s / 86400;
    int64_t secs = epoch_s % 86400;
    if (secs < 0) {
        secs += 86400;
        days--;
    }

    int year;
    int month;
    int day;
    civil_from_days(days, &year, &month, &day);

    int hour = (int)(secs / 3600);
    int minute = (int)((secs % 3600) / 60);
    int second = (int)(secs % 60);
    int n = snprintf(out, out_cap, "%02d/%02d/%02d,%02d:%02d:%02d+00",
                     year % 100, month, day, hour, minute, second);
    if (n < 0 || (size_t)n >= out_cap) {
        return -1;
    }
    return 0;
}
