#include <stdio.h>
#include <string.h>

#include "modem_time_parse.h"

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
    int64_t e = 0;
    char buf[32];

    /* 2026-12-01T11:20:30Z */
    CHECK(bkl_time_parse_qlts("+QLTS: \"2026/12/01,11:20:30+00\"", &e) == 0);
    CHECK(e == 1796124030LL);

    /* 同一时刻的 UTC+8 本地表示（AT+QLTS=2 返回本地时间 + 时区偏移） */
    e = 0;
    CHECK(bkl_time_parse_qlts("+QLTS: \"2026/12/01,19:20:30+32,0\"", &e) == 0);
    CHECK(e == 1796124030LL);

    /* EC800M 实测 AT+CCLK? 返回 UTC/GMT + 时区标注，不再重复减去时区。 */
    e = 0;
    CHECK(bkl_time_parse_cclk("+CCLK: \"26/12/01,11:20:30+32\"", &e) == 0);
    CHECK(e == 1796124030LL);

    e = 0;
    CHECK(bkl_time_parse_cclk("+CCLK: \"26/12/01,11:20:30-20\"", &e) == 0);
    CHECK(e == 1796124030LL);

    /* 真机样本（2026-12-18 14:26:56 CST = 06:26:56 UTC） */
    e = 0;
    CHECK(bkl_time_parse_cclk("+CCLK: \"26/12/18,06:26:56+32\"", &e) == 0);
    CHECK(e == 1797575216LL);

    /* 闰日 */
    e = 0;
    CHECK(bkl_time_parse_qlts("+QLTS: \"2024/02/29,00:00:00+00\"", &e) == 0);
    CHECK(e == 1709164800LL);

    /* 不带引号 */
    e = 0;
    CHECK(bkl_time_parse_cclk("+CCLK: 26/12/01,11:20:30+00", &e) == 0);
    CHECK(e == 1796124030LL);

    CHECK(bkl_time_parse_qlts(NULL, &e) == -1);
    CHECK(bkl_time_parse_qlts("+QLTS: \"garbage\"", &e) == -1);
    CHECK(bkl_time_parse_qlts("+QLTS: \"80/01/01,00:00:00+00\"", &e) == -1);
    CHECK(bkl_time_parse_qlts("+QLTS: \"26/13/01,00:00:00+00\"", &e) == -1);
    CHECK(bkl_time_parse_cclk("+CCLK: \"26/12/01,24:00:00+00\"", &e) == -1);
    CHECK(bkl_time_parse_cclk("+CCLK: \"26/02/29,00:00:00+00\"", &e) == -1);
    CHECK(bkl_time_parse_qlts("+QLTS: \"26/12/01,11:20:30\"", &e) == -1);
    CHECK(bkl_time_parse_qlts("+QLTS: \"26/12/01,11:20:30+00\"", NULL) == -1);

    CHECK(bkl_time_format_cclk(1796124030LL, buf, sizeof(buf)) == 0);
    CHECK(strcmp(buf, "26/12/01,11:20:30+00") == 0);
    CHECK(bkl_time_format_cclk(1709164800LL, buf, sizeof(buf)) == 0);
    CHECK(strcmp(buf, "24/02/29,00:00:00+00") == 0);
    CHECK(bkl_time_format_cclk(0, buf, sizeof(buf)) == -1);
    CHECK(bkl_time_format_cclk(1796124030LL, buf, 5) == -1);
    CHECK(bkl_time_format_cclk(1796124030LL, NULL, sizeof(buf)) == -1);

    /* 有效窗口 [2020-01-01, 2050-01-01) */
    CHECK(bkl_time_is_valid(1796124030LL));
    CHECK(bkl_time_is_valid(BKL_TIME_MIN_VALID_S));
    CHECK(!bkl_time_is_valid(BKL_TIME_MIN_VALID_S - 1));
    CHECK(!bkl_time_is_valid(BKL_TIME_MAX_VALID_S));
    CHECK(!bkl_time_is_valid(BKL_TIME_MAX_VALID_S + 1));
    CHECK(!bkl_time_is_valid(0));
    CHECK(!bkl_time_is_valid(-1));
    CHECK(bkl_time_format_cclk(BKL_TIME_MAX_VALID_S, buf, sizeof(buf)) == -1);

    e = 0;
    CHECK(bkl_time_parse_qlts("+QLTS: \"2049/12/31,23:59:59+00\"", &e) == 0);
    CHECK(e == BKL_TIME_MAX_VALID_S - 1);
    CHECK(bkl_time_parse_qlts("+QLTS: \"2050/01/01,00:00:00+00\"", &e) == -1);

    /* EC800M 冷启动未同步 NITZ 时的默认/异常时钟必须全部拒收 */
    CHECK(bkl_time_parse_qlts("+QLTS: \"\"", &e) == -1);
    CHECK(bkl_time_parse_qlts("+QLTS: \"2070/01/01,00:00:11+32,0\"", &e) == -1);
    CHECK(bkl_time_parse_qlts("+QLTS: \"2070/01/01,00:15:14+32,0\"", &e) == -1);
    CHECK(bkl_time_parse_qlts("+QLTS: \"2080/01/01,00:00:05+32,0\"", &e) == -1);
    CHECK(bkl_time_parse_cclk("+CCLK: \"69/12/31,16:00:11+00\"", &e) == -1);
    CHECK(bkl_time_parse_cclk("+CCLK: \"70/01/01,00:00:11+32\"", &e) == -1);

    /* 预算必须给 GNSS 留出回退时间：前序源最多各占 1/3。 */
    uint32_t q = 0;
    uint32_t c = 0;
    uint32_t g = 0;
    bkl_time_split_budget(90000, &q, &c, &g);
    CHECK(q == 30000 && c == 30000 && g == 30000);
    bkl_time_split_budget(9000, &q, &c, &g);
    CHECK(q == 3000 && c == 3000 && g == 3000);
    bkl_time_split_budget(2, &q, &c, &g);
    CHECK(q == 0 && c == 0 && g == 2);
    bkl_time_split_budget(10000, NULL, NULL, NULL); /* 指针可空 */

    if (g_failures == 0) {
        printf("time parser tests passed\n");
        return 0;
    }
    fprintf(stderr, "失败 %d 项\n", g_failures);
    return 1;
}
