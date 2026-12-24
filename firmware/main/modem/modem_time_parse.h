#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * 纯时间解析：把 EC800M 的 +QLTS / +CCLK 响应换算成 UTC epoch 秒。
 * 不依赖 ESP-IDF，可在主机单测（与 docs/protocol.md 的“时间一律 UTC”一致）。
 */

/* 早于 2020-01-01 或晚于 2050-01-01 的时间视为模组默认/异常时钟：
 * EC800M 冷启动未同步 NITZ 前常见 1980/2000，且 AT+QLTS=2 会把未初始化的
 * 1970 年拼成 "2070/01/01"（东八区换算 UTC 后为 2069-12-31），必须拒收。 */
#define BKL_TIME_MIN_VALID_S 1577836800LL /* 2020-01-01 */
#define BKL_TIME_MAX_VALID_S 2524608000LL /* 2050-01-01；上界不含 */

/* 时间是否落在 [2020-01-01, 2050-01-01) 内。 */
bool bkl_time_is_valid(int64_t epoch_s);

/* 由 UTC 年月日时分秒换算 epoch；字段越界或时间不在合理范围返回 -1。 */
int bkl_time_epoch_utc(int year, int month, int day, int hour, int minute, int second,
                       int64_t *epoch_s);

/* 把时间同步总预算切成 QLTS/CCLK/GNSS 三段，保证前序源超时后仍留有
 * GNSS 回退预算。指针可为 NULL。 */
void bkl_time_split_budget(uint32_t total_ms, uint32_t *qlts_ms, uint32_t *cclk_ms,
                           uint32_t *gnss_ms);

/* 接受 "+QLTS: \"yy/MM/dd,hh:mm:ss±zz[,dst]\"" 或 "+CCLK: ..."；
 * 也接受不带前缀/引号的同类日期串。±zz 为 15 分钟时区步长。
 *
 * 注意 EC800MCNGB 实测差异（2026-12-18）：
 *   - AT+QLTS=2 返回本地时间 + 时区偏移（如 14:26:55+32），需减去 ±zz*15 min 得 UTC；
 *   - AT+CCLK? 返回的 hh:mm:ss 已经是 GMT/UTC（如 06:26:56+32），±zz 仅作时区标注，
 *     不再相减（否则会偏慢 8 小时）。
 * 返回 0 成功；-1 格式错误、字段越界或时间不在合理范围。 */
int bkl_time_parse_qlts(const char *line, int64_t *epoch_s);
int bkl_time_parse_cclk(const char *line, int64_t *epoch_s);

/* UTC epoch → "yy/MM/dd,hh:mm:ss+00"（AT+CCLK 参数，不含外层引号）。
 * 返回 0 成功；-1 参数错误、时间无效或 out 太小。 */
int bkl_time_format_cclk(int64_t epoch_s, char *out, size_t out_cap);
