#include <stdio.h>
#include <string.h>

#include "ble_proto.h"

static int g_failures = 0;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

int main(void)
{
    /* 1. 广播名 BKL-<后 4 位> */
    char name[16];
    CHECK(bkl_ble_format_adv_name("BKL-2026-990001", name, sizeof(name)) == 8);
    CHECK(strcmp(name, "BKL-0001") == 0);
    CHECK(bkl_ble_format_adv_name("ABC", name, sizeof(name)) == -1);
    CHECK(bkl_ble_format_adv_name("BKL-2026-990001", name, 4) == -1);

    /* 2. 单帧与多帧分片切片 + 重组 */
    const char *cmd_json = "{\"op\":\"find\",\"id\":\"a1b2c3d4\",\"params\":{\"dur_s\":6}}";
    size_t cmd_len = strlen(cmd_json);
    bkl_ble_reasm_t r;
    bkl_ble_reasm_reset(&r);

    uint8_t frame[32];
    bkl_ble_reasm_status_t st = BKL_BLE_REASM_ERROR;
    for (uint8_t seq = 0; seq < 10; seq++) {
        int flen = bkl_ble_frame_slice((const uint8_t *)cmd_json, cmd_len,
                                       seq, 18, frame, sizeof(frame));
        if (flen == 0) {
            break;
        }
        CHECK(flen > 2);
        st = bkl_ble_reasm_feed(&r, frame, (size_t)flen, 1000U + seq * 50U);
        if (st == BKL_BLE_REASM_COMPLETE) {
            break;
        }
        CHECK(st == BKL_BLE_REASM_NEED_MORE);
    }
    CHECK(st == BKL_BLE_REASM_COMPLETE);
    CHECK(r.len == cmd_len);
    CHECK(strcmp((const char *)r.buf, cmd_json) == 0);

    /* 3. 重组 10 s 超时丢弃 */
    bkl_ble_reasm_reset(&r);
    int f0 = bkl_ble_frame_slice((const uint8_t *)cmd_json, cmd_len, 0, 18, frame, sizeof(frame));
    CHECK(f0 > 2);
    CHECK(bkl_ble_reasm_feed(&r, frame, (size_t)f0, 1000) == BKL_BLE_REASM_NEED_MORE);
    CHECK(!bkl_ble_reasm_expired(&r, 10500));
    CHECK(bkl_ble_reasm_expired(&r, 11001));
    CHECK(!r.active);

    /* 乱序 seq 被拒绝 */
    int f1 = bkl_ble_frame_slice((const uint8_t *)cmd_json, cmd_len, 1, 18, frame, sizeof(frame));
    CHECK(f1 > 2);
    CHECK(bkl_ble_reasm_feed(&r, frame, (size_t)f1, 12000) == BKL_BLE_REASM_ERROR);

    /* 4. local-cmd 解析：允许 find，未知/越权操作（如 bind）返回 UNKNOWN */
    bkl_ble_cmd_t cmd;
    CHECK(bkl_ble_parse_cmd(cmd_json, cmd_len, &cmd) == 0);
    CHECK(cmd.op == BKL_BLE_CMD_FIND);
    CHECK(strcmp(cmd.id, "a1b2c3d4") == 0);
    CHECK(cmd.dur_s == 6);

    const char *bind_try = "{\"op\":\"bind\",\"id\":\"x1\"}";
    CHECK(bkl_ble_parse_cmd(bind_try, strlen(bind_try), &cmd) == 0);
    CHECK(cmd.op == BKL_BLE_CMD_UNKNOWN);

    const char *bad_json = "{\"op\":\"find\"}";
    CHECK(bkl_ble_parse_cmd(bad_json, strlen(bad_json), &cmd) == -1);

    /* 5. device-info 与 local-ack 编码 */
    char json_out[256];
    const bkl_ble_info_t info = {
        .device_id = "BKL-2026-990001",
        .model = "BKL1",
        .firmware = "0.1.0",
        .state = "CLAIMED",
        .gps_fix = false,
        .online = true,
        .ts_s = 1793340723, /* 2026-10-30T06:12:03Z */
        .has_battery = false,
    };
    int ilen = bkl_ble_encode_info(json_out, sizeof(json_out), &info);
    CHECK(ilen > 0);
    CHECK(strstr(json_out, "\"id\":\"BKL-2026-990001\"") != NULL);
    CHECK(strstr(json_out, "\"online\":true") != NULL);
    CHECK(strstr(json_out, "\"gpsFix\":false") != NULL);
    CHECK(strstr(json_out, "\"ts\":\"2026-10-30T06:12:03Z\"") != NULL);

    int alen = bkl_ble_encode_ack(json_out, sizeof(json_out), "a1b2c3d4", true, NULL);
    CHECK(alen > 0);
    CHECK(strcmp(json_out, "{\"id\":\"a1b2c3d4\",\"ok\":true,\"error\":null}") == 0);

    alen = bkl_ble_encode_ack(json_out, sizeof(json_out), "x1", false, "not_supported");
    CHECK(alen > 0);
    CHECK(strcmp(json_out, "{\"id\":\"x1\",\"ok\":false,\"error\":\"not_supported\"}") == 0);

    if (g_failures == 0) {
        printf("BLE 协议主机单测全部通过\n");
        return 0;
    }
    return 1;
}
