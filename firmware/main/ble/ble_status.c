#include "ble_status.h"

#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "bkl.ble";

/*
 * UUID 契约（docs/pairing.md §5），NimBLE BLE_UUID128_INIT 为小端字节序：
 *   Service:       6f0b0001-1e5a-4f6b-9c3d-1a2b3c4d5e6f
 *   device-info:   6f0b0002-1e5a-4f6b-9c3d-1a2b3c4d5e6f (read)
 *   status-notify: 6f0b0003-1e5a-4f6b-9c3d-1a2b3c4d5e6f (read, notify)
 *   local-cmd:     6f0b0004-1e5a-4f6b-9c3d-1a2b3c4d5e6f (write)
 *   local-ack:     6f0b0005-1e5a-4f6b-9c3d-1a2b3c4d5e6f (notify)
 */
static const ble_uuid128_t s_svc_uuid = BLE_UUID128_INIT(
    0x6f, 0x5e, 0x4d, 0x3c, 0x2b, 0x1a, 0x3d, 0x9c,
    0x6b, 0x4f, 0x5a, 0x1e, 0x01, 0x00, 0x0b, 0x6f);
static const ble_uuid128_t s_chr_info_uuid = BLE_UUID128_INIT(
    0x6f, 0x5e, 0x4d, 0x3c, 0x2b, 0x1a, 0x3d, 0x9c,
    0x6b, 0x4f, 0x5a, 0x1e, 0x02, 0x00, 0x0b, 0x6f);
static const ble_uuid128_t s_chr_status_uuid = BLE_UUID128_INIT(
    0x6f, 0x5e, 0x4d, 0x3c, 0x2b, 0x1a, 0x3d, 0x9c,
    0x6b, 0x4f, 0x5a, 0x1e, 0x03, 0x00, 0x0b, 0x6f);
static const ble_uuid128_t s_chr_cmd_uuid = BLE_UUID128_INIT(
    0x6f, 0x5e, 0x4d, 0x3c, 0x2b, 0x1a, 0x3d, 0x9c,
    0x6b, 0x4f, 0x5a, 0x1e, 0x04, 0x00, 0x0b, 0x6f);
static const ble_uuid128_t s_chr_ack_uuid = BLE_UUID128_INIT(
    0x6f, 0x5e, 0x4d, 0x3c, 0x2b, 0x1a, 0x3d, 0x9c,
    0x6b, 0x4f, 0x5a, 0x1e, 0x05, 0x00, 0x0b, 0x6f);

static SemaphoreHandle_t s_lock;
static bool s_inited;
static volatile bool s_synced;
static volatile bool s_enabled;
static uint8_t s_own_addr_type;
static char s_adv_name[16];

static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_conn_mtu = 23;
static uint16_t s_status_val_handle;
static uint16_t s_ack_val_handle;
static bool s_notify_status;
static bool s_notify_ack;

static char s_status_json[384];
static size_t s_status_len;
static bkl_ble_reasm_t s_reasm;
static bkl_ble_cmd_handler_t s_cmd_handler;

static int ble_gap_event_cb(struct ble_gap_event *event, void *arg);
static void ble_start_adv(void);

static uint64_t now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000LL);
}

static size_t max_frame_payload(void)
{
    uint16_t mtu = s_conn_mtu >= 23 ? s_conn_mtu : 23;
    /* ATT notification 占 3 B 头，自定义分片占 2 B 头，上限 180 B（pairing.md §5.3）。 */
    size_t avail = (size_t)(mtu - 3);
    if (avail <= BKL_BLE_FRAME_HDR_LEN) {
        return 18;
    }
    size_t p = avail - BKL_BLE_FRAME_HDR_LEN;
    if (p > BKL_BLE_FRAME_MAX_PAYLOAD) {
        p = BKL_BLE_FRAME_MAX_PAYLOAD;
    }
    return p;
}

static esp_err_t ble_send_framed_notify(uint16_t conn_handle,
                                        uint16_t val_handle,
                                        const char *json, size_t len)
{
    if (conn_handle == BLE_HS_CONN_HANDLE_NONE || val_handle == 0 || !json) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t chunk_cap = max_frame_payload();
    uint8_t frame[BKL_BLE_FRAME_HDR_LEN + BKL_BLE_FRAME_MAX_PAYLOAD];
    for (uint8_t seq = 0; seq < 16; seq++) {
        int flen = bkl_ble_frame_slice((const uint8_t *)json, len, seq,
                                       chunk_cap, frame, sizeof(frame));
        if (flen <= 0) {
            break;
        }
        struct os_mbuf *om = ble_hs_mbuf_from_flat(frame, (uint16_t)flen);
        if (!om) {
            return ESP_ERR_NO_MEM;
        }
        int rc = ble_gatts_notify_custom(conn_handle, val_handle, om);
        if (rc != 0) {
            ESP_LOGW(TAG, "BLE notify 失败（handle=%u, rc=%d）",
                     (unsigned)val_handle, rc);
            return ESP_FAIL;
        }
        if (frame[1] & BKL_BLE_FRAME_FLAG_LAST) {
            break;
        }
    }
    return ESP_OK;
}

static void ble_send_ack(const char *cmd_id, bool ok, const char *err_str)
{
    if (!s_notify_ack || s_conn_handle == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    char ack[160];
    const char *id = (cmd_id && cmd_id[0] != '\0') ? cmd_id : "unknown";
    int n = bkl_ble_encode_ack(ack, sizeof(ack), id, ok, err_str);
    if (n > 0) {
        (void)ble_send_framed_notify(s_conn_handle, s_ack_val_handle,
                                     ack, (size_t)n);
    }
}

static int gatt_chr_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                              struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr_handle;
    uintptr_t chr_id = (uintptr_t)arg;

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR &&
        (chr_id == 2 || chr_id == 3)) {
        char copy[sizeof(s_status_json)];
        size_t len = 0;
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
            len = s_status_len;
            if (len > 0) {
                memcpy(copy, s_status_json, len);
            }
            xSemaphoreGive(s_lock);
        }
        if (len == 0) {
            static const char k_empty[] = "{}";
            int rc = os_mbuf_append(ctxt->om, k_empty, sizeof(k_empty) - 1);
            return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        int rc = os_mbuf_append(ctxt->om, copy, (uint16_t)len);
        return rc == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR && chr_id == 4) {
        uint8_t chunk[BKL_BLE_FRAME_HDR_LEN + BKL_BLE_FRAME_MAX_PAYLOAD + 4];
        uint16_t chunk_len = 0;
        int rc = ble_hs_mbuf_to_flat(ctxt->om, chunk, sizeof(chunk), &chunk_len);
        if (rc != 0 || chunk_len < BKL_BLE_FRAME_HDR_LEN) {
            ble_send_ack("frame", false, "bad_params");
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }

        bkl_ble_reasm_status_t st =
            bkl_ble_reasm_feed(&s_reasm, chunk, chunk_len, now_ms());
        if (st == BKL_BLE_REASM_NEED_MORE) {
            return 0;
        }
        if (st == BKL_BLE_REASM_TIMEOUT) {
            ESP_LOGW(TAG, "BLE local-cmd 分片重组超时（conn=%u）",
                     (unsigned)conn_handle);
            ble_send_ack("timeout", false, "internal");
            return 0;
        }
        if (st != BKL_BLE_REASM_COMPLETE) {
            ESP_LOGW(TAG, "BLE local-cmd 分片格式错误");
            ble_send_ack("frame", false, "bad_params");
            return 0;
        }

        bkl_ble_cmd_t cmd;
        if (bkl_ble_parse_cmd((const char *)s_reasm.buf, s_reasm.len, &cmd) != 0) {
            ESP_LOGW(TAG, "BLE local-cmd JSON 非法");
            ble_send_ack("parse", false, "bad_params");
            return 0;
        }

        const char *err_str = "not_supported";
        bool ok = false;
        if (s_cmd_handler) {
            ok = s_cmd_handler(&cmd, &err_str);
        }
        ble_send_ack(cmd.id, ok, ok ? NULL : err_str);
        return 0;
    }

    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]){
            {
                .uuid = &s_chr_info_uuid.u,
                .access_cb = gatt_chr_access_cb,
                .arg = (void *)2,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = &s_chr_status_uuid.u,
                .access_cb = gatt_chr_access_cb,
                .arg = (void *)3,
                .val_handle = &s_status_val_handle,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            },
            {
                .uuid = &s_chr_cmd_uuid.u,
                .access_cb = gatt_chr_access_cb,
                .arg = (void *)4,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = &s_chr_ack_uuid.u,
                .access_cb = gatt_chr_access_cb,
                .arg = (void *)5,
                .val_handle = &s_ack_val_handle,
                .flags = BLE_GATT_CHR_F_NOTIFY,
            },
            {0},
        },
    },
    {0},
};

static void ble_start_adv(void)
{
    if (!s_synced || !s_enabled || s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        return;
    }

    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids128 = &s_svc_uuid;
    fields.num_uuids128 = 1;
    fields.uuids128_is_complete = 1;
    fields.tx_pwr_lvl_is_present = 1;
    fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "设置 BLE 主广播包失败（rc=%d）", rc);
        return;
    }

    struct ble_hs_adv_fields rsp;
    memset(&rsp, 0, sizeof(rsp));
    rsp.name = (uint8_t *)s_adv_name;
    rsp.name_len = (uint8_t)strlen(s_adv_name);
    rsp.name_is_complete = 1;

    rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGE(TAG, "设置 BLE 扫描响应包失败（rc=%d）", rc);
        return;
    }

    struct ble_gap_adv_params adv_params;
    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv_params.itvl_min = BLE_GAP_ADV_ITVL_MS(100);
    adv_params.itvl_max = BLE_GAP_ADV_ITVL_MS(150);

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER,
                           &adv_params, ble_gap_event_cb, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "启动 BLE 广播失败（rc=%d）", rc);
        return;
    }
    ESP_LOGI(TAG, "BLE 广播已启动（name=%s, svc=6f0b0001-...）", s_adv_name);
}

static int ble_gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            s_conn_mtu = ble_att_mtu(s_conn_handle);
            s_notify_status = false;
            s_notify_ack = false;
            bkl_ble_reasm_reset(&s_reasm);
            ESP_LOGI(TAG, "BLE 已连接（handle=%u, mtu=%u）",
                     (unsigned)s_conn_handle, (unsigned)s_conn_mtu);
        } else {
            ESP_LOGW(TAG, "BLE 建连失败（status=%d），恢复广播",
                     event->connect.status);
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            ble_start_adv();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "BLE 已断开（reason=%d）", event->disconnect.reason);
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_conn_mtu = 23;
        s_notify_status = false;
        s_notify_ack = false;
        bkl_ble_reasm_reset(&s_reasm);
        ble_start_adv();
        return 0;

    case BLE_GAP_EVENT_MTU:
        s_conn_mtu = event->mtu.value;
        ESP_LOGI(TAG, "BLE MTU 已协商：%u", (unsigned)s_conn_mtu);
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_status_val_handle) {
            s_notify_status = event->subscribe.cur_notify != 0;
            if (s_notify_status) {
                char copy[sizeof(s_status_json)];
                size_t len = 0;
                if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) == pdTRUE) {
                    len = s_status_len;
                    if (len > 0) {
                        memcpy(copy, s_status_json, len);
                    }
                    xSemaphoreGive(s_lock);
                }
                if (len > 0) {
                    (void)ble_send_framed_notify(s_conn_handle,
                                                 s_status_val_handle,
                                                 copy, len);
                }
            }
        } else if (event->subscribe.attr_handle == s_ack_val_handle) {
            s_notify_ack = event->subscribe.cur_notify != 0;
        }
        ESP_LOGI(TAG, "BLE 订阅更新（status=%d, ack=%d）",
                 s_notify_status ? 1 : 0, s_notify_ack ? 1 : 0);
        return 0;

    case BLE_GAP_EVENT_ADV_COMPLETE:
        ble_start_adv();
        return 0;

    default:
        return 0;
    }
}

static void ble_on_reset(int reason)
{
    s_synced = false;
    ESP_LOGW(TAG, "NimBLE 宿主复位（reason=%d）", reason);
}

static void ble_on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "NimBLE 地址配置失败（rc=%d）", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "NimBLE 推导地址类型失败（rc=%d）", rc);
        return;
    }

    uint8_t addr[6] = {0};
    (void)ble_hs_id_copy_addr(s_own_addr_type, addr, NULL);
    ESP_LOGI(TAG, "NimBLE 就绪（MAC=%02X:%02X:%02X:%02X:%02X:%02X, name=%s）",
             addr[5], addr[4], addr[3], addr[2], addr[1], addr[0], s_adv_name);

    s_synced = true;
    ble_start_adv();
}

static void ble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t bkl_ble_init(const bkl_ble_identity_t *identity)
{
    if (!identity || !identity->device_id || !identity->model ||
        !identity->firmware) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_inited) {
        return ESP_OK;
    }
    if (bkl_ble_format_adv_name(identity->device_id, s_adv_name,
                                sizeof(s_adv_name)) < 0) {
        return ESP_ERR_INVALID_ARG;
    }

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        return ESP_ERR_NO_MEM;
    }

    /* 写入初始 device-info，保证未联网前也可被读取。 */
    const bkl_ble_info_t init_info = {
        .device_id = identity->device_id,
        .model = identity->model,
        .firmware = identity->firmware,
        .state = "CLAIMABLE",
        .gps_fix = false,
        .online = false,
        .ts_s = 0,
        .has_battery = false,
    };
    int n = bkl_ble_encode_info(s_status_json, sizeof(s_status_json), &init_info);
    s_status_len = n > 0 ? (size_t)n : 0;

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init 失败（%s）", esp_err_to_name(err));
        return err;
    }

    ble_hs_cfg.reset_cb = ble_on_reset;
    ble_hs_cfg.sync_cb = ble_on_sync;
    (void)ble_att_set_preferred_mtu(256);

    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_gatts_count_cfg(s_gatt_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gatts_count_cfg 失败（rc=%d）", rc);
        return ESP_FAIL;
    }
    rc = ble_gatts_add_svcs(s_gatt_svcs);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gatts_add_svcs 失败（rc=%d）", rc);
        return ESP_FAIL;
    }
    (void)ble_svc_gap_device_name_set(s_adv_name);

    s_inited = true;
    nimble_port_freertos_init(ble_host_task);
    return ESP_OK;
}

void bkl_ble_set_cmd_handler(bkl_ble_cmd_handler_t handler)
{
    s_cmd_handler = handler;
}

esp_err_t bkl_ble_set_enabled(bool enabled)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    s_enabled = enabled;
    if (!s_synced) {
        return ESP_OK;
    }
    if (enabled) {
        ble_start_adv();
    } else {
        (void)ble_gap_adv_stop();
    }
    return ESP_OK;
}

bool bkl_ble_enabled(void)
{
    return s_inited && s_enabled;
}

bool bkl_ble_connected(void)
{
    return s_inited && s_conn_handle != BLE_HS_CONN_HANDLE_NONE;
}

esp_err_t bkl_ble_publish_status(const char *json, size_t len)
{
    if (!s_inited || !s_lock) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!json || len == 0 || len >= sizeof(s_status_json)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    memcpy(s_status_json, json, len);
    s_status_json[len] = '\0';
    s_status_len = len;
    xSemaphoreGive(s_lock);

    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE && s_notify_status) {
        return ble_send_framed_notify(s_conn_handle, s_status_val_handle,
                                      json, len);
    }
    return ESP_OK;
}
