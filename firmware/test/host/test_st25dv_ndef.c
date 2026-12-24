#include <stdio.h>
#include <string.h>

#include "st25dv_ndef.h"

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
    uint8_t cc[4];
    CHECK(bkl_st25dv_cc_encode(cc, 2048) == 0);
    const uint8_t cc2k[4] = {0xE1, 0x40, 0xFF, 0x00};
    CHECK(memcmp(cc, cc2k, 4) == 0);
    CHECK(bkl_st25dv_cc_encode(cc, 512) == 0);
    const uint8_t cc512[4] = {0xE1, 0x40, 0x3F, 0x00};
    CHECK(memcmp(cc, cc512, 4) == 0);
    CHECK(bkl_st25dv_cc_encode(cc, 0) == -1);
    CHECK(bkl_st25dv_cc_encode(cc, 8) == -1);

    const char *uri = "https://api.bycicle-locating.top/bind?d=BKL-2026-000123&c=7QK2M5XJ4TZP6RWN";
    const size_t uri_len = strlen(uri);
    uint8_t tlv[128];
    int n = bkl_st25dv_ndef_encode_uri(tlv, sizeof(tlv), "api.bycicle-locating.top",
                                       "BKL-2026-000123", "7QK2M5XJ4TZP6RWN");
    CHECK(n == (int)uri_len);
    CHECK(tlv[0] == 0x03);
    CHECK(tlv[1] == (uint8_t)(uri_len - 3));
    CHECK(tlv[2] == 0xD1 && tlv[3] == 0x01 && tlv[4] == (uint8_t)(uri_len - 7));
    CHECK(tlv[5] == 'U' && tlv[6] == 0x04);
    CHECK(memcmp(&tlv[7], uri + 8, uri_len - 8) == 0);
    CHECK(tlv[n - 1] == 0xFE);

    char out[128];
    CHECK(bkl_st25dv_ndef_decode_uri(tlv, (size_t)n, out, sizeof(out)) == 0);
    CHECK(strcmp(out, uri) == 0);

    /* 跳过前导 NULL TLV (0x00) */
    uint8_t padded[132];
    padded[0] = 0x00;
    padded[1] = 0x00;
    memcpy(&padded[2], tlv, (size_t)n);
    CHECK(bkl_st25dv_ndef_decode_uri(padded, (size_t)n + 2, out, sizeof(out)) == 0);
    CHECK(strcmp(out, uri) == 0);

    /* 0xFF 扩展长度（大端） */
    uint8_t ext[128];
    ext[0] = 0x03;
    ext[1] = 0xFF;
    ext[2] = 0x00;
    ext[3] = tlv[1];
    memcpy(&ext[4], &tlv[2], tlv[1]);
    CHECK(bkl_st25dv_ndef_decode_uri(ext, 4 + tlv[1], out, sizeof(out)) == 0);
    CHECK(strcmp(out, uri) == 0);

    /* 前缀 0x00：无 scheme */
    memcpy(ext, tlv, (size_t)n);
    ext[6] = 0x00;
    CHECK(bkl_st25dv_ndef_decode_uri(ext, (size_t)n, out, sizeof(out)) == 0);
    CHECK(strcmp(out, uri + 8) == 0);

    /* 脱敏输出不得包含声明码明文 */
    char redacted[128];
    CHECK(bkl_st25dv_redact_uri(uri, redacted, sizeof(redacted)) == 0);
    CHECK(strcmp(redacted, "https://api.bycicle-locating.top/bind?d=BKL-2026-000123&c=***") == 0);
    CHECK(strstr(redacted, "7QK2M5XJ4TZP6RWN") == NULL);

    /* 错误路径 */
    CHECK(bkl_st25dv_ndef_encode_uri(tlv, 8, "example.com", "BKL-2026-000123",
                                     "7QK2M5XJ4TZP6RWN") == -1);
    CHECK(bkl_st25dv_ndef_encode_uri(tlv, sizeof(tlv), "", "d", "c") == -1);
    CHECK(bkl_st25dv_ndef_encode_uri(tlv, sizeof(tlv), "a.com/x", "BKL-2026-000123",
                                     "7QK2M5XJ4TZP6RWN") == -1);
    CHECK(bkl_st25dv_ndef_encode_uri(tlv, sizeof(tlv), "a.com", "BKL&bad",
                                     "7QK2M5XJ4TZP6RWN") == -1);
    CHECK(bkl_st25dv_ndef_encode_uri(
              tlv, sizeof(tlv),
              "very-long-host-name-that-makes-the-uri-exceed-the-limit.example",
              "BKL-2026-000123", "7QK2M5XJ4TZP6RWN") == -1);
    CHECK(bkl_st25dv_ndef_decode_uri(tlv, (size_t)n, out, 10) == -2);

    memcpy(ext, tlv, (size_t)n);
    ext[0] = 0x04;
    CHECK(bkl_st25dv_ndef_decode_uri(ext, (size_t)n, out, sizeof(out)) == -1);
    memcpy(ext, tlv, (size_t)n);
    ext[5] = 'T';
    CHECK(bkl_st25dv_ndef_decode_uri(ext, (size_t)n, out, sizeof(out)) == -1);
    memcpy(ext, tlv, (size_t)n);
    ext[6] = 0x05;
    CHECK(bkl_st25dv_ndef_decode_uri(ext, (size_t)n, out, sizeof(out)) == -1);
    CHECK(bkl_st25dv_ndef_decode_uri(tlv, 5, out, sizeof(out)) == -1);

    if (g_failures == 0) {
        printf("ST25DV NDEF 主机单测全部通过\n");
        return 0;
    }
    return 1;
}
