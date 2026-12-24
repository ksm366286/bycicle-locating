#include "modem_time.h"

#include <stdbool.h>
#include <stdio.h>
#include <sys/time.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "modem_at.h"
#include "modem_gnss.h"
#include "modem_time_parse.h"

static const char *TAG = "bkl.time";

/*
 * 时间来源顺序（Quectel AT 手册的时间章节；随附版本未入库，章节号待按采购
 * 版本补齐）：
 *   AT+QLTS=2   网络同步后的本地时间（带 ±zz），换算成 UTC
 *   AT+CCLK?    模组时钟（通常已被网络同步）
 *   GNSS UTC → AT+CCLK 回写模组时钟
 *
 * 模组 TLS 栈用自身 RTC 校验 broker 证书，所以每次成功都必须把 UTC 写回
 * CCLK；写回失败就不能让 TLS 启动。
 */

static portMUX_TYPE s_time_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_valid;
static int64_t s_epoch_s;
static int64_t s_us_at_sync;

static void store_time(int64_t epoch_s)
{
    int64_t now_us = esp_timer_get_time();
    taskENTER_CRITICAL(&s_time_lock);
    s_epoch_s = epoch_s;
    s_us_at_sync = now_us;
    s_valid = true;
    taskEXIT_CRITICAL(&s_time_lock);
}

int64_t bkl_time_now_s(void)
{
    taskENTER_CRITICAL(&s_time_lock);
    bool valid = s_valid;
    int64_t epoch = s_epoch_s;
    int64_t then_us = s_us_at_sync;
    taskEXIT_CRITICAL(&s_time_lock);

    if (!valid) {
        return 0;
    }
    int64_t elapsed_us = esp_timer_get_time() - then_us;
    return epoch + elapsed_us / 1000000;
}

static esp_err_t set_module_clock(int64_t epoch_s)
{
    char ts[32];
    if (bkl_time_format_cclk(epoch_s, ts, sizeof(ts)) != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    char cmd[48];
    int n = snprintf(cmd, sizeof(cmd), "AT+CCLK=\"%s\"", ts);
    if (n < 0 || (size_t)n >= sizeof(cmd)) {
        return ESP_ERR_INVALID_SIZE;
    }
    return bkl_at_cmd_once(cmd, "OK", NULL, 0, 2000);
}

static esp_err_t accept_time(int64_t epoch_s, const char *source)
{
    if (!bkl_time_is_valid(epoch_s)) {
        ESP_LOGW(TAG, "%s 时间超出合理范围: %ld", source, (long)epoch_s);
        return ESP_ERR_INVALID_RESPONSE;
    }

    esp_err_t err = set_module_clock(epoch_s);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s 时间有效，但写入模组时钟失败（%s），TLS 不能安全启动",
                 source, esp_err_to_name(err));
        return err;
    }

    store_time(epoch_s);
    struct timeval tv = { .tv_sec = (time_t)epoch_s, .tv_usec = 0 };
    (void)settimeofday(&tv, NULL);

    ESP_LOGI(TAG, "time from %s: %ld", source, (long)epoch_s);
    return ESP_OK;
}

static uint32_t remaining_ms(uint32_t total_ms, TickType_t start)
{
    uint32_t elapsed = (uint32_t)((xTaskGetTickCount() - start) * portTICK_PERIOD_MS);
    return elapsed < total_ms ? total_ms - elapsed : 0;
}

typedef int (*time_parse_fn_t)(const char *line, int64_t *epoch_s);

/* 单次查询 AT 时间源：成功返回 ESP_OK，暂未校时返回 ESP_ERR_NOT_FOUND，
 * 模组明确报 ERROR 等不可恢复错返回 ESP_ERR_INVALID_RESPONSE。 */
static esp_err_t try_at_time_once(const char *cmd, const char *prefix,
                                  const char *source, time_parse_fn_t parse,
                                  uint32_t slice_ms, bool *logged_wait)
{
    char line[BKL_AT_LINE_MAX];
    line[0] = '\0';
    esp_err_t err = bkl_at_cmd_once(cmd, prefix, line, sizeof(line), slice_ms);
    if (err == ESP_OK) {
        int64_t epoch = 0;
        if (parse(line, &epoch) == 0) {
            esp_err_t aerr = accept_time(epoch, source);
            return aerr == ESP_OK ? ESP_OK : ESP_FAIL;
        }
        if (!*logged_wait) {
            ESP_LOGW(TAG, "%s 时间未就绪，等待网络/GNSS 校时: %s", source, line);
            *logged_wait = true;
        }
        return ESP_ERR_NOT_FOUND;
    }
    if (err == ESP_ERR_NOT_FOUND || err == ESP_ERR_TIMEOUT) {
        if (!*logged_wait) {
            ESP_LOGW(TAG, "%s 暂未返回有效时间（%s），继续等待",
                     source, esp_err_to_name(err));
            *logged_wait = true;
        }
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGW(TAG, "%s 查询失败（%s）: %s", source, esp_err_to_name(err), line);
    return err;
}

esp_err_t bkl_time_sync(uint32_t timeout_ms)
{
    if (!bkl_at_ready()) {
        return ESP_ERR_INVALID_STATE;
    }

    TickType_t start = xTaskGetTickCount();
    bool qlts_enabled = true;
    bool cclk_enabled = true;
    bool qlts_logged = false;
    bool cclk_logged = false;

    /* 轮询 QLTS → CCLK → GNSS：冷启动时 NITZ 可能晚于 AT 就绪数秒，
     * 轮询可避免单源返回 2070/1970 默认时钟后立刻放弃，也不会在单源白等 30 s。 */
    for (;;) {
        if (!bkl_at_ready()) {
            return ESP_ERR_INVALID_STATE;
        }
        uint32_t budget = remaining_ms(timeout_ms, start);
        if (budget == 0) {
            break;
        }

        if (qlts_enabled) {
            uint32_t slice = budget < 4000 ? budget : 4000;
            esp_err_t err = try_at_time_once("AT+QLTS=2", "+QLTS:", "QLTS",
                                             bkl_time_parse_qlts, slice, &qlts_logged);
            if (err == ESP_OK) {
                return ESP_OK;
            }
            if (err == ESP_ERR_INVALID_RESPONSE) {
                qlts_enabled = false;
            }
        }

        if (!bkl_at_ready()) {
            return ESP_ERR_INVALID_STATE;
        }
        budget = remaining_ms(timeout_ms, start);
        if (budget == 0) {
            break;
        }

        if (cclk_enabled) {
            uint32_t slice = budget < 4000 ? budget : 4000;
            esp_err_t err = try_at_time_once("AT+CCLK?", "+CCLK:", "CCLK",
                                             bkl_time_parse_cclk, slice, &cclk_logged);
            if (err == ESP_OK) {
                return ESP_OK;
            }
            if (err == ESP_ERR_INVALID_RESPONSE) {
                cclk_enabled = false;
            }
        }

        if (!bkl_at_ready()) {
            return ESP_ERR_INVALID_STATE;
        }
        budget = remaining_ms(timeout_ms, start);
        if (budget == 0) {
            break;
        }

        bkl_gnss_fix_t fix;
        esp_err_t gerr = bkl_gnss_read(&fix);
        if (gerr == ESP_OK && fix.valid && bkl_time_is_valid(fix.sample.ts_s)) {
            if (accept_time(fix.sample.ts_s, "GNSS") == ESP_OK) {
                return ESP_OK;
            }
        }

        budget = remaining_ms(timeout_ms, start);
        if (budget == 0) {
            break;
        }
        uint32_t sleep_ms = budget < 1000 ? budget : 1000;
        vTaskDelay(pdMS_TO_TICKS(sleep_ms));
    }

    ESP_LOGW(TAG, "time unavailable within %u ms", (unsigned)timeout_ms);
    return ESP_ERR_TIMEOUT;
}
