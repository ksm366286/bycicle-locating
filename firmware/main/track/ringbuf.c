#include "ringbuf.h"

#include <string.h>

static uint32_t slot_offset(const bkl_ringbuf_t *rb, uint32_t slot)
{
    return slot * rb->record_size;
}

static int io_write(bkl_ringbuf_t *rb, uint32_t offset, const void *src, size_t len)
{
    if (rb->io.write == NULL) {
        return -1;
    }
    return rb->io.write(rb->io.ctx, offset, src, len);
}

static int io_read(const bkl_ringbuf_t *rb, uint32_t offset, void *dst, size_t len)
{
    if (rb->io.read == NULL) {
        return -1;
    }
    return rb->io.read(rb->io.ctx, offset, dst, len);
}

static void rb_lock(const bkl_ringbuf_t *rb)
{
    if (rb->io.lock != NULL) {
        rb->io.lock(rb->io.lock_ctx);
    }
}

static void rb_unlock(const bkl_ringbuf_t *rb)
{
    if (rb->io.unlock != NULL) {
        rb->io.unlock(rb->io.lock_ctx);
    }
}

int bkl_ringbuf_init(bkl_ringbuf_t *rb, const bkl_ringbuf_io_t *io, uint32_t record_size)
{
    if (rb == NULL || io == NULL || record_size < sizeof(bkl_point_t) ||
        io->capacity < record_size) {
        return -1;
    }
    if (io->capacity % record_size != 0) {
        return -1;
    }

    memset(rb, 0, sizeof(*rb));
    rb->io = *io;
    rb->record_size = record_size;
    rb->slots = io->capacity / record_size;
    rb->head = 0;
    rb->tail = 0;
    rb->count = 0;
    rb->dropped = 0;
    return 0;
}

int bkl_ringbuf_restore(bkl_ringbuf_t *rb, uint32_t head, uint32_t tail,
                        uint32_t count, uint32_t dropped)
{
    if (rb == NULL || rb->slots == 0) {
        return -1;
    }
    rb_lock(rb);
    bool consistent = head < rb->slots && tail < rb->slots && count <= rb->slots &&
                      ((tail + count) % rb->slots == head);
    if (!consistent) {
        /* 元数据损坏：宁可当空缓冲，也不要读到随机内容 */
        rb->head = 0;
        rb->tail = 0;
        rb->count = 0;
        rb_unlock(rb);
        return -1;
    }
    rb->head = head;
    rb->tail = tail;
    rb->count = count;
    rb->dropped = dropped;
    rb_unlock(rb);
    return 0;
}

int bkl_ringbuf_push(bkl_ringbuf_t *rb, const bkl_point_t *point)
{
    if (rb == NULL || point == NULL || rb->slots == 0) {
        return -1;
    }

    rb_lock(rb);

    /* 先落数据，再移动 head/tail —— 写失败时保留原队列与计数不变。 */
    if (io_write(rb, slot_offset(rb, rb->head), point, sizeof(*point)) != 0) {
        rb_unlock(rb);
        return -1;
    }

    /* 满则丢最旧：旧点价值低于新点（protocol.md §8） */
    if (rb->count == rb->slots) {
        rb->tail = (rb->tail + 1) % rb->slots;
        rb->dropped++;
    } else {
        rb->count++;
    }
    rb->head = (rb->head + 1) % rb->slots;
    rb_unlock(rb);
    return 0;
}

int bkl_ringbuf_peek(const bkl_ringbuf_t *rb, uint32_t index, bkl_point_t *out)
{
    if (rb == NULL || out == NULL) {
        return -1;
    }
    rb_lock(rb);
    int rc = -1;
    if (index < rb->count) {
        uint32_t slot = (rb->tail + index) % rb->slots;
        rc = io_read(rb, slot_offset(rb, slot), out, sizeof(*out));
    }
    rb_unlock(rb);
    return rc;
}

int bkl_ringbuf_snapshot_ex(bkl_ringbuf_t *rb, uint32_t index, bkl_point_t *out,
                            uint32_t n, uint32_t *dropped)
{
    if (rb == NULL || out == NULL || rb->slots == 0) {
        return -1;
    }
    rb_lock(rb);
    uint32_t avail = index < rb->count ? rb->count - index : 0;
    uint32_t take = n < avail ? n : avail;
    for (uint32_t i = 0; i < take; i++) {
        uint32_t slot = (rb->tail + index + i) % rb->slots;
        if (io_read(rb, slot_offset(rb, slot), &out[i], sizeof(out[i])) != 0) {
            rb_unlock(rb);
            return -1;
        }
    }
    if (dropped != NULL) {
        *dropped = rb->dropped;
    }
    rb_unlock(rb);
    return (int)take;
}

int bkl_ringbuf_snapshot(bkl_ringbuf_t *rb, uint32_t index, bkl_point_t *out, uint32_t n)
{
    return bkl_ringbuf_snapshot_ex(rb, index, out, n, NULL);
}

int bkl_ringbuf_commit(bkl_ringbuf_t *rb, uint32_t n)
{
    if (rb == NULL) {
        return -1;
    }
    rb_lock(rb);
    if (n > rb->count) {
        n = rb->count;
    }
    rb->tail = (rb->tail + n) % rb->slots;
    rb->count -= n;
    rb_unlock(rb);
    return 0;
}

int bkl_ringbuf_commit_until(bkl_ringbuf_t *rb, uint32_t last_seq)
{
    if (rb == NULL) {
        return -1;
    }
    rb_lock(rb);
    int rc = 0;
    while (rb->count > 0) {
        bkl_point_t p;
        if (io_read(rb, slot_offset(rb, rb->tail), &p, sizeof(p)) != 0) {
            rc = -1;
            break;
        }
        /* 用有符号差比较，兼容 seq 回绕；队头已是新点就停。 */
        if ((int32_t)(p.seq - last_seq) > 0) {
            break;
        }
        rb->tail = (rb->tail + 1) % rb->slots;
        rb->count--;
    }
    rb_unlock(rb);
    return rc;
}

uint32_t bkl_ringbuf_count(const bkl_ringbuf_t *rb)
{
    if (rb == NULL) {
        return 0;
    }
    rb_lock(rb);
    uint32_t v = rb->count;
    rb_unlock(rb);
    return v;
}

uint32_t bkl_ringbuf_dropped(const bkl_ringbuf_t *rb)
{
    if (rb == NULL) {
        return 0;
    }
    rb_lock(rb);
    uint32_t v = rb->dropped;
    rb_unlock(rb);
    return v;
}

void bkl_ringbuf_stats(const bkl_ringbuf_t *rb, uint32_t *count, uint32_t *dropped)
{
    if (rb == NULL) {
        if (count != NULL) {
            *count = 0;
        }
        if (dropped != NULL) {
            *dropped = 0;
        }
        return;
    }
    rb_lock(rb);
    if (count != NULL) {
        *count = rb->count;
    }
    if (dropped != NULL) {
        *dropped = rb->dropped;
    }
    rb_unlock(rb);
}

uint32_t bkl_ringbuf_head(const bkl_ringbuf_t *rb)
{
    if (rb == NULL) {
        return 0;
    }
    rb_lock(rb);
    uint32_t v = rb->head;
    rb_unlock(rb);
    return v;
}

uint32_t bkl_ringbuf_tail(const bkl_ringbuf_t *rb)
{
    if (rb == NULL) {
        return 0;
    }
    rb_lock(rb);
    uint32_t v = rb->tail;
    rb_unlock(rb);
    return v;
}
