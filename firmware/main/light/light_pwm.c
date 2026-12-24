#include "light_pwm.h"

#include "driver/ledc.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

static const char *TAG = "bkl.light";

#define BKL_LIGHT_LEDC_MODE     LEDC_LOW_SPEED_MODE
#define BKL_LIGHT_LEDC_TIMER    LEDC_TIMER_0
#define BKL_LIGHT_LEDC_CHANNEL  LEDC_CHANNEL_0
#define BKL_LIGHT_LEDC_RES      LEDC_TIMER_10_BIT
#define BKL_LIGHT_LEDC_MAX_DUTY ((1u << 10) - 1u)
/* 1 kHz 兼顾普通 MOSFET 与带光耦的 TRIG/PWM 驱动板，避免高频滚降。 */
#define BKL_LIGHT_LEDC_FREQ_HZ  1000

typedef enum {
    LIGHT_CMD_FIND_ME = 1,
    LIGHT_CMD_SELFTEST = 2,
} light_cmd_t;

static bool s_inited;
static QueueHandle_t s_queue;
static TaskHandle_t s_task;

static esp_err_t apply_percent(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    uint32_t duty = ((uint32_t)percent * BKL_LIGHT_LEDC_MAX_DUTY) / 100u;
    esp_err_t err = ledc_set_duty(BKL_LIGHT_LEDC_MODE, BKL_LIGHT_LEDC_CHANNEL, duty);
    if (err != ESP_OK) {
        return err;
    }
    return ledc_update_duty(BKL_LIGHT_LEDC_MODE, BKL_LIGHT_LEDC_CHANNEL);
}

static void run_find_blink(void)
{
    ESP_LOGI(TAG, "开始找车闪烁：5 次（GPIO%d, 1 kHz PWM）", CONFIG_BKL_LIGHT_PWM_GPIO);
    for (int i = 0; i < 5; i++) {
        (void)apply_percent(100);
        vTaskDelay(pdMS_TO_TICKS(200));
        (void)apply_percent(0);
        if (i + 1 < 5) {
            vTaskDelay(pdMS_TO_TICKS(150));
        }
    }
    (void)apply_percent(0);
    ESP_LOGI(TAG, "找车闪烁完成（已熄灭）");
}

static void run_selftest(void)
{
    ESP_LOGI(TAG, "开始发光板自检（GPIO%d）：25%% → 60%% → 100%% 调光 + 5 次闪烁",
             CONFIG_BKL_LIGHT_PWM_GPIO);

    ESP_LOGI(TAG, "发光板亮度 25%%");
    (void)apply_percent(25);
    vTaskDelay(pdMS_TO_TICKS(800));

    ESP_LOGI(TAG, "发光板亮度 60%%");
    (void)apply_percent(60);
    vTaskDelay(pdMS_TO_TICKS(800));

    ESP_LOGI(TAG, "发光板亮度 100%%（全亮）");
    (void)apply_percent(100);
    vTaskDelay(pdMS_TO_TICKS(1000));

    (void)apply_percent(0);
    vTaskDelay(pdMS_TO_TICKS(400));

    run_find_blink();
}

static void light_task(void *arg)
{
    (void)arg;
    light_cmd_t cmd;
    for (;;) {
        if (xQueueReceive(s_queue, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (cmd == LIGHT_CMD_SELFTEST) {
            run_selftest();
        } else if (cmd == LIGHT_CMD_FIND_ME) {
            run_find_blink();
        }
    }
}

esp_err_t bkl_light_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    const ledc_timer_config_t timer_cfg = {
        .speed_mode = BKL_LIGHT_LEDC_MODE,
        .duty_resolution = BKL_LIGHT_LEDC_RES,
        .timer_num = BKL_LIGHT_LEDC_TIMER,
        .freq_hz = BKL_LIGHT_LEDC_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    esp_err_t err = ledc_timer_config(&timer_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_timer_config 失败（%s）", esp_err_to_name(err));
        return err;
    }

    const ledc_channel_config_t ch_cfg = {
        .gpio_num = CONFIG_BKL_LIGHT_PWM_GPIO,
        .speed_mode = BKL_LIGHT_LEDC_MODE,
        .channel = BKL_LIGHT_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = BKL_LIGHT_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    err = ledc_channel_config(&ch_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ledc_channel_config 失败（GPIO%d, %s）",
                 CONFIG_BKL_LIGHT_PWM_GPIO, esp_err_to_name(err));
        return err;
    }

    s_queue = xQueueCreate(4, sizeof(light_cmd_t));
    if (s_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(light_task, "bkl_light", 3072, NULL, 4, &s_task) != pdPASS) {
        vQueueDelete(s_queue);
        s_queue = NULL;
        return ESP_ERR_NO_MEM;
    }

    s_inited = true;
    ESP_LOGI(TAG, "发光板 PWM 就绪（GPIO%d, %d Hz, 默认熄灭）",
             CONFIG_BKL_LIGHT_PWM_GPIO, BKL_LIGHT_LEDC_FREQ_HZ);
    return ESP_OK;
}

esp_err_t bkl_light_set_percent(uint8_t percent)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    return apply_percent(percent);
}

esp_err_t bkl_light_find_me(void)
{
    if (!s_inited || s_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    light_cmd_t cmd = LIGHT_CMD_FIND_ME;
    return xQueueSend(s_queue, &cmd, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t bkl_light_selftest(void)
{
    if (!s_inited || s_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    light_cmd_t cmd = LIGHT_CMD_SELFTEST;
    return xQueueSend(s_queue, &cmd, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}
