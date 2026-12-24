#include <stdio.h>
#include <string.h>

#include "driver/i2c_master.h"
#ifdef CONFIG_BKL_NFC_PROVISION_SERIAL
#include "driver/uart.h"
#endif
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "app_types.h"
#include "audio_out.h"
#include "ble_status.h"
#include "dev_config.h"
#include "light_pwm.h"
#include "modem_at.h"
#include "modem_gnss.h"
#include "modem_mqtt.h"
#include "modem_time.h"
#include "power_mgr.h"
#include "proto_encode.h"
#include "ringbuf.h"
#include "seq_store.h"
#include "st25dv.h"
#include "uploader.h"

static const char *TAG = "bkl";

/* TODO(M1): 改为由构建注入（git describe --tags）或编译期宏，避免手工漏改。 */
#define BKL_FIRMWARE_VERSION "0.1.0"

/* M1a 使用 RAM 后端（64 条）；LittleFS 与离线补传属 M1b。 */
#define BKL_RING_RECORDS 64
static bkl_point_t s_records[BKL_RING_RECORDS];

static bkl_ringbuf_t s_ring;
static bkl_uploader_t s_uploader;

static bkl_dev_config_t s_cfg;
static char s_topic_telemetry[64];
static char s_topic_status[64];
static char s_scratch[4096];
static char s_status_scratch[512];
static char s_will_scratch[512];
static size_t s_will_len;
static bool s_will_valid;
static volatile bool s_gps_fix;
static i2c_master_bus_handle_t s_i2c_bus;
static bool s_nfc_ready;

/* --- RAM 版存储后端 --- */

static int ram_write(void *ctx, uint32_t offset, const void *src, size_t len)
{
    uint32_t cap = (uint32_t)sizeof(s_records);
    if (offset > cap || len > cap - offset) {
        return -1;
    }
    memcpy((uint8_t *)ctx + offset, src, len);
    return 0;
}

static int ram_read(void *ctx, uint32_t offset, void *dst, size_t len)
{
    uint32_t cap = (uint32_t)sizeof(s_records);
    if (offset > cap || len > cap - offset) {
        return -1;
    }
    memcpy(dst, (const uint8_t *)ctx + offset, len);
    return 0;
}

/* 采样 push 与上传快照/提交互斥；发布等待发生在锁外。 */
static SemaphoreHandle_t s_ring_lock;

static void ring_lock(void *ctx)
{
    (void)xSemaphoreTake((SemaphoreHandle_t)ctx, portMAX_DELAY);
}

static void ring_unlock(void *ctx)
{
    (void)xSemaphoreGive((SemaphoreHandle_t)ctx);
}

/* --- 传输适配 --- */

#ifdef CONFIG_BKL_SELFTEST_ON_BOOT
static int publish_via_log(void *ctx, const char *topic, const char *payload,
                           size_t len, bool retain)
{
    (void)ctx;
    (void)retain;
    ESP_LOGI(TAG, "publish %s (%u B): %.*s", topic, (unsigned)len, (int)len, payload);
    return 0;
}
#endif

static int publish_via_mqtt(void *ctx, const char *topic, const char *payload,
                            size_t len, bool retain)
{
    (void)ctx;
    esp_err_t err = bkl_mqtt_publish(topic, payload, len, 1, retain);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "MQTT publish 失败（%s）", esp_err_to_name(err));
        return -1;
    }
    return 0;
}

static bkl_publish_fn_t make_transport(void)
{
#ifdef CONFIG_BKL_SELFTEST_ON_BOOT
    bkl_publish_fn_t t = { .publish = publish_via_log, .ctx = NULL };
#else
    bkl_publish_fn_t t = { .publish = publish_via_mqtt, .ctx = NULL };
#endif
    return t;
}

static esp_err_t build_status_payload(bool online, char *buf, size_t cap, size_t *len_out)
{
    int64_t now_s = bkl_time_now_s();
    if (now_s == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    uint32_t seq = 0;
    if (bkl_seq_next(&seq) != ESP_OK) {
        return ESP_FAIL;
    }

    bkl_status_t st = {
        .device_id = s_cfg.device_id,
        .firmware = BKL_FIRMWARE_VERSION,
        .seq = seq,
        .ts_s = now_s,
        .online = online,
        .gps_fix = s_gps_fix,
        .ble_enabled = bkl_ble_enabled(),
        .battery = NULL,
    };
    int n = bkl_proto_encode_status(buf, cap, &st);
    if (n < 0) {
        return ESP_ERR_INVALID_SIZE;
    }
    *len_out = (size_t)n;
    return ESP_OK;
}

static esp_err_t publish_status(bool online)
{
    size_t len = 0;
    esp_err_t err = build_status_payload(online, s_status_scratch,
                                         sizeof(s_status_scratch), &len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "status 生成失败（%s）", esp_err_to_name(err));
        return err;
    }

    err = bkl_mqtt_publish(s_topic_status, s_status_scratch, len, 1, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "status 发布失败（%s）", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "status 已发布（online=%d, %u B）", online ? 1 : 0, (unsigned)len);
    }
    return err;
}

/* 上次成功发布 status{online:true} 的时间；断线或发布失败后归零。 */
static int64_t s_last_status_s;

#define BKL_MQTT_RETRY_MIN_MS 5000
#define BKL_MQTT_RETRY_MAX_MS 30000

static void connect_task(void *arg)
{
    (void)arg;
    uint32_t retry_ms = BKL_MQTT_RETRY_MIN_MS;
    int64_t last_probe_s = 0;

    for (;;) {
        if (!bkl_mqtt_connected()) {
            s_last_status_s = 0;
            last_probe_s = 0;
            bool attempt_ok = false;
            if (!bkl_at_ready() &&
                bkl_at_init(CONFIG_BKL_MODEM_UART_NUM, CONFIG_BKL_MODEM_TX_GPIO,
                            CONFIG_BKL_MODEM_RX_GPIO, CONFIG_BKL_MODEM_BAUD) != ESP_OK) {
                ESP_LOGW(TAG, "模组仍无应答，%lu ms 后重试", (unsigned long)retry_ms);
            } else if (bkl_time_now_s() == 0 && bkl_time_sync(90000) != ESP_OK) {
                ESP_LOGW(TAG, "时间无效，暂不连接 MQTT");
            } else {
                /* 遗嘱在多次建连失败间复用，避免离线时每轮重试都写 NVS 并消耗 seq；
                 * 每次真正建连成功后清掉缓存，下次掉线重连再分配新 seq 与时间戳。 */
                esp_err_t werr = ESP_OK;
                if (!s_will_valid) {
                    werr = build_status_payload(false, s_will_scratch,
                                                sizeof(s_will_scratch), &s_will_len);
                    if (werr == ESP_OK) {
                        s_will_valid = true;
                    }
                }
                if (werr != ESP_OK) {
                    ESP_LOGW(TAG, "无法生成遗嘱载荷（%s），稍后重试",
                             esp_err_to_name(werr));
                } else {
                    const bkl_mqtt_config_t cfg = {
                        .broker_host = s_cfg.mqtt_host,
                        .broker_port = s_cfg.mqtt_port,
                        .client_id = s_cfg.device_id,
                        .username = s_cfg.mqtt_user,
                        .password = s_cfg.mqtt_pass,
                        .use_tls = true,
                        .will_topic = s_topic_status,
                        .will_payload = s_will_scratch,
                        .will_payload_len = s_will_len,
                    };
                    esp_err_t err = bkl_mqtt_connect(&cfg);
                    if (err == ESP_OK) {
                        s_will_valid = false;
                        attempt_ok = true;
                        retry_ms = BKL_MQTT_RETRY_MIN_MS;
                        last_probe_s = bkl_time_now_s();
                        if (publish_status(true) == ESP_OK) {
                            s_last_status_s = bkl_time_now_s();
                        }
                    } else {
                        ESP_LOGW(TAG, "MQTT 连接失败（%s），%lu ms 后重试",
                                 esp_err_to_name(err), (unsigned long)retry_ms);
                    }
                }
            }
            if (!attempt_ok) {
                vTaskDelay(pdMS_TO_TICKS(retry_ms));
                retry_ms = retry_ms < BKL_MQTT_RETRY_MAX_MS / 2
                               ? retry_ms * 2
                               : BKL_MQTT_RETRY_MAX_MS;
                continue;
            }
        } else {
            retry_ms = BKL_MQTT_RETRY_MIN_MS;
            int64_t now_s = bkl_time_now_s();
            /* 每 30 s 巡检一次 AT+QMTCONN?，防止 URC 丢失造成长期假在线。 */
            if (now_s > 0 && (last_probe_s == 0 || now_s - last_probe_s >= 30)) {
                last_probe_s = now_s;
                if (!bkl_mqtt_check_alive()) {
                    continue;
                }
            }
            /* protocol.md §6：status retained，上线即发，之后每 5 分钟刷新。 */
            if (now_s > 0 &&
                (s_last_status_s == 0 || now_s - s_last_status_s >= 300)) {
                if (publish_status(true) == ESP_OK) {
                    s_last_status_s = now_s;
                }
            }
        }
        /* 已连接时用 10 s 粒度，保证 30 s 巡检与 5 分钟刷新不会拖过久。 */
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}

static void sample_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS((uint32_t)CONFIG_BKL_SAMPLE_INTERVAL_S * 1000));

        if (!bkl_at_ready()) {
            s_gps_fix = false;
            continue;
        }

        bkl_gnss_fix_t fix;
        esp_err_t err = bkl_gnss_read(&fix);
        s_gps_fix = err == ESP_OK && fix.valid;
        if (!s_gps_fix) {
            continue;
        }

        bkl_point_t p = fix.sample;
        if (p.ts_s == 0) {
            p.ts_s = bkl_time_now_s();
        }
        if (p.ts_s == 0) {
            continue;
        }

        uint32_t seq = 0;
        if (bkl_seq_next(&seq) != ESP_OK) {
            ESP_LOGE(TAG, "采样取 seq 失败，丢弃本点");
            continue;
        }
        p.seq = seq;
        if (bkl_ringbuf_push(&s_ring, &p) != 0) {
            ESP_LOGW(TAG, "ringbuf 写入失败，丢弃 seq=%u", (unsigned)seq);
        }
    }
}

static void upload_task(void *arg)
{
    (void)arg;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        if (!bkl_mqtt_connected()) {
            continue;
        }
        int64_t now_s = bkl_time_now_s();
        if (now_s == 0) {
            continue;
        }

        uint32_t sent = 0;
        bkl_upload_result_t r =
            bkl_uploader_step(&s_uploader, now_s, s_scratch, sizeof(s_scratch), &sent);
        if (r == BKL_UPLOAD_SENT) {
            ESP_LOGI(TAG, "telemetry 已发送 %u 条", (unsigned)sent);
        } else if (r == BKL_UPLOAD_ERROR) {
            ESP_LOGW(TAG, "telemetry 发送失败，进入退避");
        }
    }
}

#ifdef CONFIG_BKL_SELFTEST_ON_BOOT
static void run_selftest(void)
{
    int64_t base_ts = 1793000000; /* 固定时间戳，便于对照日志 */
    for (uint32_t i = 0; i < 3; i++) {
        bkl_point_t p = {
            .seq = 1000 + i,
            .ts_s = base_ts + (int64_t)i * 10,
            .lat = 312304000,   /* 31.2304 */
            .lon = 1214737000,  /* 121.4737 */
            .alt_cm = 1240,
            .speed_mm_s = 6200,
            .course_cdeg = 18750,
            .hdop_x10 = 9,
            .acc_dm = 40,
            .fix = BKL_FIX_3D,
        };
        if (bkl_ringbuf_push(&s_ring, &p) != 0) {
            ESP_LOGE(TAG, "自检：写缓冲失败");
            return;
        }
    }

    uint32_t sent = 0;
    bkl_upload_result_t r =
        bkl_uploader_step(&s_uploader, base_ts + 30, s_scratch, sizeof(s_scratch), &sent);
    ESP_LOGI(TAG, "自检结果：%d，发送 %u 条，缓冲剩余 %u 条",
             (int)r, (unsigned)sent, (unsigned)bkl_ringbuf_count(&s_ring));
    if (r != BKL_UPLOAD_SENT || sent != 3 || bkl_ringbuf_count(&s_ring) != 0) {
        ESP_LOGE(TAG, "自检失败：期望发送 3 条并清空缓冲");
    }
}
#endif

#ifdef CONFIG_BKL_NFC_PROVISION_SERIAL
/* 产线串口写卡任务：仅在显式开启 Kconfig 开关时编译，全程不回显、不打印声明码。 */
static void nfc_provision_task(void *arg)
{
    (void)arg;
    esp_err_t uerr = uart_driver_install(UART_NUM_0, 512, 0, 0, NULL, 0);
    if (uerr != ESP_OK && uerr != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "NFC 产线串口安装失败（%s）", esp_err_to_name(uerr));
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGW(TAG, "NFC 产线串口模式已启用（仅限工站写卡，勿用于正式固件）");

    char line[192];
    size_t pos = 0;
    for (;;) {
        uint8_t ch = 0;
        int n = uart_read_bytes(UART_NUM_0, &ch, 1, pdMS_TO_TICKS(500));
        if (n <= 0) {
            continue;
        }
        if (ch == '\r') {
            continue;
        }
        if (ch != '\n') {
            if (pos + 1 < sizeof(line)) {
                line[pos++] = (char)ch;
            }
            continue;
        }
        line[pos] = '\0';
        pos = 0;

        if (strncmp(line, "BKL_NFC_WRITE ", 14) == 0) {
            char host[64] = {0};
            char dev_id[40] = {0};
            char claim[32] = {0};
            if (sscanf(line + 14, "%63s %39s %31s", host, dev_id, claim) == 3) {
                esp_err_t werr = bkl_st25dv_write_bind_uri(host, dev_id, claim);
                if (werr == ESP_OK) {
                    printf("BKL_NFC_OK\n");
                } else {
                    printf("BKL_NFC_ERR %s\n", esp_err_to_name(werr));
                }
            } else {
                printf("BKL_NFC_ERR ESP_ERR_INVALID_ARG\n");
            }
            memset(claim, 0, sizeof(claim));
        } else if (strcmp(line, "BKL_NFC_READ") == 0) {
            char uri[BKL_NDEF_URI_MAX + 1];
            char redacted[BKL_NDEF_URI_MAX + 1];
            esp_err_t rerr = bkl_st25dv_read_uri(uri, sizeof(uri));
            if (rerr == ESP_OK &&
                bkl_st25dv_redact_uri(uri, redacted, sizeof(redacted)) == 0) {
                printf("BKL_NFC_URI %s\n", redacted);
            } else {
                printf("BKL_NFC_ERR %s\n", esp_err_to_name(rerr));
            }
            memset(uri, 0, sizeof(uri));
        } else if (strcmp(line, "BKL_NFC_STATUS") == 0) {
            printf("BKL_NFC_STATUS ready=%d rf=%d gpo=%lu\n",
                   s_nfc_ready ? 1 : 0,
                   bkl_st25dv_rf_field() ? 1 : 0,
                   (unsigned long)bkl_st25dv_gpo_events());
        }
        fflush(stdout);
        memset(line, 0, sizeof(line));
    }
}
#endif

static bool on_ble_local_cmd(const bkl_ble_cmd_t *cmd, const char **err_out)
{
    if (!cmd) {
        *err_out = "bad_params";
        return false;
    }
    /* 安全红线（pairing.md §1/§7）：BLE 不鉴权车主，只允许本地 find 响铃找车，
     * 绝不接受 bind/unbind 或任何高危/控制类动作。 */
    if (cmd->op == BKL_BLE_CMD_FIND) {
        esp_err_t audio_err = bkl_audio_find_me();
        esp_err_t light_err = bkl_light_find_me();
        if (audio_err == ESP_OK || light_err == ESP_OK) {
            ESP_LOGI(TAG, "BLE 找车已触发（id=%s, dur_s=%ld, audio=%s, light=%s）",
                     cmd->id, (long)cmd->dur_s,
                     esp_err_to_name(audio_err), esp_err_to_name(light_err));
            return true;
        }
        ESP_LOGW(TAG, "BLE 找车触发失败（audio=%s, light=%s）",
                 esp_err_to_name(audio_err), esp_err_to_name(light_err));
        *err_out = (audio_err == ESP_ERR_TIMEOUT || light_err == ESP_ERR_TIMEOUT)
                       ? "busy"
                       : "internal";
        return false;
    }
    *err_out = "not_supported";
    return false;
}

static void push_ble_status_snapshot(void)
{
    if (!bkl_ble_enabled() && !bkl_ble_connected()) {
        return;
    }
    const bkl_ble_info_t info = {
        .device_id = s_cfg.device_id,
        .model = CONFIG_BKL_DEVICE_MODEL,
        .firmware = BKL_FIRMWARE_VERSION,
        .state = "CLAIMED",
        .gps_fix = s_gps_fix,
        .online = bkl_mqtt_connected(),
        .ts_s = bkl_time_now_s(),
        .has_battery = false,
    };
    char buf[320];
    int n = bkl_ble_encode_info(buf, sizeof(buf), &info);
    if (n > 0) {
        (void)bkl_ble_publish_status(buf, (size_t)n);
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "BKL 固件 %s 启动（型号 %s）", BKL_FIRMWARE_VERSION, CONFIG_BKL_DEVICE_MODEL);

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    bkl_dev_config_t dev_cfg;
    esp_err_t cfg_err = bkl_dev_config_load(&dev_cfg);
    if (cfg_err != ESP_OK) {
        /* 重刷 MicroPython 等操作会清空 NVS；持续提示，避免晚开串口监视器看到一片空白。 */
        for (;;) {
            ESP_LOGE(TAG,
                     "NVS 设备配置缺失或不完整（%s），请先运行 scripts/provision-device.py "
                     "并烧录到 0x9000",
                     esp_err_to_name(cfg_err));
            vTaskDelay(pdMS_TO_TICKS(10000));
        }
    }
    s_cfg = dev_cfg;

    esp_err_t seq_err = bkl_seq_init();
    if (seq_err != ESP_OK) {
        ESP_LOGE(TAG, "seq 持久化未就绪（%s），停止启动", esp_err_to_name(seq_err));
        return;
    }

    s_ring_lock = xSemaphoreCreateMutex();
    if (s_ring_lock == NULL) {
        ESP_LOGE(TAG, "ringbuf 互斥锁创建失败");
        return;
    }

    bkl_ringbuf_io_t io = {
        .write = ram_write,
        .read = ram_read,
        .ctx = s_records,
        .capacity = (uint32_t)sizeof(s_records),
        .lock = ring_lock,
        .unlock = ring_unlock,
        .lock_ctx = s_ring_lock,
    };
    if (bkl_ringbuf_init(&s_ring, &io, sizeof(bkl_point_t)) != 0) {
        ESP_LOGE(TAG, "ringbuf 初始化失败");
        return;
    }
    ESP_LOGW(TAG, "ringbuf 使用 RAM 后端（%d 条），休眠即丢失；M1b 换 LittleFS",
             BKL_RING_RECORDS);

    /*
     * uploader 只保存指针，因此主题必须放在静态缓冲里，
     * 不能传给栈上的临时数组。
     */
    snprintf(s_topic_telemetry, sizeof(s_topic_telemetry),
             "v1/device/%s/telemetry", dev_cfg.device_id);
    snprintf(s_topic_status, sizeof(s_topic_status),
             "v1/device/%s/status", dev_cfg.device_id);

    if (bkl_uploader_init(&s_uploader, dev_cfg.device_id, BKL_FIRMWARE_VERSION,
                          s_topic_telemetry, make_transport(),
                          &s_ring, 10) != 0) {
        ESP_LOGE(TAG, "uploader 初始化失败");
        return;
    }
    ESP_LOGI(TAG, "上报主题 %s", s_topic_telemetry);

#ifdef CONFIG_BKL_SELFTEST_ON_BOOT
    run_selftest();
#endif

    /* 硬件外设：M1 前全部返回 NOT_SUPPORTED，这里只记录状态，不阻塞启动。 */
    if (bkl_power_init() != ESP_OK) {
        ESP_LOGW(TAG, "电源管理未就绪");
    }
    if (bkl_at_init(CONFIG_BKL_MODEM_UART_NUM, CONFIG_BKL_MODEM_TX_GPIO,
                    CONFIG_BKL_MODEM_RX_GPIO, CONFIG_BKL_MODEM_BAUD) != ESP_OK) {
        ESP_LOGW(TAG, "AT 引擎未就绪（无法连接模组，uart=%d tx=%d rx=%d baud=%d）",
                 CONFIG_BKL_MODEM_UART_NUM, CONFIG_BKL_MODEM_TX_GPIO,
                 CONFIG_BKL_MODEM_RX_GPIO, CONFIG_BKL_MODEM_BAUD);
    } else if (bkl_gnss_init() != ESP_OK) {
        ESP_LOGW(TAG, "GNSS 未就绪");
    }
    bkl_ble_identity_t ble_id = {
        .device_id = dev_cfg.device_id,
        .model = CONFIG_BKL_DEVICE_MODEL,
        .firmware = BKL_FIRMWARE_VERSION,
    };
    if (bkl_ble_init(&ble_id) != ESP_OK) {
        ESP_LOGW(TAG, "BLE 未就绪");
    } else {
        bkl_ble_set_cmd_handler(on_ble_local_cmd);
        (void)bkl_ble_set_enabled(true);
    }
    const i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = CONFIG_BKL_I2C_SDA_GPIO,
        .scl_io_num = CONFIG_BKL_I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t i2c_err = i2c_new_master_bus(&i2c_cfg, &s_i2c_bus);
    if (i2c_err != ESP_OK) {
        ESP_LOGW(TAG, "共享 I²C0 总线初始化失败（SDA=%d SCL=%d, %s）",
                 CONFIG_BKL_I2C_SDA_GPIO, CONFIG_BKL_I2C_SCL_GPIO,
                 esp_err_to_name(i2c_err));
    } else if (bkl_st25dv_init(s_i2c_bus, CONFIG_BKL_NFC_GPO_GPIO) != ESP_OK) {
        ESP_LOGW(TAG, "NFC 标签未就绪（ST25DV16K，I²C0 SDA=%d SCL=%d GPO=%d）",
                 CONFIG_BKL_I2C_SDA_GPIO, CONFIG_BKL_I2C_SCL_GPIO,
                 CONFIG_BKL_NFC_GPO_GPIO);
    } else {
        s_nfc_ready = true;
        char uri[BKL_NDEF_URI_MAX + 1];
        char redacted[BKL_NDEF_URI_MAX + 1];
        esp_err_t rerr = bkl_st25dv_read_uri(uri, sizeof(uri));
        if (rerr == ESP_OK &&
            bkl_st25dv_redact_uri(uri, redacted, sizeof(redacted)) == 0) {
            ESP_LOGI(TAG, "NFC 标签绑定 URI 已就绪：%s", redacted);
        } else if (rerr == ESP_ERR_NOT_FOUND) {
            ESP_LOGW(TAG, "NFC 标签在线但尚未写入绑定 URI");
        } else {
            ESP_LOGW(TAG, "NFC 标签读取异常（%s）", esp_err_to_name(rerr));
        }
        memset(uri, 0, sizeof(uri));
    }
#ifdef CONFIG_BKL_NFC_PROVISION_SERIAL
    if (xTaskCreate(nfc_provision_task, "bkl_nfc_prov", 4096, NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "无法创建 NFC 产线串口任务");
    }
#endif
    if (bkl_audio_init() != ESP_OK) {
        ESP_LOGW(TAG, "提示音未就绪（I²S LRCLK=%d BCLK=%d DIN=%d）", CONFIG_BKL_AUDIO_LRCLK,
                 CONFIG_BKL_AUDIO_BCLK, CONFIG_BKL_AUDIO_DIN);
    }
    if (bkl_light_init() != ESP_OK) {
        ESP_LOGW(TAG, "发光板未就绪（LIGHT_PWM GPIO%d）", CONFIG_BKL_LIGHT_PWM_GPIO);
    }

#ifdef CONFIG_BKL_AUDIO_SELFTEST_ON_BOOT
    /* 产线自检：能听到 2 kHz 三声就说明 I²S 通道与喇叭接线是对的。 */
    esp_err_t audio_err = bkl_audio_find_me();
    if (audio_err == ESP_OK) {
        ESP_LOGI(TAG, "提示音自检：已排队播放找车音");
    } else {
        ESP_LOGE(TAG, "提示音自检：未播出（%s）", esp_err_to_name(audio_err));
    }
#endif

    /* 时间门放在外设初始化之后：网络时间不可用时不要拖慢 BLE/NFC/提示音。
     * MQTT 连接路径会用更长的预算重试（见 modem_mqtt）。 */
    if (bkl_at_ready()) {
        esp_err_t time_err = bkl_time_sync(10000);
        if (time_err == ESP_OK) {
            ESP_LOGI(TAG, "time valid %ld", (long)bkl_time_now_s());
        } else {
            ESP_LOGW(TAG, "time invalid（%s），TLS/MQTT 不应启动", esp_err_to_name(time_err));
        }
    } else {
        ESP_LOGW(TAG, "AT 未就绪，跳过时间同步");
    }

    ESP_LOGI(TAG, "任务已启动：MQTT 连接 / GNSS 采样 / 批量上报");

    if (xTaskCreate(connect_task, "bkl_mqtt", 6144, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "无法创建 MQTT 连接任务");
    }
    if (xTaskCreate(sample_task, "bkl_sample", 5120, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "无法创建 GNSS 采样任务");
    }
    if (xTaskCreate(upload_task, "bkl_upload", 5120, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "无法创建批量上报任务");
    }

    uint32_t last_gpo = bkl_st25dv_gpo_events();
    uint32_t ticks = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        ticks++;
        if (s_nfc_ready) {
            uint32_t cur_gpo = bkl_st25dv_gpo_events();
            if (cur_gpo != last_gpo) {
                last_gpo = cur_gpo;
                ESP_LOGI(TAG, "NFC RF 场事件（GPO 累计=%lu，rf_field=%d）",
                         (unsigned long)cur_gpo, bkl_st25dv_rf_field() ? 1 : 0);
            }
        }
        if (ticks % 10 == 0) {
            push_ble_status_snapshot();
        }
        if (ticks >= 120) {
            ticks = 0;
            uint32_t count = 0;
            uint32_t dropped = 0;
            bkl_ringbuf_stats(&s_ring, &count, &dropped);
            ESP_LOGI(TAG, "心跳：at=%d mqtt=%d gnss=%d nfc=%d ble=%d/%d 缓冲 %u 条，丢弃累计 %u",
                     bkl_at_ready() ? 1 : 0, bkl_mqtt_connected() ? 1 : 0,
                     s_gps_fix ? 1 : 0, s_nfc_ready ? 1 : 0,
                     bkl_ble_enabled() ? 1 : 0, bkl_ble_connected() ? 1 : 0,
                     (unsigned)count, (unsigned)dropped);
        }
    }
}
