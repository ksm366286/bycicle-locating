#include <stdio.h>
#include <string.h>

#include "at_parser.h"

static int g_failures = 0;

static int feed_string(bkl_at_line_acc_t *acc, const char *s, char *out, size_t cap)
{
    for (; *s != '\0'; s++) {
        int r = bkl_at_line_acc_feed(acc, *s, out, cap);
        if (r != 0) {
            return r;
        }
    }
    return 0;
}

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

int main(void)
{
    CHECK(bkl_at_classify_line("OK", "+QMTOPEN:") == BKL_AT_LINE_OK);
    CHECK(bkl_at_classify_line("  OK\r\n", "+QMTOPEN:") == BKL_AT_LINE_OK);
    CHECK(bkl_at_classify_line("ERROR", "+QMTOPEN:") == BKL_AT_LINE_ERROR);
    CHECK(bkl_at_classify_line("+CME ERROR: 516", "+QGPSLOC:") == BKL_AT_LINE_ERROR);
    CHECK(bkl_at_classify_line("+CMS ERROR: 500", NULL) == BKL_AT_LINE_ERROR);
    CHECK(bkl_at_classify_line("+QMTOPEN: 0,0", "+QMTOPEN:") == BKL_AT_LINE_URC);
    /* 模组重启的 RDY 必须按 URC 分发，否则会话失效不会被感知。 */
    CHECK(bkl_at_classify_line("RDY", NULL) == BKL_AT_LINE_URC);
    CHECK(bkl_at_classify_line("  RDY\r\n", NULL) == BKL_AT_LINE_URC);
    CHECK(bkl_at_is_rdy("RDY"));
    CHECK(bkl_at_is_rdy("  RDY\r\n"));
    CHECK(!bkl_at_is_rdy("READY"));
    CHECK(!bkl_at_is_rdy(NULL));
    CHECK(bkl_at_classify_line("+QMTRECV: 0,1,\"v1/device/x/cmd\",42", "+QMTOPEN:") ==
          BKL_AT_LINE_URC);
    CHECK(bkl_at_classify_line("AT+QMTOPEN=0,\"h\",8883", "+QMTOPEN:") == BKL_AT_LINE_OTHER);
    CHECK(bkl_at_classify_line("", "+QMTOPEN:") == BKL_AT_LINE_OTHER);
    CHECK(bkl_at_classify_line(NULL, "+QMTOPEN:") == BKL_AT_LINE_OTHER);

    bkl_at_line_acc_t acc;
    char line[64];
    int r;

    bkl_at_line_acc_reset(&acc);
    CHECK(feed_string(&acc, "OK\r\n", line, sizeof(line)) == 1);
    CHECK(strcmp(line, "OK") == 0);

    bkl_at_line_acc_reset(&acc);
    CHECK(feed_string(&acc, "+QGPSLOC: 312304000,1214737000", line, sizeof(line)) == 0);
    CHECK(feed_string(&acc, "\r\n", line, sizeof(line)) == 1);
    CHECK(strcmp(line, "+QGPSLOC: 312304000,1214737000") == 0);

    bkl_at_line_acc_reset(&acc);
    CHECK(feed_string(&acc, "\r\n", line, sizeof(line)) == 1);
    CHECK(strcmp(line, "") == 0);

    bkl_at_line_acc_reset(&acc);
    CHECK(feed_string(&acc, "OK\n", line, sizeof(line)) == 1);
    CHECK(strcmp(line, "OK") == 0);

    /* EC800M 常发 \r\r\n 或前导 \r，所有多余 CR 都必须剥掉。 */
    bkl_at_line_acc_reset(&acc);
    CHECK(feed_string(&acc, "RDY\r\r\n", line, sizeof(line)) == 1);
    CHECK(strcmp(line, "RDY") == 0);
    CHECK(feed_string(&acc, "\rOK\r\r\n", line, sizeof(line)) == 1);
    CHECK(strcmp(line, "OK") == 0);

    bkl_at_line_acc_reset(&acc);
    r = 0;
    for (int i = 0; i < 300; i++) {
        r = bkl_at_line_acc_feed(&acc, 'A', line, sizeof(line));
        CHECK(r == 0);
    }
    CHECK(bkl_at_line_acc_feed(&acc, '\n', line, sizeof(line)) == -1);
    CHECK(feed_string(&acc, "OK\r\n", line, sizeof(line)) == 1);
    CHECK(strcmp(line, "OK") == 0);

    bkl_at_line_acc_reset(&acc);
    CHECK(feed_string(&acc, "HELLO\r\n", line, 4) == -1);
    CHECK(feed_string(&acc, "OK\r\n", line, sizeof(line)) == 1);
    CHECK(strcmp(line, "OK") == 0);

    bkl_at_line_acc_reset(&acc);
    CHECK(feed_string(&acc, "PART", line, sizeof(line)) == 0);
    bkl_at_line_acc_reset(&acc);
    CHECK(feed_string(&acc, "OK\r\n", line, sizeof(line)) == 1);
    CHECK(strcmp(line, "OK") == 0);

    CHECK(bkl_at_line_acc_feed(NULL, 'O', line, sizeof(line)) == -1);
    CHECK(bkl_at_line_acc_feed(&acc, 'O', NULL, 0) == -1);
    bkl_at_line_acc_reset(NULL);

    bkl_at_cmd_state_t st;

    /* 数据行命中后，等终端 OK 才算完成（消费掉 trailing OK）。 */
    bkl_at_state_begin(&st, false);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_OTHER, false) == BKL_AT_ACTION_IGNORE);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_URC, true) == BKL_AT_ACTION_MATCH);
    CHECK(st.have_match);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_OK, false) == BKL_AT_ACTION_COMPLETE);
    CHECK(!st.pending);

    /* OK 先到、URC 后到的命令（QMTOPEN/QMTCONN）。 */
    bkl_at_state_begin(&st, false);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_OK, false) == BKL_AT_ACTION_IGNORE);
    CHECK(st.ok_seen);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_URC, true) == BKL_AT_ACTION_COMPLETE);
    CHECK(!st.pending);

    /* 同步查询（AT+QIACT?/AT+QLTS=2/AT+QFLST）：收到裸 OK 说明无数据，立刻结束。 */
    bkl_at_state_begin_sync(&st);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_OK, false) == BKL_AT_ACTION_NO_MATCH);
    CHECK(!st.pending);

    bkl_at_state_begin_sync(&st);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_URC, true) == BKL_AT_ACTION_MATCH);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_OK, false) == BKL_AT_ACTION_COMPLETE);
    CHECK(!st.pending);

    /* 只等 OK 的命令。 */
    bkl_at_state_begin(&st, true);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_OK, false) == BKL_AT_ACTION_COMPLETE);
    CHECK(!st.pending);

    bkl_at_state_begin(&st, true);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_ERROR, false) == BKL_AT_ACTION_ERROR);
    CHECK(!st.pending);

    /* 数据行后跟 ERROR：按失败处理。 */
    bkl_at_state_begin(&st, false);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_URC, true) == BKL_AT_ACTION_MATCH);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_ERROR, false) == BKL_AT_ACTION_ERROR);
    CHECK(!st.pending);

    /* 不相关的 URC 先分发，命令继续等待。 */
    bkl_at_state_begin(&st, false);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_URC, false) == BKL_AT_ACTION_URC);
    CHECK(st.pending);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_URC, true) == BKL_AT_ACTION_MATCH);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_OK, false) == BKL_AT_ACTION_COMPLETE);

    /* 完成后：URC 继续分发，OK 忽略。 */
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_URC, false) == BKL_AT_ACTION_URC);
    CHECK(bkl_at_state_step(&st, BKL_AT_LINE_OK, false) == BKL_AT_ACTION_IGNORE);
    CHECK(bkl_at_state_step(NULL, BKL_AT_LINE_OK, false) == BKL_AT_ACTION_IGNORE);

    if (g_failures == 0) {
        printf("AT parser tests passed\n");
        return 0;
    }
    fprintf(stderr, "失败 %d 项\n", g_failures);
    return 1;
}
