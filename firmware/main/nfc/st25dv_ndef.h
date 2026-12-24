#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 绑定 URI 上限："https://" + host + "/bind?d=" + deviceId + "&c=" + claimCode。 */
#define BKL_NDEF_URI_MAX 96

/* ST25DV16K 用户区容量（16 Kbit = 2048 B）。 */
#define BKL_ST25DV_MEM_BYTES 2048

/* 生成 Type 5 能力容器：E1 40 MLEN 00，MLEN=(mem_bytes-4)/8（上限 0xFF）。返回 0 或 -1。 */
int bkl_st25dv_cc_encode(uint8_t out[4], uint32_t mem_bytes);

/* 生成 https://<host>/bind?d=<device_id>&c=<claim_code> 的 NDEF TLV。
 * 返回写入字节数（>0）或 -1（参数非法/长度超限/缓冲不足）。 */
int bkl_st25dv_ndef_encode_uri(uint8_t *out, size_t cap, const char *host,
                               const char *device_id, const char *claim_code);

/* 解析 NDEF TLV 并输出完整 URI（含 https://）。
 * 返回 0 成功、-1 非法/未找到/不支持、-2 输出缓冲不足。 */
int bkl_st25dv_ndef_decode_uri(const uint8_t *buf, size_t len, char *out,
                               size_t cap);

/* 将绑定 URI 中的声明码参数 c=<...> 脱敏为 c=***，避免明文进日志。返回 0 或 -1。 */
int bkl_st25dv_redact_uri(const char *uri, char *out, size_t cap);
