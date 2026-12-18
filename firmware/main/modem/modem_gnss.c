#include "modem_gnss.h"

#include <string.h>

#include "esp_log.h"

#include "at_parser.h"
#include "gnss_parse.h"
#include "modem_at.h"

static const char *TAG = "bkl.gnss";
static volatile bool s_gnss_on;
static bool s_urc_registered;

static int gnss_urc_handler(const char *line, void *ctx)
{
    (void)ctx;
    if (bkl_at_is_rdy(line)) {
        s_gnss_on = false;
    }
    return 0;
}

static void ensure_urc_registered(void)
{
    if (!s_urc_registered) {
        if (bkl_at_register_urc(gnss_urc_handler, NULL) == ESP_OK) {
            s_urc_registered = true;
        }
    }
}

esp_err_t bkl_gnss_init(void)
{
    if (!bkl_at_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    ensure_urc_registered();

    char line[BKL_AT_LINE_MAX] = {0};
    esp_err_t err = bkl_at_cmd_once("AT+QGPS=1", "OK", line, sizeof(line), 5000);
    if (err == ESP_ERR_INVALID_RESPONSE && strstr(line, "504") != NULL) {
        /* 504：GPS 已经打开，视为成功。 */
        s_gnss_on = true;
        ESP_LOGI(TAG, "GNSS 已处于开启状态");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "AT+QGPS=1 失败（%s）: %s", esp_err_to_name(err), line);
        return err;
    }
    s_gnss_on = true;
    ESP_LOGI(TAG, "GNSS 已打开");
    return ESP_OK;
}

esp_err_t bkl_gnss_power(bool on)
{
    if (!bkl_at_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    ensure_urc_registered();

    char line[BKL_AT_LINE_MAX] = {0};
    esp_err_t err = bkl_at_cmd_once(on ? "AT+QGPS=1" : "AT+QGPS=0", "OK",
                                    line, sizeof(line), 5000);
    if (err == ESP_ERR_INVALID_RESPONSE) {
        if (on && strstr(line, "504") != NULL) {
            s_gnss_on = true;
            return ESP_OK;
        }
        if (!on && strstr(line, "505") != NULL) {
            s_gnss_on = false;
            return ESP_OK;
        }
    }
    if (err == ESP_OK) {
        s_gnss_on = on;
    }
    return err;
}

esp_err_t bkl_gnss_read(bkl_gnss_fix_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    out->valid = false;
    out->satellites = 0;
    out->sample.fix = BKL_FIX_NONE;

    if (!bkl_at_ready()) {
        return ESP_ERR_INVALID_STATE;
    }
    ensure_urc_registered();

    /* 启动时模组可能还没就绪；链路恢复后在这里补开 GNSS。
     * 有些固件在 GPS 已开启时对 AT+QGPS=1 回 ERROR，所以失败也继续查询。 */
    if (!s_gnss_on) {
        (void)bkl_gnss_init();
    }

    char line[BKL_AT_LINE_MAX];
    line[0] = '\0';
    esp_err_t err = bkl_at_cmd_once("AT+QGPSLOC?", "+QGPSLOC:", line, sizeof(line), 5000);

    /* 室内未定位是正常状态，不是故障。 */
    if (err == ESP_ERR_INVALID_RESPONSE && strstr(line, "516") != NULL) {
        s_gnss_on = true; /* 能报 516 说明 GNSS 已开 */
        return ESP_ERR_NOT_FOUND;
    }
    if (err == ESP_ERR_NOT_FOUND) {
        return ESP_ERR_NOT_FOUND;
    }
    if (err != ESP_OK) {
        /* 仅在 505（会话未激活）、其他业务错误或 AT 链路断开时复位开启标志，
         * 避免被 MQTT 建链持锁超时误判为 GNSS 关闭。 */
        if (err == ESP_ERR_INVALID_RESPONSE || !bkl_at_ready()) {
            s_gnss_on = false;
        }
        return err;
    }
    s_gnss_on = true;

    bkl_point_t point = {0};
    uint8_t satellites = 0;
    err = bkl_gnss_parse_qgpsloc(line, &point, &satellites);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "QGPSLOC 解析失败（%s）: %s", esp_err_to_name(err), line);
        return err;
    }

    out->sample = point;
    out->satellites = satellites;
    /* 解析阶段还没有分配 seq，这里只校验坐标与 fix。 */
    out->valid = bkl_point_coords_valid(&point);
    return out->valid ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}
