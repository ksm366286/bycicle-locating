#include "st25dv.h"

#include <string.h>

#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "bkl.nfc";

/*
 * ST25DV16K / ST25DV16KC 双接口动态 NFC 标签驱动（docs/hardware.md §5.1）。
 *
 * 寄存器映射（ST DS10925 / DS13519）：
 *   0x53（E2=0）：用户 EEPROM 0x0000..mem-1，以及动态寄存器 0x2000..0x2007
 *     - 0x2000 GPO_CTRL_DYN
 *     - 0x2002 EH_CTRL_DYN（bit2 = FIELD_ON）
 *     - 0x2004 I2C_SSO_DYN（bit0 = I2C_SSO，安全会话打开标志）
 *     - 0x2005 IT_STS_DYN（读清中断状态）
 *   0x57（E2=1）：系统静态配置寄存器 0x0000..0x001F，以及密码口 0x0900
 *     - 0x0000 GPO（ST25DVxxK：bit7=GPO_EN, bit3=FIELD_CHANGE_EN -> 0x88；
 *                  ST25DVxxKC：GPO1 bit0=GPO_EN, bit4=FIELD_CHANGE_EN -> 0x11）
 *     - 0x0014..0x0015 MEM_SIZE（小端 16 位：LSB 在 0x0014，MSB 在 0x0015；16K 为 FF 01）
 *     - 0x0016 BLK_SIZE（每块字节数减一，16K 为 03 -> 4 B）
 *     - 0x0017 IC_REF（ST25DVxxK 为 0x24..0x26；ST25DVxxKC 为 0x50..0x53）
 *     - 0x0018..0x001F UID（8 字节，uid[7]=0xE0, uid[6]=0x02）
 *     - 0x0900 I2C_PASSWD（写 8B 密码 + 0x09 + 8B 密码打开安全会话）
 */

#define ST25DV_ADDR_DATA         0x53
#define ST25DV_ADDR_SYST         0x57
#define ST25DV_I2C_SPEED_HZ      100000
#define ST25DV_I2C_TIMEOUT_MS    100
#define ST25DV_WRITE_POLL_MS     50
#define ST25DV_PAGE_SIZE         256
#define ST25DV_MAX_WRITE_CHUNK   32
#define ST25DV_URI_READ_WINDOW   (4 + BKL_NDEF_URI_MAX + 32)

#define ST25DV_REG_GPO           0x0000
#define ST25DV_REG_MEM_SIZE      0x0014
#define ST25DV_REG_BLK_SIZE      0x0016
#define ST25DV_REG_IC_REF        0x0017
#define ST25DV_REG_UID           0x0018
#define ST25DV_REG_I2C_PASSWD    0x0900

#define ST25DV_REG_GPO_CTRL_DYN  0x2000
#define ST25DV_REG_EH_CTRL_DYN   0x2002
#define ST25DV_REG_I2C_SSO_DYN   0x2004
#define ST25DV_REG_IT_STS_DYN    0x2005

#define ST25DV_EH_FIELD_ON       0x04
#define ST25DV_I2C_SSO_OPEN      0x01
#define ST25DV_GPO_K_FIELD       0x88 /* ST25DVxxK: GPO_EN(7) | FIELD_CHANGE_EN(3) */
#define ST25DV_GPO_KC_FIELD      0x11 /* ST25DVxxKC: GPO_EN(0) | FIELD_CHANGE_EN(4) */
#define ST25DV_GPO_DYN_K_EN      0x80
#define ST25DV_GPO_DYN_KC_EN     0x01

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_data;
static i2c_master_dev_handle_t s_syst;
static SemaphoreHandle_t s_lock;
static uint32_t s_mem_bytes = BKL_ST25DV_MEM_BYTES;
static uint8_t s_ic_ref;
static int s_gpo_gpio = -1;
static volatile uint32_t s_gpo_events;

static bool is_kc_variant(uint8_t ic_ref)
{
    return (ic_ref & 0xF0) == 0x50;
}

static void IRAM_ATTR st25dv_gpo_isr(void *arg)
{
    (void)arg;
    s_gpo_events++;
}

static esp_err_t st25dv_read_reg(i2c_master_dev_handle_t dev, uint16_t reg,
                                 void *buf, size_t len)
{
    if (!dev || !buf || len == 0 || len > UINT16_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    const uint8_t addr[2] = {(uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF)};
    return i2c_master_transmit_receive(dev, addr, sizeof(addr), buf, len,
                                       ST25DV_I2C_TIMEOUT_MS);
}

static esp_err_t st25dv_write_reg(i2c_master_dev_handle_t dev, uint16_t reg,
                                  const void *data, size_t len)
{
    if (!dev || !data || len == 0 || len > ST25DV_MAX_WRITE_CHUNK) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t buf[2 + ST25DV_MAX_WRITE_CHUNK];
    buf[0] = (uint8_t)(reg >> 8);
    buf[1] = (uint8_t)(reg & 0xFF);
    memcpy(&buf[2], data, len);
    return i2c_master_transmit(dev, buf, len + 2, ST25DV_I2C_TIMEOUT_MS);
}

/* ST25DV 写 EEPROM 周期约 5 ms，期间对从地址返回 NACK；轮询 ACK 至写完成。 */
static esp_err_t st25dv_wait_ready(uint16_t addr)
{
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(ST25DV_WRITE_POLL_MS);
    for (;;) {
        if (i2c_master_probe(s_bus, addr, 10) == ESP_OK) {
            return ESP_OK;
        }
        if ((int32_t)(xTaskGetTickCount() - deadline) >= 0) {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(2));
    }
}

static bool rf_field_locked(void)
{
    if (!s_data) {
        return true;
    }
    uint8_t eh = 0;
    if (st25dv_read_reg(s_data, ST25DV_REG_EH_CTRL_DYN, &eh, 1) != ESP_OK) {
        /* 读失败时保守判为有场，阻止写入损坏数据。 */
        return true;
    }
    return (eh & ST25DV_EH_FIELD_ON) != 0;
}

static esp_err_t write_user_eeprom_locked(uint16_t offset, const uint8_t *data,
                                          size_t len)
{
    if (!s_data) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!data || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((uint32_t)offset >= s_mem_bytes || len > s_mem_bytes - offset) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (rf_field_locked()) {
        ESP_LOGW(TAG, "检测到 RF 场，拒绝 I²C 写入（offset=0x%04X, len=%u）",
                 (unsigned)offset, (unsigned)len);
        return ESP_ERR_INVALID_STATE;
    }

    size_t done = 0;
    while (done < len) {
        uint16_t cur = (uint16_t)(offset + done);
        size_t page_rem = ST25DV_PAGE_SIZE - (cur % ST25DV_PAGE_SIZE);
        size_t chunk = len - done;
        if (chunk > ST25DV_MAX_WRITE_CHUNK) {
            chunk = ST25DV_MAX_WRITE_CHUNK;
        }
        if (chunk > page_rem) {
            chunk = page_rem;
        }

        if (rf_field_locked()) {
            ESP_LOGW(TAG, "写入中途检测到 RF 场，中止写入");
            return ESP_ERR_INVALID_STATE;
        }

        esp_err_t err = st25dv_write_reg(s_data, cur, data + done, chunk);
        if (err != ESP_OK) {
            return err;
        }
        err = st25dv_wait_ready(ST25DV_ADDR_DATA);
        if (err != ESP_OK) {
            return err;
        }
        done += chunk;
    }
    return ESP_OK;
}

static esp_err_t st25dv_open_security_session(bool open)
{
    /* 默认 I²C 密码为 8 字节全 0（ADR-0004：不修改出厂密码）；
     * open=true 发送正确校验码 0x09 + 全 0，open=false 发送不匹配密码关闭会话。 */
    uint8_t frame[17];
    memset(frame, 0, sizeof(frame));
    frame[8] = 0x09;
    if (!open) {
        frame[16] = 0xFF;
    }
    esp_err_t err = st25dv_write_reg(s_syst, ST25DV_REG_I2C_PASSWD,
                                     frame, sizeof(frame));
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(2));
    if (!open) {
        return ESP_OK;
    }
    uint8_t sso = 0;
    err = st25dv_read_reg(s_data, ST25DV_REG_I2C_SSO_DYN, &sso, 1);
    if (err != ESP_OK) {
        return err;
    }
    return (sso & ST25DV_I2C_SSO_OPEN) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static void st25dv_release(void)
{
    if (s_gpo_gpio >= 0) {
        gpio_isr_handler_remove((gpio_num_t)s_gpo_gpio);
        s_gpo_gpio = -1;
    }
    if (s_data) {
        i2c_master_bus_rm_device(s_data);
        s_data = NULL;
    }
    if (s_syst) {
        i2c_master_bus_rm_device(s_syst);
        s_syst = NULL;
    }
    s_bus = NULL;
}

static esp_err_t st25dv_add_device(uint16_t address,
                                   i2c_master_dev_handle_t *out)
{
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = address,
        .scl_speed_hz = ST25DV_I2C_SPEED_HZ,
    };
    return i2c_master_bus_add_device(s_bus, &cfg, out);
}

static void st25dv_config_gpo(int gpo_gpio)
{
    if (gpo_gpio < 0) {
        return;
    }
    if (!GPIO_IS_VALID_GPIO(gpo_gpio)) {
        ESP_LOGW(TAG, "GPO GPIO%d 无效，跳过配置", gpo_gpio);
        return;
    }

    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << gpo_gpio,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "GPO GPIO%d 配置失败（%s）", gpo_gpio, esp_err_to_name(err));
        return;
    }

    esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err == ESP_OK || isr_err == ESP_ERR_INVALID_STATE) {
        if (gpio_isr_handler_add((gpio_num_t)gpo_gpio, st25dv_gpo_isr, NULL) == ESP_OK) {
            s_gpo_gpio = gpo_gpio;
        }
    }

    const uint8_t want_gpo = is_kc_variant(s_ic_ref)
                                 ? ST25DV_GPO_KC_FIELD
                                 : ST25DV_GPO_K_FIELD;
    uint8_t cur_gpo = 0;
    err = st25dv_read_reg(s_syst, ST25DV_REG_GPO, &cur_gpo, 1);
    if (err == ESP_OK && cur_gpo != want_gpo) {
        err = st25dv_open_security_session(true);
        if (err == ESP_OK) {
            err = st25dv_write_reg(s_syst, ST25DV_REG_GPO, &want_gpo, 1);
            if (err == ESP_OK) {
                err = st25dv_wait_ready(ST25DV_ADDR_SYST);
            }
            (void)st25dv_open_security_session(false);
        }
    }
    if (err == ESP_OK) {
        const uint8_t dyn_en = is_kc_variant(s_ic_ref)
                                   ? ST25DV_GPO_DYN_KC_EN
                                   : ST25DV_GPO_DYN_K_EN;
        (void)st25dv_write_reg(s_data, ST25DV_REG_GPO_CTRL_DYN, &dyn_en, 1);
        uint8_t it_sts = 0;
        (void)st25dv_read_reg(s_data, ST25DV_REG_IT_STS_DYN, &it_sts, 1);
        ESP_LOGI(TAG, "GPO 已启用（GPIO%d, reg=0x%02X）", gpo_gpio, want_gpo);
    } else {
        ESP_LOGW(TAG, "GPO 寄存器配置失败（%s），RF 场检测仍走 EH_CTRL_DYN",
                 esp_err_to_name(err));
    }
}

esp_err_t bkl_st25dv_init(i2c_master_bus_handle_t bus, int gpo_gpio)
{
    if (!bus) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_data) {
        return ESP_OK;
    }

    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) {
            return ESP_ERR_NO_MEM;
        }
    }

    s_bus = bus;
    esp_err_t err = st25dv_add_device(ST25DV_ADDR_DATA, &s_data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "注册 0x%02X 失败（%s）", ST25DV_ADDR_DATA,
                 esp_err_to_name(err));
        s_bus = NULL;
        return err;
    }

    err = st25dv_add_device(ST25DV_ADDR_SYST, &s_syst);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "注册 0x%02X 失败（%s）", ST25DV_ADDR_SYST,
                 esp_err_to_name(err));
        st25dv_release();
        return err;
    }

    err = i2c_master_probe(s_bus, ST25DV_ADDR_DATA, ST25DV_I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "0x%02X 无应答，检查 SDA/SCL 与 3.3 V 供电", ST25DV_ADDR_DATA);
        st25dv_release();
        return ESP_ERR_NOT_FOUND;
    }

    err = i2c_master_probe(s_bus, ST25DV_ADDR_SYST, ST25DV_I2C_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "0x%02X 无应答", ST25DV_ADDR_SYST);
        st25dv_release();
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t uid[8];
    err = st25dv_read_reg(s_syst, ST25DV_REG_UID, uid, sizeof(uid));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "读 UID 失败（%s）", esp_err_to_name(err));
        st25dv_release();
        return err;
    }

    uint8_t mem_raw[2] = {0, 0};
    uint8_t blk_size = 0;
    s_ic_ref = 0;
    err = st25dv_read_reg(s_syst, ST25DV_REG_MEM_SIZE, mem_raw, sizeof(mem_raw));
    if (err == ESP_OK) {
        err = st25dv_read_reg(s_syst, ST25DV_REG_BLK_SIZE, &blk_size, 1);
    }
    if (err == ESP_OK) {
        err = st25dv_read_reg(s_syst, ST25DV_REG_IC_REF, &s_ic_ref, 1);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "读系统参数失败（%s）", esp_err_to_name(err));
        st25dv_release();
        return err;
    }

    /* MEM_SIZE 为小端 16 位：0x0014=LSB, 0x0015=MSB（ST25DV16K 读出 FF 01 -> 511 -> 512 块）。 */
    const uint32_t blocks = ((uint32_t)mem_raw[1] << 8) | mem_raw[0];
    const uint32_t mem_bytes = (blocks + 1U) * ((uint32_t)blk_size + 1U);
    s_mem_bytes = mem_bytes > 0 ? mem_bytes : BKL_ST25DV_MEM_BYTES;

    uint8_t eh = 0;
    (void)st25dv_read_reg(s_data, ST25DV_REG_EH_CTRL_DYN, &eh, 1);

    ESP_LOGI(TAG,
             "ST25DV 在线：UID=%02X%02X%02X%02X%02X%02X%02X%02X ic_ref=0x%02X "
             "mem=%lu B (raw=%02X %02X blk=%u) eh=0x%02X",
             uid[7], uid[6], uid[5], uid[4], uid[3], uid[2], uid[1], uid[0],
             (unsigned)s_ic_ref, (unsigned long)s_mem_bytes,
             (unsigned)mem_raw[0], (unsigned)mem_raw[1],
             (unsigned)(blk_size + 1U), (unsigned)eh);

    st25dv_config_gpo(gpo_gpio);
    return ESP_OK;
}

bool bkl_st25dv_rf_field(void)
{
    if (!s_lock || !s_data) {
        return true;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(ST25DV_I2C_TIMEOUT_MS)) != pdTRUE) {
        return true;
    }
    bool present = rf_field_locked();
    xSemaphoreGive(s_lock);
    return present;
}

uint32_t bkl_st25dv_gpo_events(void)
{
    return s_gpo_events;
}

esp_err_t bkl_st25dv_read_raw(uint16_t offset, void *out, size_t len)
{
    if (!s_lock || !s_data) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!out || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((uint32_t)offset >= s_mem_bytes || len > s_mem_bytes - offset) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = st25dv_read_reg(s_data, offset, out, len);
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t bkl_st25dv_write_raw(uint16_t offset, const void *data, size_t len)
{
    if (!s_lock || !s_data) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = write_user_eeprom_locked(offset, (const uint8_t *)data, len);
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t bkl_st25dv_read_uri(char *out, size_t cap)
{
    if (!out || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock || !s_data) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t raw[ST25DV_URI_READ_WINDOW];
    size_t to_read = sizeof(raw);
    if (to_read > s_mem_bytes) {
        to_read = s_mem_bytes;
    }
    if (to_read < 8) {
        return ESP_ERR_INVALID_SIZE;
    }

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = st25dv_read_reg(s_data, 0x0000, raw, to_read);
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        return err;
    }

    size_t cc_len = 0;
    if (raw[0] == 0xE1) {
        cc_len = 4;
    } else if (raw[0] == 0xE2 && to_read > 8) {
        cc_len = 8;
    } else {
        return ESP_ERR_NOT_FOUND;
    }

    if (raw[cc_len] == 0x00 || raw[cc_len] == 0xFE || raw[cc_len] == 0xFF) {
        return ESP_ERR_NOT_FOUND;
    }

    int rc = bkl_st25dv_ndef_decode_uri(&raw[cc_len], to_read - cc_len, out, cap);
    if (rc == 0) {
        return ESP_OK;
    }
    if (rc == -2) {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_ERR_INVALID_RESPONSE;
}

esp_err_t bkl_st25dv_write_bind_uri(const char *host, const char *device_id,
                                    const char *claim_code)
{
    if (!s_lock || !s_data) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t image[4 + BKL_NDEF_URI_MAX + 16];
    if (bkl_st25dv_cc_encode(image, s_mem_bytes) != 0) {
        return ESP_ERR_INVALID_STATE;
    }
    int tlv_len = bkl_st25dv_ndef_encode_uri(&image[4], sizeof(image) - 4,
                                             host, device_id, claim_code);
    if (tlv_len <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t total_len = 4U + (size_t)tlv_len;
    if (total_len > s_mem_bytes) {
        return ESP_ERR_INVALID_SIZE;
    }

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    uint8_t verify[sizeof(image)];
    esp_err_t err = st25dv_read_reg(s_data, 0x0000, verify, total_len);
    if (err == ESP_OK && memcmp(verify, image, total_len) == 0) {
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "NFC 标签内容已一致（%u B），跳过重复写入",
                 (unsigned)total_len);
        return ESP_OK;
    }

    bool need_cc = (err != ESP_OK || memcmp(verify, image, 4) != 0);
    if (need_cc) {
        err = write_user_eeprom_locked(0x0000, image, 4);
    } else {
        err = ESP_OK;
    }
    if (err == ESP_OK) {
        err = write_user_eeprom_locked(0x0004, &image[4], (size_t)tlv_len);
    }
    if (err != ESP_OK) {
        xSemaphoreGive(s_lock);
        ESP_LOGE(TAG, "NFC 标签写入失败（%s）", esp_err_to_name(err));
        return err;
    }

    memset(verify, 0, total_len);
    err = st25dv_read_reg(s_data, 0x0000, verify, total_len);
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NFC 标签写后读回失败（%s）", esp_err_to_name(err));
        return err;
    }
    if (memcmp(verify, image, total_len) != 0) {
        ESP_LOGE(TAG, "NFC 标签写后逐字节校验不一致");
        return ESP_ERR_INVALID_RESPONSE;
    }

    ESP_LOGI(TAG, "NFC 标签绑定 URI 已写入并通过读回校验（%u B）",
             (unsigned)total_len);
    return ESP_OK;
}
