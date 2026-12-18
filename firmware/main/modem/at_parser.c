#include "at_parser.h"

#include <string.h>

static const char *skip_ws(const char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    return s;
}

static size_t trimmed_len(const char *s)
{
    size_t len = strlen(s);
    while (len > 0) {
        char c = s[len - 1];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            break;
        }
        len--;
    }
    return len;
}

void bkl_at_line_acc_reset(bkl_at_line_acc_t *acc)
{
    if (acc == NULL) {
        return;
    }
    acc->len = 0;
    acc->overflow = false;
}

int bkl_at_line_acc_feed(bkl_at_line_acc_t *acc, char c, char *out, size_t out_cap)
{
    if (acc == NULL || out == NULL || out_cap == 0) {
        return -1;
    }

    if (c == '\n') {
        size_t len = acc->len;
        bool overflow = acc->overflow;
        acc->len = 0;
        acc->overflow = false;
        if (overflow || len >= out_cap) {
            return -1;
        }
        memcpy(out, acc->buf, len);
        out[len] = '\0';
        /* Quectel 模组常输出 \r\r\n，剥掉所有尾部 \r，避免影响 RDY/OK 精确匹配。 */
        while (len > 0 && out[len - 1] == '\r') {
            out[--len] = '\0';
        }
        return 1;
    }

    if (acc->overflow) {
        return 0;
    }
    if (acc->len == 0 && c == '\r') {
        return 0;
    }
    if (acc->len + 1 >= sizeof(acc->buf)) {
        acc->overflow = true;
        return 0;
    }
    acc->buf[acc->len++] = c;
    return 0;
}

void bkl_at_state_begin(bkl_at_cmd_state_t *st, bool expect_ok)
{
    if (st == NULL) {
        return;
    }
    st->pending = true;
    st->expect_ok = expect_ok;
    st->allow_urc_after_ok = !expect_ok;
    st->have_match = false;
    st->ok_seen = false;
}

void bkl_at_state_begin_sync(bkl_at_cmd_state_t *st)
{
    if (st == NULL) {
        return;
    }
    st->pending = true;
    st->expect_ok = false;
    st->allow_urc_after_ok = false;
    st->have_match = false;
    st->ok_seen = false;
}

bkl_at_action_t bkl_at_state_step(bkl_at_cmd_state_t *st, bkl_at_line_kind_t kind,
                                  bool matches_prefix)
{
    if (st == NULL) {
        return BKL_AT_ACTION_IGNORE;
    }
    if (!st->pending) {
        return kind == BKL_AT_LINE_URC ? BKL_AT_ACTION_URC : BKL_AT_ACTION_IGNORE;
    }

    if (kind == BKL_AT_LINE_ERROR) {
        st->pending = false;
        return BKL_AT_ACTION_ERROR;
    }

    if (matches_prefix && kind != BKL_AT_LINE_OK) {
        st->have_match = true;
        if (st->ok_seen) {
            st->pending = false;
            return BKL_AT_ACTION_COMPLETE;
        }
        return BKL_AT_ACTION_MATCH;
    }

    if (kind == BKL_AT_LINE_OK) {
        if (st->expect_ok || st->have_match) {
            st->pending = false;
            return BKL_AT_ACTION_COMPLETE;
        }
        if (!st->allow_urc_after_ok) {
            st->pending = false;
            return BKL_AT_ACTION_NO_MATCH;
        }
        st->ok_seen = true;
        return BKL_AT_ACTION_IGNORE;
    }

    if (kind == BKL_AT_LINE_URC) {
        return BKL_AT_ACTION_URC;
    }
    return BKL_AT_ACTION_IGNORE;
}

bool bkl_at_is_rdy(const char *line)
{
    if (line == NULL) {
        return false;
    }
    const char *s = skip_ws(line);
    return trimmed_len(s) == 3 && strncmp(s, "RDY", 3) == 0;
}

bkl_at_line_kind_t bkl_at_classify_line(const char *line, const char *expect_prefix)
{
    if (line == NULL) {
        return BKL_AT_LINE_OTHER;
    }
    const char *s = skip_ws(line);
    size_t len = trimmed_len(s);

    if (len == 2 && strncmp(s, "OK", 2) == 0) {
        return BKL_AT_LINE_OK;
    }
    if (len == 5 && strncmp(s, "ERROR", 5) == 0) {
        return BKL_AT_LINE_ERROR;
    }
    if (len >= 10 &&
        (strncmp(s, "+CME ERROR", 10) == 0 || strncmp(s, "+CMS ERROR", 10) == 0)) {
        return BKL_AT_LINE_ERROR;
    }
    /* 模组重启会输出 RDY；必须按 URC 分发，用于清除会话/在线状态。 */
    if (len == 3 && strncmp(s, "RDY", 3) == 0) {
        return BKL_AT_LINE_URC;
    }
    if (len > 0 && s[0] == '+') {
        /* 匹配响应与其它 URC 都由上层按 expect_prefix 决定是否消费。 */
        (void)expect_prefix;
        return BKL_AT_LINE_URC;
    }
    return BKL_AT_LINE_OTHER;
}
