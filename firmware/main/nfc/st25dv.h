#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "st25dv_ndef.h"

/*
 * ST25DV16K：I²C + ISO/IEC 15693（NFC Forum Type 5）双接口动态标签。
 * 契约见 docs/pairing.md §2 与 docs/adr/0004-st25dv16k-tag.md。
 *
 * 本模块只暴露"读写标签里的绑定 URI"这一件事。NDEF 的能力容器（CC）、TLV 与
 * URI 记录都由 st25dv_ndef 内部拼装，调用方只要给 host + deviceId + claimCode。
 *
 * 三条硬约束：
 *   1. 写之前必须确认没有 RF 场——手机正在读时写会失败甚至写坏，
 *      读芯片 EH_CTRL_DYN.FIELD_ON 位判断（I²C 失败时保守拒写）；
 *   2. 写完必须读回逐字节校验，不一致就返回错误，不许谎报成功；
 *   3. 标签里除了 NDEF URI 不放任何密钥，日志不得输出声明码明文。
 */

/* 在共享 I²C 总线上注册 0x53（用户区）/0x57（系统区），读 UID/IC_REF/容量，
 * 并可选配置 GPO 引脚检测 RF 场事件。bus 由 main.c 初始化并持有；
 * gpo_gpio 传 -1 表示不接 GPO。 */
esp_err_t bkl_st25dv_init(i2c_master_bus_handle_t bus, int gpo_gpio);

/* 当前是否有手机在场（RF 场存在）。写 NDEF 前必须为 false。 */
bool bkl_st25dv_rf_field(void);

/* GPO 引脚累计捕获的 RF 场边沿事件次数（未接 GPO 时恒为 0）。 */
uint32_t bkl_st25dv_gpo_events(void);

/* 读出标签里的绑定 URI，结果以 NUL 结尾。未格式化或无 URI 返回 ESP_ERR_NOT_FOUND。 */
esp_err_t bkl_st25dv_read_uri(char *out, size_t cap);

/* 写入绑定 URI 并读回校验。有 RF 场时返回 ESP_ERR_INVALID_STATE。 */
esp_err_t bkl_st25dv_write_bind_uri(const char *host, const char *device_id,
                                    const char *claim_code);

/* 产线与测试用的原始访问。写入同样受"无 RF 场"约束。 */
esp_err_t bkl_st25dv_write_raw(uint16_t offset, const void *data, size_t len);
esp_err_t bkl_st25dv_read_raw(uint16_t offset, void *out, size_t len);
