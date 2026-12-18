#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/*
 * EC800M 的 AT 指令引擎。
 *
 * ⚠️ 全工程只有 modem/ 目录允许出现 AT 指令字符串与 URC 前缀解析。
 * 其他模块（采样、上报、电源）只调用本接口，不知道模组型号。
 *
 * 实现要点（M1）：
 *   - 单写线程 + 单读线程：写指令与解析 URC 不能互相阻塞；
 *   - 每条指令带超时，超时后必须回到干净状态（\r\n 清缓冲 + 重试一次）；
 *   - URC 随时可能插到指令回显中间，必须按行解析而不是按次读取；
 *   - 具体指令见《ECx00x&EG800K&EG810M&EG91xN&EG915K&EG950A Series AT Commands Manual》，
 *     引用时在代码注释里写上章节号。
 */

#define BKL_AT_LINE_MAX 256

/* URC 回调：收到不含指令回显的独立行时调用。返回 0 表示已处理。
 *
 * 回调在 AT 读任务上下文执行：不得阻塞，也不得在回调里调用 bkl_at_cmd
 * （命令要等读任务，会互相等待）。需要发指令的 URC 应转交其它任务。
 * line 只在回调期间有效，需要保留时必须自行复制。 */
typedef int (*bkl_urc_handler_t)(const char *line, void *ctx);

/* 打开 UART 并让模组进入可接受指令的状态。 */
esp_err_t bkl_at_init(int uart_num, int tx_gpio, int rx_gpio, int baud);

/* 发送一条同步指令并等待期望前缀。out 为 NULL 时不回传内容。
 *
 * expect_prefix 为空或 "OK" 时等最终 OK；否则数据行必须在 OK 之前出现，
 * 收到数据行并消费终端 OK 后返回 ESP_OK；若直接收到 OK 但无匹配行，立刻返回
 * ESP_ERR_NOT_FOUND（不空等到超时）。
 * 模组返回 ERROR/+CME ERROR/+CMS ERROR 时返回 ESP_ERR_INVALID_RESPONSE，
 * 并把原始错误行复制到 out，调用方可据此区分 +CME ERROR: 516 等业务错误。 */
esp_err_t bkl_at_cmd(const char *cmd, const char *expect_prefix,
                     char *out, size_t out_cap, uint32_t timeout_ms);

/* 同上，但超时不重试。时间门这类有总预算的调用使用。 */
esp_err_t bkl_at_cmd_once(const char *cmd, const char *expect_prefix,
                          char *out, size_t out_cap, uint32_t timeout_ms);

/* 异步 URC 指令（先回 OK，稍后回匹配 URC，如 QMTOPEN/QMTCONN/QMTDISC/QMTCLOSE）。
 * 只发送一次，不盲目重试已在途的网络操作；收到 OK 后若等 URC 超时，不会误清
 * 模组 UART 就绪状态。 */
esp_err_t bkl_at_cmd_urc(const char *cmd, const char *expect_urc,
                         char *out, size_t out_cap, uint32_t timeout_ms);

/* 不发送命令，等一条匹配行及其终端 OK。用于两段式命令写完后等回执
 * （+QMTPUB / +QFUPL）。 */
esp_err_t bkl_at_expect(const char *expect_prefix, char *out, size_t out_cap,
                        uint32_t timeout_ms);

/* 两段式命令：发送 cmd，等提示符（'>'，或 prompt_line 指定的整行，
 * 如 QFUPL 的 CONNECT），写裸数据，再等 expect_final 行与终端 OK。
 * 整个序列持有命令锁，避免其它 AT 命令插进提示符与载荷之间。 */
esp_err_t bkl_at_upload(const char *cmd, const char *prompt_line,
                        const void *data, size_t len,
                        const char *expect_final, char *out, size_t out_cap,
                        uint32_t timeout_ms);

/* 注册 URC 处理器，可多次调用。 */
esp_err_t bkl_at_register_urc(bkl_urc_handler_t handler, void *ctx);

/* 模组是否已完成上电初始化（能稳定回应 AT）。 */
bool bkl_at_ready(void);
