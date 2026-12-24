#pragma once

#include <stdint.h>

#include "esp_err.h"

/*
 * 发光板 PWM 驱动（docs/hardware.md §3/§3.1）：
 *   - 经 GPIO7（LIGHT_PWM）输出 1 kHz LEDC PWM 给发光板驱动板 TRIG/PWM；
 *   - 默认空闲保持低电平熄灭；
 *   - 闪烁与亮度渐变在独立任务执行，不阻塞 BLE 回调或采样任务。
 */

#ifndef CONFIG_BKL_LIGHT_PWM_GPIO
#define CONFIG_BKL_LIGHT_PWM_GPIO 7
#endif

esp_err_t bkl_light_init(void);

/* 立即设置占空比（0..100%）。 */
esp_err_t bkl_light_set_percent(uint8_t percent);

/* 触发找车闪烁（非阻塞入队）。 */
esp_err_t bkl_light_find_me(void);

/* 触发一次自检序列：25% → 60% → 100% 调光 + 5 次闪烁后熄灭（非阻塞入队）。 */
esp_err_t bkl_light_selftest(void);
