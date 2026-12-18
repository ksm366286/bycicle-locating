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

/* 链路不稳时不要把整个预算耗在一次等待上：按 4 s 分片重试。 */
static esp_err_t query_with_retry(const char *cmd, const char *prefix, char *line,
                                  size_t line_cap, uint32_t total_ms, TickType_t start)
{
    for (;;) {
        if (!bkl_at_ready()) {
            return ESP_ERR_INVALID_STATE;
        }
        uint32_t budget = remaining_ms(total_ms, start);
        if (budget == 0) {
            return ESP_ERR_TIMEOUT;
        }
        uint32_t slice = budget < 4000 ? budget : 4000;
        line[0] = '\0';
        esp_err_t err = bkl_at_cmd_once(cmd, prefix, line, line_cap, slice);
        if (err == ESP_OK) {
            return ESP_OK;
        }
        if (err != ESP_ERR_TIMEOUT) {
            return err;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

esp_err_t bkl_time_sync(uint32_t timeout_ms)
{
    if (!bkl_at_ready()) {
        return ESP_ERR_INVALID_STATE;
    }

    char line[BKL_AT_LINE_MAX];
    int64_t epoch = 0;

    /* 前序源各占 1/3，保证 QLTS/CCLK 持续超时时 GNSS 仍有回退预算。 */
    uint32_t qlts_ms = 0;
    uint32_t cclk_ms = 0;
    uint32_t gnss_ms = 0;
    bkl_time_split_budget(timeout_ms, &qlts_ms, &cclk_ms, &gnss_ms);

    line[0] = '\0';
    TickType_t q_start = xTaskGetTickCount();
    esp_err_t qerr = query_with_retry("AT+QLTS=2", "+QLTS:", line, sizeof(line),
                                      qlts_ms, q_start);
    if (qerr == ESP_OK) {
        if (bkl_time_parse_qlts(line, &epoch) == 0) {
            esp_err_t err = accept_time(epoch, "QLTS");
            if (err == ESP_OK) {
                return ESP_OK;
            }
        } else {
            ESP_LOGW(TAG, "QLTS 解析失败: %s", line);
        }
    } else {
        ESP_LOGW(TAG, "QLTS 查询失败（%s）: %s", esp_err_to_name(qerr), line);
    }

    if (!bkl_at_ready()) {
        return ESP_ERR_INVALID_STATE;
    }

    epoch = 0;
    line[0] = '\0';
    TickType_t c_start = xTaskGetTickCount();
    esp_err_t cerr = query_with_retry("AT+CCLK?", "+CCLK:", line, sizeof(line),
                                      cclk_ms, c_start);
    if (cerr == ESP_OK) {
        if (bkl_time_parse_cclk(line, &epoch) == 0) {
            esp_err_t err = accept_time(epoch, "CCLK");
            if (err == ESP_OK) {
                return ESP_OK;
            }
        } else {
            ESP_LOGW(TAG, "CCLK 解析失败: %s", line);
        }
    } else {
        ESP_LOGW(TAG, "CCLK 查询失败（%s）: %s", esp_err_to_name(cerr), line);
    }

    TickType_t g_start = xTaskGetTickCount();
    for (;;) {
        if (!bkl_at_ready()) {
            return ESP_ERR_INVALID_STATE;
        }
        uint32_t budget = remaining_ms(gnss_ms, g_start);
        if (budget == 0) {
            break;
        }

        bkl_gnss_fix_t fix;
        esp_err_t err = bkl_gnss_read(&fix);
        if (err == ESP_OK && fix.valid && bkl_time_is_valid(fix.sample.ts_s)) {
            if (accept_time(fix.sample.ts_s, "GNSS") == ESP_OK) {
                return ESP_OK;
            }
        }

        uint32_t sleep_ms = budget < 1000 ? budget : 1000;
        vTaskDelay(pdMS_TO_TICKS(sleep_ms));
    }

    ESP_LOGW(TAG, "time unavailable within %u ms", (unsigned)timeout_ms);
    return ESP_ERR_TIMEOUT;
}
