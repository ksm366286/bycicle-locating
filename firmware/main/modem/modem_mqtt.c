#include "modem_mqtt.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "sdkconfig.h"

#include "at_parser.h"
#include "modem_at.h"
#include "modem_time.h"
#include "mqtt_at.h"

static const char *TAG = "bkl.mqtt";

/* 由 CMake EMBED_FILES 生成（文件名 mqtt-ca.pem）。 */
extern const uint8_t mqtt_ca_pem_start[] asm("_binary_mqtt_ca_pem_start");
extern const uint8_t mqtt_ca_pem_end[] asm("_binary_mqtt_ca_pem_end");

static SemaphoreHandle_t s_lock;
static volatile bool s_connected;
static bool s_ca_uploaded;
static bool s_urc_registered;
static uint16_t s_msg_id;

/* 连接状态与掉线代次：建连任务用它避免“掉线先于置位”的竞态。 */
static portMUX_TYPE s_state_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t s_drop_epoch;

/* 运行在 AT 读任务上下文：只改连接标志，重连由 connect_task 负责。 */
static int mqtt_urc_handler(const char *line, void *ctx)
{
    (void)ctx;
    bool was_connected;
    int link = -1;
    int code = -1;

    if (bkl_at_is_rdy(line)) {
        taskENTER_CRITICAL(&s_state_mux);
        was_connected = s_connected;
        s_drop_epoch++;
        s_connected = false;
        taskEXIT_CRITICAL(&s_state_mux);
        if (was_connected) {
            ESP_LOGW(TAG, "模组重启（RDY），会话失效，等待重连");
        }
        return 0;
    }

    if (bkl_mqtt_at_parse_stat(line, &link, &code) != 0 || link != 0) {
        return 0;
    }
    taskENTER_CRITICAL(&s_state_mux);
    was_connected = s_connected;
    s_drop_epoch++;
    s_connected = false;
    taskEXIT_CRITICAL(&s_state_mux);
    if (was_connected) {
        ESP_LOGW(TAG, "MQTT 连接被模组关闭（+QMTSTAT: %d），等待重连", code);
    }
    return 0;
}

static esp_err_t at_ok(const char *cmd, uint32_t timeout_ms)
{
    return bkl_at_cmd(cmd, "OK", NULL, 0, timeout_ms);
}

static void close_stale_link(void)
{
    char line[BKL_AT_LINE_MAX];
    line[0] = '\0';
    /* 链路已关闭时回 ERROR（立即返回）；仍打开时等 +QMTCLOSE: 完成后再继续配置。 */
    (void)bkl_at_cmd_urc("AT+QMTCLOSE=0", "+QMTCLOSE:", line, sizeof(line), 5000);
}

static esp_err_t ensure_pdp(void)
{
    char line[BKL_AT_LINE_MAX];
    line[0] = '\0';
    esp_err_t err = bkl_at_cmd_once("AT+QIACT?", "+QIACT: 1,", line, sizeof(line), 5000);
    if (err == ESP_OK) {
        return ESP_OK;
    }
    if (err != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "查询 PDP 状态失败（%s）: %s", esp_err_to_name(err), line);
        return err;
    }

    /* 未激活时先确认蜂窝数据已附着，避免在无信号时白等 30 s。 */
    line[0] = '\0';
    esp_err_t att_err = bkl_at_cmd_once("AT+CGATT?", "+CGATT:", line, sizeof(line), 3000);
    if (att_err == ESP_OK && strstr(line, ": 0") != NULL) {
        ESP_LOGW(TAG, "蜂窝数据尚未附着（%s），稍后重试", line);
        return ESP_ERR_INVALID_STATE;
    }

    line[0] = '\0';
    err = bkl_at_cmd_once("AT+QIACT=1", "OK", line, sizeof(line), 30000);
    if (err == ESP_ERR_INVALID_RESPONSE && strstr(line, "561") != NULL) {
        return ESP_OK; /* 561：上下文已激活 */
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "PDP 上下文激活失败（%s）: %s", esp_err_to_name(err), line);
        return err;
    }
    return ESP_OK;
}

static esp_err_t ensure_ca(void)
{
    const size_t size = (size_t)(mqtt_ca_pem_end - mqtt_ca_pem_start);
    char cmd[128];
    char line[BKL_AT_LINE_MAX];

    int n = snprintf(cmd, sizeof(cmd), "AT+QFDEL=\"%s\"", CONFIG_BKL_MQTT_CA_PATH);
    if (n > 0 && (size_t)n < sizeof(cmd)) {
        (void)bkl_at_cmd_once(cmd, "OK", NULL, 0, 5000); /* 文件不存在时回 ERROR，忽略 */
    }

    if (bkl_mqtt_at_qfupl(cmd, sizeof(cmd), CONFIG_BKL_MQTT_CA_PATH, size, 60) < 0) {
        return ESP_ERR_INVALID_ARG;
    }

    line[0] = '\0';
    esp_err_t err = bkl_at_upload(cmd, "CONNECT", mqtt_ca_pem_start, size,
                                  "+QFUPL:", line, sizeof(line), 15000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "上传 CA 失败（%s）: %s", esp_err_to_name(err), line);
        return err;
    }

    size_t uploaded = 0;
    uint32_t cksum = 0;
    if (bkl_mqtt_at_parse_qfupl(line, &uploaded, &cksum) != 0 || uploaded != size) {
        ESP_LOGE(TAG, "CA 上传大小校验失败（期望 %u B，回执: %s）", (unsigned)size, line);
        return ESP_ERR_INVALID_RESPONSE;
    }

    n = snprintf(cmd, sizeof(cmd), "AT+QFLST=\"%s\"", CONFIG_BKL_MQTT_CA_PATH);
    if (n > 0 && (size_t)n < sizeof(cmd)) {
        line[0] = '\0';
        esp_err_t qerr = bkl_at_cmd_once(cmd, "+QFLST:", line, sizeof(line), 5000);
        if (qerr == ESP_OK) {
            ESP_LOGI(TAG, "CA 已就绪（%u B, cksum=0x%04lx）: %s",
                     (unsigned)uploaded, (unsigned long)cksum, line);
        } else {
            ESP_LOGW(TAG, "QFLST 未确认 CA（%s）: %s", esp_err_to_name(qerr), line);
        }
    }
    return ESP_OK;
}

esp_err_t bkl_mqtt_connect(const bkl_mqtt_config_t *cfg)
{
    if (cfg == NULL || cfg->broker_host == NULL || cfg->client_id == NULL ||
        cfg->username == NULL || cfg->password == NULL || cfg->broker_port == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    bool want_will = cfg->will_topic != NULL || cfg->will_payload != NULL;
    if (want_will && (cfg->will_topic == NULL || cfg->will_payload == NULL ||
                      cfg->will_payload_len == 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err;
    char cmd[512];
    char line[BKL_AT_LINE_MAX];
    int link = -1;
    int result = -1;

    if (s_connected) {
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    if (!bkl_at_ready()) {
        ESP_LOGE(TAG, "AT 引擎未就绪，不能连接 MQTT");
        err = ESP_ERR_INVALID_STATE;
        goto out;
    }

    /* 模组会在掉线时上报 +QMTSTAT；注册 URC 处理器以清除“假在线”。 */
    if (!s_urc_registered) {
        err = bkl_at_register_urc(mqtt_urc_handler, NULL);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "注册 MQTT URC 处理器失败（%s）", esp_err_to_name(err));
            goto out;
        }
        s_urc_registered = true;
    }

    /* 连接路径也做时间门：冷启动时 boot 阶段可能还没拿到网络时间。 */
    if (bkl_time_now_s() == 0) {
        err = bkl_time_sync(90000);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "时间无效（%s），拒绝启动 TLS", esp_err_to_name(err));
            goto out;
        }
    }

    err = ensure_pdp();
    if (err != ESP_OK) {
        goto out;
    }

    if (cfg->use_tls && !s_ca_uploaded) {
        err = ensure_ca();
        if (err != ESP_OK) {
            goto out;
        }
        s_ca_uploaded = true;
    }

    /* 清理可能残留的旧连接（模组独立供电，ESP32 重启不会复位它的 MQTT 栈）。 */
    close_stale_link();

    err = at_ok("AT+QMTCFG=\"version\",0,4", 5000);
    if (err == ESP_OK) {
        err = at_ok("AT+QMTCFG=\"keepalive\",0,120", 5000);
    }
    if (err == ESP_OK) {
        err = at_ok("AT+QMTCFG=\"session\",0,1", 5000);
    }
    if (err == ESP_OK) {
        err = at_ok("AT+QMTCFG=\"pdpcid\",0,1", 5000);
    }
    if (err != ESP_OK) {
        goto out;
    }

    if (cfg->use_tls) {
        err = at_ok("AT+QMTCFG=\"ssl\",0,1,0", 5000);
        if (err == ESP_OK) {
            err = at_ok("AT+QSSLCFG=\"sslversion\",0,4", 5000);
        }
        if (err == ESP_OK) {
            err = at_ok("AT+QSSLCFG=\"seclevel\",0,1", 5000);
        }
        if (err == ESP_OK &&
            bkl_mqtt_at_cacert(cmd, sizeof(cmd), 0, CONFIG_BKL_MQTT_CA_PATH) < 0) {
            err = ESP_ERR_INVALID_ARG;
        }
        if (err == ESP_OK) {
            err = at_ok(cmd, 5000);
            if (err != ESP_OK) {
                /* 证书路径失效或被清掉时，下次重连重新上传 CA。 */
                s_ca_uploaded = false;
            }
        }
        if (err != ESP_OK) {
            goto out;
        }
    }

    /*
     * 遗嘱必须在 QMTOPEN 之前配置：模组只在 MQTT 会话未建立时接受 will。
     * 使用 willex 经 '>' 写原始 JSON，避免 EC800M 在首个引号处截断。
     * 异常断电/断网由 broker 代发 retained 的 online:false，避免后端一直显示在线。
     */
    if (want_will) {
        if (bkl_mqtt_at_willex(cmd, sizeof(cmd), 0, cfg->will_topic,
                               cfg->will_payload_len) < 0) {
            ESP_LOGE(TAG, "遗嘱参数非法（主题或载荷超长）");
            err = ESP_ERR_INVALID_ARG;
            goto out;
        }
        line[0] = '\0';
        err = bkl_at_upload(cmd, NULL, cfg->will_payload, cfg->will_payload_len,
                            "OK", line, sizeof(line), 5000);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "配置 MQTT 遗嘱失败（%s）: %s", esp_err_to_name(err), line);
            goto out;
        }
        ESP_LOGI(TAG, "MQTT 遗嘱已配置（%s，%u B）", cfg->will_topic,
                 (unsigned)cfg->will_payload_len);
    }

    if (bkl_mqtt_at_open(cmd, sizeof(cmd), 0, cfg->broker_host, cfg->broker_port) < 0) {
        err = ESP_ERR_INVALID_ARG;
        goto out;
    }
    line[0] = '\0';
    err = bkl_at_cmd_urc(cmd, "+QMTOPEN:", line, sizeof(line), 30000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "QMTOPEN 失败（%s）: %s", esp_err_to_name(err), line);
        goto close_link;
    }
    if (bkl_mqtt_at_parse_open(line, &link, &result) != 0 || link != 0 || result != 0) {
        ESP_LOGE(TAG, "QMTOPEN 返回异常: %s", line);
        err = ESP_ERR_INVALID_RESPONSE;
        goto close_link;
    }

    if (bkl_mqtt_at_conn(cmd, sizeof(cmd), 0, cfg->client_id, cfg->username,
                         cfg->password) < 0) {
        err = ESP_ERR_INVALID_ARG;
        goto close_link;
    }
    /* 记录建连前的掉线代次：读任务可能在建连期间上报掉线。 */
    uint32_t drop_epoch;
    taskENTER_CRITICAL(&s_state_mux);
    drop_epoch = s_drop_epoch;
    taskEXIT_CRITICAL(&s_state_mux);

    line[0] = '\0';
    err = bkl_at_cmd_urc(cmd, "+QMTCONN:", line, sizeof(line), 30000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "QMTCONN 失败（%s）: %s", esp_err_to_name(err), line);
        goto close_link;
    }
    int state = -1;
    /* +QMTCONN: <link>,<result>,<ret_code>：
     * result 0 表示收到 ACK，ret_code 是 broker 的 CONNACK（0 接受，1–5 拒绝）。 */
    if (bkl_mqtt_at_parse_conn(line, &link, &result, &state) != 0 ||
        link != 0 || result != 0 || state != 0) {
        ESP_LOGE(TAG, "QMTCONN 被拒绝或异常: %s", line);
        err = ESP_ERR_INVALID_RESPONSE;
        goto close_link;
    }

    /* 建连期间若已收到掉线通知（代次变化），不要把状态置回在线。 */
    bool dropped;
    taskENTER_CRITICAL(&s_state_mux);
    dropped = (s_drop_epoch != drop_epoch);
    if (!dropped) {
        s_connected = true;
    }
    taskEXIT_CRITICAL(&s_state_mux);
    if (dropped) {
        ESP_LOGW(TAG, "建连期间收到掉线通知，放弃本次连接");
        err = ESP_ERR_INVALID_STATE;
        goto close_link;
    }

    s_msg_id = 0;
    ESP_LOGI(TAG, "MQTT connected: %s:%u tls=%d", cfg->broker_host,
             (unsigned)cfg->broker_port, cfg->use_tls ? 1 : 0);
    err = ESP_OK;
    goto out;

close_link:
    close_stale_link();
out:
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t bkl_mqtt_disconnect_graceful(void)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    /*
     * 调用方必须在主动断开前先发布 status{online:false}：
     * broker 的遗嘱只在异常断开时触发（docs/protocol.md §2.2）。
     */
    esp_err_t err = ESP_OK;
    if (s_connected) {
        char line[BKL_AT_LINE_MAX];
        line[0] = '\0';
        err = bkl_at_cmd_urc("AT+QMTDISC=0", "+QMTDISC:", line, sizeof(line), 10000);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "QMTDISC 失败（%s）: %s", esp_err_to_name(err), line);
        }
        close_stale_link();
        taskENTER_CRITICAL(&s_state_mux);
        s_drop_epoch++;
        s_connected = false;
        taskEXIT_CRITICAL(&s_state_mux);
    }

    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t bkl_mqtt_publish(const char *topic, const char *payload, size_t len,
                           uint8_t qos, bool retain)
{
    if (topic == NULL || payload == NULL || len == 0 || len > 4096 || qos > 2) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_connected || s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err;
    if (!s_connected) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }

    s_msg_id++;
    if (s_msg_id == 0) {
        s_msg_id = 1;
    }
    uint16_t msg_id = s_msg_id;

    char cmd[512];
    char line[BKL_AT_LINE_MAX];

    if (bkl_mqtt_at_pubex(cmd, sizeof(cmd), 0, msg_id, qos, retain, topic, len) < 0) {
        err = ESP_ERR_INVALID_ARG;
        goto out;
    }

    line[0] = '\0';
    err = bkl_at_upload(cmd, NULL, payload, len, "+QMTPUB", line, sizeof(line), 30000);
    if (err == ESP_OK) {
        int link = -1;
        int result = -1;
        uint16_t parsed_id = 0;
        if (bkl_mqtt_at_parse_pub(line, &link, &parsed_id, &result) != 0 ||
            link != 0 || parsed_id != msg_id || result != 0) {
            ESP_LOGE(TAG, "QMTPUB 返回异常: %s", line);
            err = ESP_ERR_INVALID_RESPONSE;
        }
    }

out:
    if (err != ESP_OK && err != ESP_ERR_INVALID_ARG) {
        /* 发布超时/异常通常意味着链路已断，清标志让 connect_task 重连。 */
        taskENTER_CRITICAL(&s_state_mux);
        s_drop_epoch++;
        s_connected = false;
        taskEXIT_CRITICAL(&s_state_mux);
    }
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t bkl_mqtt_subscribe_cmd(const char *device_id)
{
    (void)device_id;
    /* 下行 cmd 与 +QMTRECV URC 属 M1b/M3，M1a 只做上行。 */
    return ESP_ERR_NOT_SUPPORTED;
}

bool bkl_mqtt_connected(void)
{
    return s_connected;
}

bool bkl_mqtt_check_alive(void)
{
    if (!s_connected || s_lock == NULL) {
        return false;
    }
    if (!bkl_at_ready()) {
        taskENTER_CRITICAL(&s_state_mux);
        s_drop_epoch++;
        s_connected = false;
        taskEXIT_CRITICAL(&s_state_mux);
        return false;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        /* 正在发布或操作 MQTT，不误判为断链。 */
        return s_connected;
    }
    if (!s_connected) {
        xSemaphoreGive(s_lock);
        return false;
    }

    char line[BKL_AT_LINE_MAX];
    line[0] = '\0';
    esp_err_t err = bkl_at_cmd_once("AT+QMTCONN?", "+QMTCONN:", line, sizeof(line), 3000);
    bool alive = true;
    int link = -1;
    int state = -1;

    if (err == ESP_OK) {
        if (bkl_mqtt_at_parse_conn_query(line, &link, &state) != 0 ||
            link != 0 || state != 3) {
            ESP_LOGW(TAG, "MQTT 状态巡检异常（%s），触发重连", line);
            alive = false;
        }
    } else if (err == ESP_ERR_NOT_FOUND || !bkl_at_ready()) {
        /* 裸 OK 表示模组侧会话已关闭。 */
        ESP_LOGW(TAG, "MQTT 状态巡检发现会话已断开（%s），触发重连",
                 esp_err_to_name(err));
        alive = false;
    }

    if (!alive) {
        taskENTER_CRITICAL(&s_state_mux);
        s_drop_epoch++;
        s_connected = false;
        taskEXIT_CRITICAL(&s_state_mux);
    }
    xSemaphoreGive(s_lock);
    return alive;
}
