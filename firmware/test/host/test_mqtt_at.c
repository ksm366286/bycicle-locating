#include <stdio.h>
#include <string.h>

#include "mqtt_at.h"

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
    char buf[160];

    int n = bkl_mqtt_at_open(buf, sizeof(buf), 0, "mqtt.bycicle-locating.top", 8883);
    CHECK(n == (int)strlen(buf));
    CHECK(strcmp(buf, "AT+QMTOPEN=0,\"mqtt.bycicle-locating.top\",8883") == 0);

    n = bkl_mqtt_at_conn(buf, sizeof(buf), 0, "BKL-2026-000001",
                         "BKL-2026-000001", "s3cret");
    CHECK(n > 0);
    CHECK(strcmp(buf,
                 "AT+QMTCONN=0,\"BKL-2026-000001\",\"BKL-2026-000001\",\"s3cret\"") == 0);

    n = bkl_mqtt_at_pubex(buf, sizeof(buf), 0, 7, 1, false,
                          "v1/device/BKL-2026-000001/telemetry", 123);
    CHECK(n > 0);
    CHECK(strcmp(buf,
                 "AT+QMTPUBEX=0,7,1,0,\"v1/device/BKL-2026-000001/telemetry\",123") == 0);

    n = bkl_mqtt_at_pubex(buf, sizeof(buf), 0, 7, 1, true, "t", 0);
    CHECK(n > 0);
    CHECK(strcmp(buf, "AT+QMTPUBEX=0,7,1,1,\"t\",0") == 0);

    n = bkl_mqtt_at_qfupl(buf, sizeof(buf), "/mqtt-ca.pem", 1234, 60);
    CHECK(n > 0);
    CHECK(strcmp(buf, "AT+QFUPL=\"/mqtt-ca.pem\",1234,60") == 0);

    n = bkl_mqtt_at_cacert(buf, sizeof(buf), 0, "/mqtt-ca.pem");
    CHECK(n > 0);
    CHECK(strcmp(buf, "AT+QSSLCFG=\"cacert\",0,\"/mqtt-ca.pem\"") == 0);

    /* 遗嘱：改用 willex 按长度经 '>' 写原始 JSON，QoS 1、retained。 */
    char will[512];
    const char *will_json = "{\"v\":1,\"online\":false}";
    n = bkl_mqtt_at_willex(will, sizeof(will), 0,
                           "v1/device/BKL-2026-000001/status",
                           strlen(will_json));
    CHECK(n == (int)strlen(will));
    CHECK(strcmp(will,
                 "AT+QMTCFG=\"willex\",0,1,1,1,\"v1/device/BKL-2026-000001/status\",22") == 0);

    CHECK(bkl_mqtt_at_willex(will, 16, 0, "t", 1) == -1);
    CHECK(bkl_mqtt_at_willex(will, sizeof(will), 0, NULL, 1) == -1);
    CHECK(bkl_mqtt_at_willex(will, sizeof(will), 0, "t", 0) == -1);
    CHECK(bkl_mqtt_at_willex(will, sizeof(will), 0, "t\"x", 1) == -1);
    CHECK(bkl_mqtt_at_willex(will, sizeof(will), 0, "t", 256) > 0);
    CHECK(bkl_mqtt_at_willex(will, sizeof(will), 0, "t", 257) == -1);

    /* 缓冲区不足 */
    CHECK(bkl_mqtt_at_open(buf, 8, 0, "h", 8883) == -1);
    CHECK(bkl_mqtt_at_conn(buf, 8, 0, "c", "u", "p") == -1);

    /* 参数不合法 */
    CHECK(bkl_mqtt_at_open(buf, sizeof(buf), -1, "h", 8883) == -1);
    CHECK(bkl_mqtt_at_open(buf, sizeof(buf), 0, NULL, 8883) == -1);
    CHECK(bkl_mqtt_at_open(buf, sizeof(buf), 0, "h", 0) == -1);
    CHECK(bkl_mqtt_at_open(buf, sizeof(buf), 0, "h\"x", 8883) == -1);
    CHECK(bkl_mqtt_at_open(buf, sizeof(buf), 0, "h\nx", 8883) == -1);
    CHECK(bkl_mqtt_at_conn(buf, sizeof(buf), 0, "c", "u", "p\"w") == -1);
    CHECK(bkl_mqtt_at_conn(buf, sizeof(buf), 0, "c", "u", NULL) == -1);
    CHECK(bkl_mqtt_at_pubex(buf, sizeof(buf), 0, 0, 1, false, "t", 1) == -1);
    CHECK(bkl_mqtt_at_pubex(buf, sizeof(buf), 0, 7, 3, false, "t", 1) == -1);
    CHECK(bkl_mqtt_at_pubex(buf, sizeof(buf), 0, 7, 1, false, "t\"x", 1) == -1);
    CHECK(bkl_mqtt_at_qfupl(buf, sizeof(buf), "/x", 0, 60) == -1);
    CHECK(bkl_mqtt_at_qfupl(buf, sizeof(buf), "/x", 10, 0) == -1);
    CHECK(bkl_mqtt_at_cacert(buf, sizeof(buf), 0, NULL) == -1);

    /* 响应解析 */
    int link = -1;
    int result = -1;
    int state = -1;
    uint16_t msg_id = 0;
    size_t size = 0;
    uint32_t checksum = 0;

    CHECK(bkl_mqtt_at_parse_open("+QMTOPEN: 0,0", &link, &result) == 0);
    CHECK(link == 0 && result == 0);
    CHECK(bkl_mqtt_at_parse_open("  +QMTOPEN: 1,-1\r\n", &link, &result) == 0);
    CHECK(link == 1 && result == -1);
    CHECK(bkl_mqtt_at_parse_open("+QMTOPEN: 0, 2", &link, &result) == 0);
    CHECK(link == 0 && result == 2);

    CHECK(bkl_mqtt_at_parse_conn("+QMTCONN: 0,0,0", &link, &result, &state) == 0);
    CHECK(link == 0 && result == 0 && state == 0);
    CHECK(bkl_mqtt_at_parse_conn("+QMTCONN: 1,3,2", &link, &result, &state) == 0);
    CHECK(link == 1 && result == 3 && state == 2);
    /* 第三个字段是 broker 的 CONNACK：4 = bad username/password，必须能被识别。 */
    CHECK(bkl_mqtt_at_parse_conn("+QMTCONN: 0,0,4", &link, &result, &state) == 0);
    CHECK(link == 0 && result == 0 && state == 4);

    /* AT+QMTCONN? 主动查询：两个字段 <link>,<state>（3=已连接）。 */
    CHECK(bkl_mqtt_at_parse_conn_query("+QMTCONN: 0,3", &link, &state) == 0);
    CHECK(link == 0 && state == 3);
    CHECK(bkl_mqtt_at_parse_conn_query("+QMTCONN: 0,2", &link, &state) == 0);
    CHECK(link == 0 && state == 2);
    CHECK(bkl_mqtt_at_parse_conn_query("+QMTCONN: 0,0,0", &link, &state) == -1);
    CHECK(bkl_mqtt_at_parse_conn_query(NULL, &link, &state) == -1);

    /* 模组主动上报掉线：+QMTSTAT: <link>,<code> */
    CHECK(bkl_mqtt_at_parse_stat("+QMTSTAT: 0,1", &link, &result) == 0);
    CHECK(link == 0 && result == 1);
    CHECK(bkl_mqtt_at_parse_stat("  +QMTSTAT: 1,-1\r\n", &link, &result) == 0);
    CHECK(link == 1 && result == -1);
    CHECK(bkl_mqtt_at_parse_stat("+QMTSTAT: 0", &link, &result) == -1);
    CHECK(bkl_mqtt_at_parse_stat(NULL, &link, &result) == -1);

    CHECK(bkl_mqtt_at_parse_pub("+QMTPUB: 0,7,0", &link, &msg_id, &result) == 0);
    CHECK(link == 0 && msg_id == 7 && result == 0);
    CHECK(bkl_mqtt_at_parse_pub("+QMTPUBEX: 0,12,0", &link, &msg_id, &result) == 0);
    CHECK(link == 0 && msg_id == 12 && result == 0);
    CHECK(bkl_mqtt_at_parse_pub("+QMTPUBFOO: 0,7,0", &link, &msg_id, &result) == -1);
    CHECK(bkl_mqtt_at_parse_pub("+QMTPUB: 0,65535,0", &link, &msg_id, &result) == 0);
    CHECK(msg_id == 65535);
    CHECK(bkl_mqtt_at_parse_pub("+QMTPUB: 0,0,0", &link, &msg_id, &result) == -1);
    CHECK(bkl_mqtt_at_parse_pub("+QMTPUB: 0,70000,0", &link, &msg_id, &result) == -1);

    /* +QFUPL 的校验和为十六进制（如 2d19、a0f3）。 */
    CHECK(bkl_mqtt_at_parse_qfupl("+QFUPL: 1234,5678", &size, &checksum) == 0);
    CHECK(size == 1234 && checksum == 0x5678U);
    CHECK(bkl_mqtt_at_parse_qfupl("+QFUPL: 1862,2d19", &size, &checksum) == 0);
    CHECK(size == 1862 && checksum == 0x2d19U);
    CHECK(bkl_mqtt_at_parse_qfupl("+QFUPL: 1862,0xA0F3", &size, &checksum) == 0);
    CHECK(size == 1862 && checksum == 0xa0f3U);
    CHECK(bkl_mqtt_at_parse_qfupl("+QFUPL: 1862,zzzz", &size, &checksum) == -1);

    CHECK(bkl_mqtt_at_parse_open("OK", &link, &result) == -1);
    CHECK(bkl_mqtt_at_parse_open(NULL, &link, &result) == -1);
    CHECK(bkl_mqtt_at_parse_conn("+QMTCONN: 0,0", &link, &result, &state) == -1);
    CHECK(bkl_mqtt_at_parse_pub("+QMTPUB: 0,7", &link, &msg_id, &result) == -1);
    CHECK(bkl_mqtt_at_parse_pub("+QMTPUB: 0,7,0,9", &link, &msg_id, &result) == -1);

    if (g_failures == 0) {
        printf("MQTT AT tests passed\n");
        return 0;
    }
    fprintf(stderr, "失败 %d 项\n", g_failures);
    return 1;
}
