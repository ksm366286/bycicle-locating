#include "dev_config.h"

#include <string.h>

#include "nvs.h"

#define BKL_CFG_NAMESPACE "bkl"

static bool is_safe_nvs_str(const char *s)
{
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        if (*p < 0x20 || *p == 0x7f || *p == '"' || *p == '\\') {
            return false;
        }
    }
    return true;
}

static esp_err_t read_string(nvs_handle_t h, const char *key, char *out, size_t cap)
{
    size_t len = cap;
    esp_err_t err = nvs_get_str(h, key, out, &len);
    if (err != ESP_OK) {
        return err;
    }
    /* nvs_get_str 返回的长度含结尾 NUL，len <= 1 表示空串。 */
    if (len <= 1 || len > cap || out[0] == '\0') {
        return ESP_ERR_INVALID_SIZE;
    }
    if (!is_safe_nvs_str(out)) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t bkl_dev_config_load(bkl_dev_config_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    nvs_handle_t h;
    esp_err_t err = nvs_open(BKL_CFG_NAMESPACE, NVS_READONLY, &h);
    if (err != ESP_OK) {
        return err;
    }

    if ((err = read_string(h, "device_id", out->device_id, sizeof(out->device_id))) != ESP_OK) {
        goto done;
    }
    if ((err = read_string(h, "mqtt_host", out->mqtt_host, sizeof(out->mqtt_host))) != ESP_OK) {
        goto done;
    }
    if ((err = nvs_get_u16(h, "mqtt_port", &out->mqtt_port)) != ESP_OK) {
        goto done;
    }
    if ((err = read_string(h, "mqtt_user", out->mqtt_user, sizeof(out->mqtt_user))) != ESP_OK) {
        goto done;
    }
    if ((err = read_string(h, "mqtt_pass", out->mqtt_pass, sizeof(out->mqtt_pass))) != ESP_OK) {
        goto done;
    }
    if (out->mqtt_port == 0) {
        err = ESP_ERR_INVALID_SIZE;
    }

done:
    nvs_close(h);
    return err;
}
