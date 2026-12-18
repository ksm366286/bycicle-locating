#include "modem_at.h"

#include <stdio.h>
#include <string.h>

#include "at_parser.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "bkl.at";

#define BKL_AT_URC_MAX 4
#define BKL_AT_READ_CHUNK 256
#define BKL_AT_PROBE_TIMEOUT_MS 1000
#define BKL_AT_PROBE_ATTEMPTS 3
#define BKL_AT_STALE_MS 3000

static int s_uart_num = -1;
static bool s_uart_ready;
static volatile bool s_modem_ready;
static volatile bool s_log_rx;

/* 串行化调用方；响应状态由 s_state_lock 保护。 */
static SemaphoreHandle_t s_cmd_lock;
static SemaphoreHandle_t s_state_lock;
static SemaphoreHandle_t s_resp_sem;

static portMUX_TYPE s_urc_lock = portMUX_INITIALIZER_UNLOCKED;
static bkl_urc_handler_t s_urc_handlers[BKL_AT_URC_MAX];
static void *s_urc_ctx[BKL_AT_URC_MAX];
static size_t s_urc_count;

/* 读任务拥有累加器；超时重试时由命令方请求复位。 */
static portMUX_TYPE s_acc_lock = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_acc_reset_req;

/* 两段式命令的提示符：'>' 或一行（例如 QFUPL 的 CONNECT）。 */
static SemaphoreHandle_t s_prompt_lock;
static SemaphoreHandle_t s_prompt_sem;
static bool s_prompt_armed;
static bool s_prompt_failed;
static char s_prompt_prefix[BKL_AT_LINE_MAX];
static char s_prompt_err_line[BKL_AT_LINE_MAX];

static struct {
    bkl_at_cmd_state_t state;
    bkl_at_action_t result;
    const char *expect_prefix;
    char line[BKL_AT_LINE_MAX];
} s_cmd_state;

/* 超时后短暂丢弃迟到的响应行，避免被当成 URC 分发。 */
static char s_stale_prefix[BKL_AT_LINE_MAX];
static TickType_t s_stale_until;

/* 日志脱敏：QMTCONN 携带设备密码，任何日志都不得输出原文。 */
static const char *redacted_cmd(const char *cmd)
{
    if (cmd != NULL && strstr(cmd, "QMTCONN") != NULL) {
        return "AT+QMTCONN=<redacted>";
    }
    return cmd;
}

static const char *skip_ws(const char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    return s;
}

static bool line_matches(const char *line, const char *prefix)
{
    if (prefix == NULL || *prefix == '\0') {
        return false;
    }
    line = skip_ws(line);
    return strncmp(line, prefix, strlen(prefix)) == 0;
}

static void copy_state_line(const char *line)
{
    size_t n = strlen(line);
    if (n >= sizeof(s_cmd_state.line)) {
        n = sizeof(s_cmd_state.line) - 1;
    }
    memcpy(s_cmd_state.line, line, n);
    s_cmd_state.line[n] = '\0';
}

static void dispatch_urc(const char *line)
{
    bkl_urc_handler_t handlers[BKL_AT_URC_MAX];
    void *ctx[BKL_AT_URC_MAX];
    size_t count;

    taskENTER_CRITICAL(&s_urc_lock);
    count = s_urc_count;
    memcpy(handlers, s_urc_handlers, sizeof(handlers));
    memcpy(ctx, s_urc_ctx, sizeof(ctx));
    taskEXIT_CRITICAL(&s_urc_lock);

    for (size_t i = 0; i < count; i++) {
        if (handlers[i] != NULL) {
            (void)handlers[i](line, ctx[i]);
        }
    }
}

static void copy_out(char *out, size_t out_cap, const char *src)
{
    if (out == NULL || out_cap == 0) {
        return;
    }
    size_t n = strlen(src);
    if (n >= out_cap) {
        n = out_cap - 1;
    }
    memcpy(out, src, n);
    out[n] = '\0';
}

static TickType_t lock_wait_ticks(uint32_t timeout_ms)
{
    uint32_t wait_ms = timeout_ms > UINT32_MAX - 1000U ? UINT32_MAX : timeout_ms + 1000U;
    return pdMS_TO_TICKS(wait_ms);
}

static void handle_line(const char *line)
{
    bkl_at_line_kind_t kind = bkl_at_classify_line(line, NULL);
    bool is_rdy = bkl_at_is_rdy(line);

    /* 模组重启：清掉就绪状态、立刻中止在途命令，再把 RDY 分发给上层清理会话。 */
    if (is_rdy) {
        s_modem_ready = false;
        bool wake = false;
        xSemaphoreTake(s_state_lock, portMAX_DELAY);
        if (s_cmd_state.state.pending) {
            s_cmd_state.state.pending = false;
            copy_state_line(line);
            s_cmd_state.result = BKL_AT_ACTION_ERROR;
            wake = true;
        }
        xSemaphoreGive(s_state_lock);
        if (wake) {
            xSemaphoreGive(s_resp_sem);
        }
        dispatch_urc(line);
        return;
    }

    bool matches = false;
    bkl_at_action_t action;

    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    if (!s_cmd_state.state.pending) {
        if (s_stale_prefix[0] != '\0') {
            bool expired = (int32_t)(xTaskGetTickCount() - s_stale_until) >= 0;
            bool stale_match = kind == BKL_AT_LINE_URC &&
                               line_matches(line, s_stale_prefix);
            if (expired || stale_match) {
                s_stale_prefix[0] = '\0';
                if (stale_match) {
                    xSemaphoreGive(s_state_lock);
                    return;
                }
            }
        }
    } else if (!s_cmd_state.state.expect_ok && s_cmd_state.expect_prefix != NULL) {
        matches = line_matches(line, s_cmd_state.expect_prefix);
    }

    action = bkl_at_state_step(&s_cmd_state.state, kind, matches);

    if (action == BKL_AT_ACTION_MATCH) {
        copy_state_line(line);
    } else if (action == BKL_AT_ACTION_COMPLETE) {
        if (matches || s_cmd_state.line[0] == '\0') {
            copy_state_line(line);
        }
        s_cmd_state.result = action;
    } else if (action == BKL_AT_ACTION_ERROR) {
        copy_state_line(line);
        s_cmd_state.result = action;
    } else if (action == BKL_AT_ACTION_NO_MATCH) {
        s_cmd_state.line[0] = '\0';
        s_cmd_state.result = action;
    }
    xSemaphoreGive(s_state_lock);

    if (action == BKL_AT_ACTION_COMPLETE || action == BKL_AT_ACTION_ERROR ||
        action == BKL_AT_ACTION_NO_MATCH) {
        xSemaphoreGive(s_resp_sem);
    } else if (action == BKL_AT_ACTION_URC) {
        dispatch_urc(line);
    }
}

static void reader_task(void *arg)
{
    (void)arg;
    uint8_t chunk[BKL_AT_READ_CHUNK];
    char line[BKL_AT_LINE_MAX];
    bkl_at_line_acc_t acc;
    bkl_at_line_acc_reset(&acc);

    for (;;) {
        int n = uart_read_bytes(s_uart_num, chunk, sizeof(chunk), pdMS_TO_TICKS(20));

        taskENTER_CRITICAL(&s_acc_lock);
        bool reset = s_acc_reset_req;
        s_acc_reset_req = false;
        taskEXIT_CRITICAL(&s_acc_lock);
        if (reset) {
            bkl_at_line_acc_reset(&acc);
        }

        if (n > 0 && s_log_rx) {
            char hex[3 * 16 + 1];
            int hn = n > 16 ? 16 : n;
            for (int i = 0; i < hn; i++) {
                snprintf(hex + i * 3, 4, "%02X ", chunk[i]);
            }
            ESP_LOGI(TAG, "RX %d 字节: %s", n, hex);
        }

        for (int i = 0; i < n; i++) {
            char c = (char)chunk[i];
            if (c == '>') {
                bool prompt = false;
                xSemaphoreTake(s_prompt_lock, portMAX_DELAY);
                if (s_prompt_armed && s_prompt_prefix[0] == '\0') {
                    s_prompt_armed = false;
                    s_prompt_failed = false;
                    prompt = true;
                }
                xSemaphoreGive(s_prompt_lock);
                if (prompt) {
                    bkl_at_line_acc_reset(&acc);
                    xSemaphoreGive(s_prompt_sem);
                    continue;
                }
            }

            int r = bkl_at_line_acc_feed(&acc, c, line, sizeof(line));
            if (r == 1) {
                if (s_log_rx && strstr(line, "QMTCONN") == NULL) {
                    ESP_LOGI(TAG, "RX: %s", line);
                }

                bool prompt_ok = false;
                bool prompt_err = false;
                bool is_rdy = bkl_at_is_rdy(line);
                bkl_at_line_kind_t kind = bkl_at_classify_line(line, NULL);

                xSemaphoreTake(s_prompt_lock, portMAX_DELAY);
                if (s_prompt_armed) {
                    if (s_prompt_prefix[0] != '\0' && line_matches(line, s_prompt_prefix)) {
                        s_prompt_armed = false;
                        s_prompt_failed = false;
                        prompt_ok = true;
                    } else if (kind == BKL_AT_LINE_ERROR || is_rdy) {
                        s_prompt_armed = false;
                        s_prompt_failed = true;
                        copy_out(s_prompt_err_line, sizeof(s_prompt_err_line), line);
                        prompt_err = true;
                    }
                }
                xSemaphoreGive(s_prompt_lock);

                if (prompt_ok) {
                    xSemaphoreGive(s_prompt_sem);
                } else if (prompt_err) {
                    xSemaphoreGive(s_prompt_sem);
                    if (is_rdy) {
                        handle_line(line);
                    }
                } else {
                    handle_line(line);
                }
            } else if (r < 0) {
                ESP_LOGW(TAG, "AT line dropped (too long)");
            }
        }
    }
}

static void request_acc_reset(void)
{
    taskENTER_CRITICAL(&s_acc_lock);
    s_acc_reset_req = true;
    taskEXIT_CRITICAL(&s_acc_lock);
}

static esp_err_t write_raw(const void *data, size_t len)
{
    const uint8_t *p = data;
    size_t off = 0;
    while (off < len) {
        int n = uart_write_bytes(s_uart_num, (const char *)p + off, len - off);
        if (n < 0) {
            return ESP_FAIL;
        }
        if (n == 0) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        off += (size_t)n;
    }
    return ESP_OK;
}

static esp_err_t send_cmd(const char *cmd)
{
    esp_err_t err = write_raw(cmd, strlen(cmd));
    if (err == ESP_OK) {
        err = write_raw("\r\n", 2);
    }
    return err;
}

static void begin_command(const char *expect_prefix, bool allow_urc_after_ok)
{
    bool expect_ok = expect_prefix == NULL || expect_prefix[0] == '\0' ||
                     strcmp(expect_prefix, "OK") == 0;

    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_cmd_state.expect_prefix = expect_ok ? NULL : expect_prefix;
    s_cmd_state.line[0] = '\0';
    s_cmd_state.result = BKL_AT_ACTION_IGNORE;
    s_stale_prefix[0] = '\0';
    if (expect_ok || allow_urc_after_ok) {
        bkl_at_state_begin(&s_cmd_state.state, expect_ok);
    } else {
        bkl_at_state_begin_sync(&s_cmd_state.state);
    }
    xSemaphoreGive(s_state_lock);
}

static void abort_command(void)
{
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_cmd_state.state.pending = false;
    if (!s_cmd_state.state.expect_ok && s_cmd_state.expect_prefix != NULL &&
        s_cmd_state.expect_prefix[0] != '\0') {
        size_t n = strlen(s_cmd_state.expect_prefix);
        if (n >= sizeof(s_stale_prefix)) {
            n = sizeof(s_stale_prefix) - 1;
        }
        memcpy(s_stale_prefix, s_cmd_state.expect_prefix, n);
        s_stale_prefix[n] = '\0';
        s_stale_until = xTaskGetTickCount() + pdMS_TO_TICKS(BKL_AT_STALE_MS);
    }
    s_cmd_state.expect_prefix = NULL;
    xSemaphoreGive(s_state_lock);
}

static esp_err_t wait_result(uint32_t timeout_ms, char *out, size_t out_cap, bool *ok_seen_out)
{
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    if (ok_seen_out != NULL) {
        *ok_seen_out = false;
    }

    for (;;) {
        TickType_t remaining = deadline - xTaskGetTickCount();
        if ((int32_t)remaining <= 0 || xSemaphoreTake(s_resp_sem, remaining) != pdTRUE) {
            if (ok_seen_out != NULL) {
                xSemaphoreTake(s_state_lock, portMAX_DELAY);
                *ok_seen_out = s_cmd_state.state.ok_seen;
                xSemaphoreGive(s_state_lock);
            }
            return ESP_ERR_TIMEOUT;
        }

        bkl_at_action_t result;
        char line[BKL_AT_LINE_MAX];
        xSemaphoreTake(s_state_lock, portMAX_DELAY);
        result = s_cmd_state.result;
        memcpy(line, s_cmd_state.line, sizeof(line));
        if (result == BKL_AT_ACTION_COMPLETE || result == BKL_AT_ACTION_ERROR ||
            result == BKL_AT_ACTION_NO_MATCH) {
            s_cmd_state.expect_prefix = NULL;
        }
        xSemaphoreGive(s_state_lock);

        if (result != BKL_AT_ACTION_COMPLETE && result != BKL_AT_ACTION_ERROR &&
            result != BKL_AT_ACTION_NO_MATCH) {
            continue; /* 迟到/伪信号，继续等 */
        }
        copy_out(out, out_cap, line);
        if (result == BKL_AT_ACTION_COMPLETE) {
            return ESP_OK;
        }
        if (result == BKL_AT_ACTION_NO_MATCH) {
            return ESP_ERR_NOT_FOUND;
        }
        return ESP_ERR_INVALID_RESPONSE;
    }
}

static esp_err_t cmd_internal(const char *cmd, const char *expect_prefix,
                              char *out, size_t out_cap, uint32_t timeout_ms,
                              bool allow_urc_after_ok, int attempts,
                              bool retry_on_error, bool log_rx)
{
    if (cmd == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_uart_ready || s_cmd_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_cmd_lock, lock_wait_ticks(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    if (log_rx) {
        s_log_rx = true;
    }

    esp_err_t result = ESP_ERR_TIMEOUT;
    bool ok_seen = false;
    TickType_t start = xTaskGetTickCount();

    for (int attempt = 0; attempt < attempts; attempt++) {
        while (xSemaphoreTake(s_resp_sem, 0) == pdTRUE) {
        }
        begin_command(expect_prefix, allow_urc_after_ok);

        if (attempt > 0) {
            /* 只复位累加器；uart_flush_input 与读任务争用 rx_mux，可能挂死。 */
            request_acc_reset();
        }

        if (log_rx) {
            ESP_LOGI(TAG, "TX(第 %d 次): %s", attempt + 1, redacted_cmd(cmd));
        }
        if (send_cmd(cmd) != ESP_OK) {
            abort_command();
            result = ESP_FAIL;
            break;
        }

        result = wait_result(timeout_ms, out, out_cap, &ok_seen);
        if (result == ESP_OK || result == ESP_ERR_NOT_FOUND) {
            break;
        }
        if (result == ESP_ERR_INVALID_RESPONSE && !retry_on_error) {
            break;
        }
        if (result == ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "AT 超时: %s（第 %d 次）", redacted_cmd(cmd), attempt + 1);
            abort_command();
        }
    }

    if (result == ESP_ERR_TIMEOUT) {
        abort_command();
        request_acc_reset();
    }

    if (log_rx) {
        s_log_rx = false;
    }
    xSemaphoreGive(s_cmd_lock);

    if (result != ESP_OK && result != ESP_ERR_NOT_FOUND) {
        /* 只有在模组连 OK 都没回时才判定 UART 链路断开；
         * 异步 URC 命令已收到 OK 仅表示网络侧超时，不应清掉 UART 就绪状态。 */
        if (result == ESP_ERR_TIMEOUT && !ok_seen) {
            s_modem_ready = false;
        }
        ESP_LOGW(TAG, "AT 命令失败: %s -> %s (%lu ms)", redacted_cmd(cmd), esp_err_to_name(result),
                 (unsigned long)((xTaskGetTickCount() - start) * portTICK_PERIOD_MS));
    }
    return result;
}

static esp_err_t probe_modem(void)
{
    /* 上电毛刺可能在模组缓冲留下残字节导致第一次 AT 回 ERROR，探测阶段允许重试。 */
    esp_err_t err = cmd_internal("AT", "OK", NULL, 0, BKL_AT_PROBE_TIMEOUT_MS,
                                 false, BKL_AT_PROBE_ATTEMPTS, true, true);
    if (err != ESP_OK) {
        s_modem_ready = false;
        return err;
    }
    err = cmd_internal("ATE0", "OK", NULL, 0, BKL_AT_PROBE_TIMEOUT_MS,
                       false, 2, false, false);
    if (err != ESP_OK) {
        s_modem_ready = false;
        ESP_LOGW(TAG, "ATE0 关闭回显失败（%s）", esp_err_to_name(err));
        return err;
    }
    /* EC800M 默认 urcport 为 "usbat"，插 USB 或部分出厂配置下 +QMTSTAT/RDY
     * 不会发到主串口；强制路由到 uart1 保证 ESP32 能及时感知掉线与重启。 */
    if (cmd_internal("AT+QURCCFG=\"urcport\",\"uart1\"", "OK", NULL, 0,
                     BKL_AT_PROBE_TIMEOUT_MS, false, 1, false, false) != ESP_OK) {
        ESP_LOGW(TAG, "配置 URC 端口为 uart1 失败（忽略并继续）");
    }
    s_modem_ready = true;
    return ESP_OK;
}

esp_err_t bkl_at_init(int uart_num, int tx_gpio, int rx_gpio, int baud)
{
    if (uart_num < 0 || uart_num >= UART_NUM_MAX ||
        tx_gpio < 0 || rx_gpio < 0 || baud <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_uart_ready) {
        if (s_modem_ready) {
            return ESP_OK;
        }
        esp_err_t err = probe_modem();
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "AT ready（重试成功）");
        }
        return err;
    }

    if (s_cmd_lock == NULL) {
        s_cmd_lock = xSemaphoreCreateMutex();
    }
    if (s_state_lock == NULL) {
        s_state_lock = xSemaphoreCreateMutex();
    }
    if (s_resp_sem == NULL) {
        s_resp_sem = xSemaphoreCreateBinary();
    }
    if (s_prompt_lock == NULL) {
        s_prompt_lock = xSemaphoreCreateMutex();
    }
    if (s_prompt_sem == NULL) {
        s_prompt_sem = xSemaphoreCreateBinary();
    }
    if (s_cmd_lock == NULL || s_state_lock == NULL || s_resp_sem == NULL ||
        s_prompt_lock == NULL || s_prompt_sem == NULL) {
        ESP_LOGE(TAG, "无法创建 AT 引擎同步对象");
        return ESP_ERR_NO_MEM;
    }

    const uart_config_t cfg = {
        .baud_rate = baud,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_XTAL,
    };

    esp_err_t err = uart_param_config(uart_num, &cfg);
    if (err == ESP_OK) {
        err = uart_set_pin(uart_num, tx_gpio, rx_gpio, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART 配置失败: %s", esp_err_to_name(err));
        return err;
    }
    /* IDF 的 uart_set_pin 不给 RX 开内部上拉；电平转换为开漏时上升沿会变慢。 */
    gpio_pullup_en((gpio_num_t)tx_gpio);
    gpio_pullup_en((gpio_num_t)rx_gpio);
    err = uart_driver_install(uart_num, 4096, 4096, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "uart_driver_install(%d) 失败: %s", uart_num, esp_err_to_name(err));
        return err;
    }

    /* 读任务启动前清一次 RX FIFO，丢弃复位毛刺字节。 */
    (void)uart_flush_input(uart_num);
    s_uart_num = uart_num;

    if (xTaskCreate(reader_task, "bkl_at_rx", 4096, NULL, 10, NULL) != pdPASS) {
        ESP_LOGE(TAG, "无法创建 AT 读任务");
        (void)uart_driver_delete(uart_num);
        s_uart_num = -1;
        return ESP_ERR_NO_MEM;
    }
    s_uart_ready = true;

    err = probe_modem();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "模组无应答（%s，uart=%d tx=%d rx=%d baud=%d），UART 已就绪，可稍后重试",
                 esp_err_to_name(err), uart_num, tx_gpio, rx_gpio, baud);
        return err;
    }

    ESP_LOGI(TAG, "AT ready (uart=%d tx=%d rx=%d baud=%d)", uart_num, tx_gpio, rx_gpio, baud);
    return ESP_OK;
}

esp_err_t bkl_at_cmd(const char *cmd, const char *expect_prefix,
                     char *out, size_t out_cap, uint32_t timeout_ms)
{
    return cmd_internal(cmd, expect_prefix, out, out_cap, timeout_ms, false, 2, false, false);
}

esp_err_t bkl_at_cmd_once(const char *cmd, const char *expect_prefix,
                          char *out, size_t out_cap, uint32_t timeout_ms)
{
    return cmd_internal(cmd, expect_prefix, out, out_cap, timeout_ms, false, 1, false, false);
}

esp_err_t bkl_at_cmd_urc(const char *cmd, const char *expect_urc,
                         char *out, size_t out_cap, uint32_t timeout_ms)
{
    if (expect_urc == NULL || expect_urc[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    return cmd_internal(cmd, expect_urc, out, out_cap, timeout_ms, true, 1, false, false);
}

esp_err_t bkl_at_expect(const char *expect_prefix, char *out, size_t out_cap,
                        uint32_t timeout_ms)
{
    if (expect_prefix == NULL || expect_prefix[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_uart_ready || s_cmd_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_cmd_lock, lock_wait_ticks(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    while (xSemaphoreTake(s_resp_sem, 0) == pdTRUE) {
    }
    begin_command(expect_prefix, true);
    bool ok_seen = false;
    esp_err_t result = wait_result(timeout_ms, out, out_cap, &ok_seen);
    if (result == ESP_ERR_TIMEOUT) {
        abort_command();
    }
    xSemaphoreGive(s_cmd_lock);
    return result;
}

esp_err_t bkl_at_upload(const char *cmd, const char *prompt_line,
                        const void *data, size_t len,
                        const char *expect_final, char *out, size_t out_cap,
                        uint32_t timeout_ms)
{
    if (cmd == NULL || expect_final == NULL || expect_final[0] == '\0' ||
        (len > 0 && data == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_uart_ready || s_cmd_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_cmd_lock, lock_wait_ticks(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    while (xSemaphoreTake(s_resp_sem, 0) == pdTRUE) {
    }
    while (xSemaphoreTake(s_prompt_sem, 0) == pdTRUE) {
    }

    xSemaphoreTake(s_prompt_lock, portMAX_DELAY);
    size_t n = prompt_line == NULL ? 0 : strlen(prompt_line);
    if (n >= sizeof(s_prompt_prefix)) {
        n = sizeof(s_prompt_prefix) - 1;
    }
    if (n > 0) {
        memcpy(s_prompt_prefix, prompt_line, n);
    }
    s_prompt_prefix[n] = '\0';
    s_prompt_err_line[0] = '\0';
    s_prompt_failed = false;
    s_prompt_armed = true;
    xSemaphoreGive(s_prompt_lock);

    esp_err_t result = send_cmd(cmd);
    if (result != ESP_OK) {
        xSemaphoreTake(s_prompt_lock, portMAX_DELAY);
        s_prompt_armed = false;
        xSemaphoreGive(s_prompt_lock);
        xSemaphoreGive(s_cmd_lock);
        return result;
    }

    if (xSemaphoreTake(s_prompt_sem, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        xSemaphoreTake(s_prompt_lock, portMAX_DELAY);
        s_prompt_armed = false;
        xSemaphoreGive(s_prompt_lock);
        request_acc_reset();
        s_modem_ready = false;
        xSemaphoreGive(s_cmd_lock);
        ESP_LOGW(TAG, "两段式命令等提示符超时: %s", redacted_cmd(cmd));
        return ESP_ERR_TIMEOUT;
    }

    bool prompt_failed = false;
    char prompt_err[BKL_AT_LINE_MAX];
    prompt_err[0] = '\0';
    xSemaphoreTake(s_prompt_lock, portMAX_DELAY);
    s_prompt_armed = false;
    prompt_failed = s_prompt_failed;
    if (prompt_failed) {
        memcpy(prompt_err, s_prompt_err_line, sizeof(prompt_err));
    }
    xSemaphoreGive(s_prompt_lock);

    if (prompt_failed) {
        copy_out(out, out_cap, prompt_err);
        xSemaphoreGive(s_cmd_lock);
        ESP_LOGW(TAG, "两段式命令被模组拒绝: %s -> %s", redacted_cmd(cmd), prompt_err);
        return ESP_ERR_INVALID_RESPONSE;
    }

    /* 先进入等待态再写载荷：回执可能很快，不能让它落在 pending 之前。 */
    begin_command(expect_final, true);
    result = write_raw(data, len);
    if (result != ESP_OK) {
        abort_command();
        xSemaphoreGive(s_cmd_lock);
        return result;
    }

    bool ok_seen = false;
    result = wait_result(timeout_ms, out, out_cap, &ok_seen);
    if (result == ESP_ERR_TIMEOUT) {
        abort_command();
        request_acc_reset();
        if (!ok_seen) {
            s_modem_ready = false;
        }
        ESP_LOGW(TAG, "两段式命令等回执超时: %s (ok_seen=%d)",
                 redacted_cmd(cmd), ok_seen ? 1 : 0);
    }
    xSemaphoreGive(s_cmd_lock);
    return result;
}

esp_err_t bkl_at_register_urc(bkl_urc_handler_t handler, void *ctx)
{
    if (handler == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = ESP_OK;
    taskENTER_CRITICAL(&s_urc_lock);
    if (s_urc_count >= BKL_AT_URC_MAX) {
        err = ESP_ERR_NO_MEM;
    } else {
        s_urc_handlers[s_urc_count] = handler;
        s_urc_ctx[s_urc_count] = ctx;
        s_urc_count++;
    }
    taskEXIT_CRITICAL(&s_urc_lock);
    return err;
}

bool bkl_at_ready(void)
{
    return s_modem_ready;
}
