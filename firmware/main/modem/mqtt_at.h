#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * EC800M MQTT AT 命令的纯拼装/解析（不依赖 ESP-IDF，可主机单测）。
 *
 * 拼装函数返回命令长度（不含 CRLF）；-1 表示参数非法或缓冲区不足。
 * 字符串参数含 '"'、'\\' 或控制字符时拒绝，避免破坏 AT 语法。
 * 解析函数接受带前导空白的 +QMTOPEN/+QMTCONN/+QMTPUB/+QFUPL 行。
 */

int bkl_mqtt_at_open(char *buf, size_t cap, int link, const char *host, uint16_t port);
int bkl_mqtt_at_conn(char *buf, size_t cap, int link, const char *client_id,
                     const char *user, const char *password);
/* 遗嘱：使用 AT+QMTCFG="willex" 按长度写入原始载荷，QoS 1、retained。
 * 实测 EC800MCNGB 的 "will" 不会反转义 \"，会在首个引号处将 JSON 截断为 "{"；
 * 改用 "willex" 经 '>' 提示符写裸字节，必须在 AT+QMTOPEN 之前配置，
 * payload_len 上限 256 字节（Quectel 限制）。 */
int bkl_mqtt_at_willex(char *buf, size_t cap, int link, const char *topic,
                       size_t payload_len);
int bkl_mqtt_at_pubex(char *buf, size_t cap, int link, uint16_t msg_id, uint8_t qos,
                      bool retain, const char *topic, size_t payload_len);
int bkl_mqtt_at_qfupl(char *buf, size_t cap, const char *path, size_t size,
                      uint16_t timeout_s);
int bkl_mqtt_at_cacert(char *buf, size_t cap, int ctx, const char *path);

/* 返回 0 成功；-1 格式不符或字段越界。 */
int bkl_mqtt_at_parse_open(const char *line, int *link, int *result);
int bkl_mqtt_at_parse_conn(const char *line, int *link, int *result, int *state);
/* +QMTCONN: <link>,<state>（AT+QMTCONN? 主动查询；state=3 表示已连接）。 */
int bkl_mqtt_at_parse_conn_query(const char *line, int *link, int *state);
int bkl_mqtt_at_parse_pub(const char *line, int *link, uint16_t *msg_id, int *result);
int bkl_mqtt_at_parse_qfupl(const char *line, size_t *size, uint32_t *checksum);

/* +QMTSTAT: <link>,<code> —— 模组主动报告连接断开。 */
int bkl_mqtt_at_parse_stat(const char *line, int *link, int *result);
