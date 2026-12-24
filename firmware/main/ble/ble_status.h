#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "ble_proto.h"
#include "esp_err.h"

/*
 * BLE 近场服务（GATT Peripheral），契约见 docs/pairing.md §5。
 *
 * ⚠️ 权限边界：本模块**不提供绑定/解绑能力**。
 * 绑定只由 App 触碰 NFC → 后端核验声明码完成；
 * BLE 只暴露 device-info / status-notify / local-cmd 三类只读或本地动作。
 * 任何"连上蓝牙就算车主"的实现都视为严重缺陷。
 */

typedef struct {
    const char *device_id;
    const char *model;
    const char *firmware;
} bkl_ble_identity_t;

/* local-cmd 回调：在 NimBLE host 任务上下文执行，禁止阻塞。
 * 返回 true 表示执行成功；返回 false 时通过 *err_out 返回协议错误码（如 "not_supported"）。 */
typedef bool (*bkl_ble_cmd_handler_t)(const bkl_ble_cmd_t *cmd,
                                      const char **err_out);

/* 初始化 GATT 表并启动 NimBLE host 栈。 */
esp_err_t bkl_ble_init(const bkl_ble_identity_t *identity);

/* 注册 local-cmd 处理回调（仅用于 find 等本地非授权动作）。 */
void bkl_ble_set_cmd_handler(bkl_ble_cmd_handler_t handler);

/* 开/关广播。 */
esp_err_t bkl_ble_set_enabled(bool enabled);
bool bkl_ble_enabled(void);

/* 当前是否有手机通过 BLE 连入（仅用于本地状态展示与省电，不代表车主身份）。 */
bool bkl_ble_connected(void);

/* 更新最新状态快照并在已订阅时推送 status-notify（JSON，见 pairing.md §5.1）。 */
esp_err_t bkl_ble_publish_status(const char *json, size_t len);
