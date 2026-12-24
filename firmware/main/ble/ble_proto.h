#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * BLE 近场协议纯 C 模块（无 ESP-IDF 依赖，可主机单测）。
 * 契约见 docs/pairing.md §5（分片、device-info / status-notify、local-cmd / local-ack）。
 *
 * 权限红线：local-cmd 绝不解析或暴露 bind/unbind 等授权操作；
 * 未知 op 统一返回 BKL_BLE_CMD_UNKNOWN，由调用方回 error="not_supported"。
 */

#define BKL_BLE_FRAME_HDR_LEN     2
#define BKL_BLE_FRAME_FLAG_LAST   0x01
#define BKL_BLE_FRAME_MAX_PAYLOAD 180
#define BKL_BLE_REASM_BUF_SIZE    512
#define BKL_BLE_REASM_TIMEOUT_MS  10000
#define BKL_BLE_CMD_ID_MAX        40

typedef enum {
    BKL_BLE_REASM_NEED_MORE = 0,
    BKL_BLE_REASM_COMPLETE  = 1,
    BKL_BLE_REASM_TIMEOUT   = -1,
    BKL_BLE_REASM_ERROR     = -2,
} bkl_ble_reasm_status_t;

typedef struct {
    uint8_t  buf[BKL_BLE_REASM_BUF_SIZE];
    size_t   len;
    uint8_t  next_seq;
    bool     active;
    uint64_t start_ms;
} bkl_ble_reasm_t;

typedef enum {
    BKL_BLE_CMD_UNKNOWN = 0,
    BKL_BLE_CMD_FIND,
    BKL_BLE_CMD_LOCATE,
    BKL_BLE_CMD_READ_BATTERY,
    BKL_BLE_CMD_REBOOT,
} bkl_ble_cmd_op_t;

typedef struct {
    bkl_ble_cmd_op_t op;
    char             id[BKL_BLE_CMD_ID_MAX];
    int32_t          dur_s; /* 仅 find 使用，默认 10，范围 1..60 */
} bkl_ble_cmd_t;

typedef struct {
    const char *device_id;
    const char *model;
    const char *firmware;
    const char *state; /* "FACTORY" / "CLAIMABLE" / "CLAIMED" */
    bool        gps_fix;
    bool        online;
    int64_t     ts_s;  /* UTC 秒，0 表示省略 ts */
    bool        has_battery;
    uint16_t    battery_mv;
    uint8_t     battery_pct;
} bkl_ble_info_t;

/* 生成广播名 "BKL-<deviceId 后 4 位>"（pairing.md §5）。返回长度或 -1。 */
int bkl_ble_format_adv_name(const char *device_id, char *out, size_t cap);

/* 重置分片重组状态。 */
void bkl_ble_reasm_reset(bkl_ble_reasm_t *r);

/* 喂入一帧 [seq:1][flags:1][payload]。
 * 返回 COMPLETE 时重组后的 NUL 结尾载荷位于 r->buf（长度 r->len）。 */
bkl_ble_reasm_status_t bkl_ble_reasm_feed(bkl_ble_reasm_t *r,
                                          const uint8_t *frame, size_t frame_len,
                                          uint64_t now_ms);

/* 定时检查进行中的重组是否超过 10 s 超时；超时则清状态并返回 true。 */
bool bkl_ble_reasm_expired(bkl_ble_reasm_t *r, uint64_t now_ms);

/* 从整段 JSON 取出第 seq 片 [seq][flags][payload]，写入 out。
 * max_payload 为单帧负载上限（<=180）。返回帧总字节数（>0），0 表示无更多分片，-1 参数非法。 */
int bkl_ble_frame_slice(const uint8_t *payload, size_t payload_len,
                        uint8_t seq, size_t max_payload,
                        uint8_t *out, size_t out_cap);

/* 解析 local-cmd JSON。返回 0 表示格式合法（op 可能为 UNKNOWN），-1 表示 JSON 非法或缺 id/op。 */
int bkl_ble_parse_cmd(const char *json, size_t len, bkl_ble_cmd_t *out);

/* 编码 device-info / status-notify JSON（纯整数，不依赖 %f）。返回字节数或 -1。 */
int bkl_ble_encode_info(char *out, size_t cap, const bkl_ble_info_t *info);

/* 编码 local-ack JSON：{"id":"...","ok":true,"error":null}。返回字节数或 -1。 */
int bkl_ble_encode_ack(char *out, size_t cap, const char *cmd_id,
                       bool ok, const char *error);
