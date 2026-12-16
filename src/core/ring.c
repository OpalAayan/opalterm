#include "core/ring.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static size_t next_pow2(size_t v) {
  if (v < 64)
    return 64;
  size_t p = 1;
  while (p < v) {
    if (p > SIZE_MAX / 2)
      return v;
    p <<= 1;
  }
  return p;
}

int ring_init(RingBuf *r, size_t init_cap, size_t max_cap) {
  if (!r || max_cap == 0)
    return -EINVAL;

  memset(r, 0, sizeof(*r));
  if (init_cap > max_cap)
    init_cap = max_cap;

  size_t cap = next_pow2(init_cap);
  if (cap > max_cap)
    cap = max_cap;

  r->buf = malloc(cap);
  if (!r->buf)
    return -ENOMEM;

  r->cap = cap;
  r->max_cap = max_cap;
  return 0;
}

void ring_free(RingBuf *r) {
  if (!r)
    return;
  free(r->buf);
  memset(r, 0, sizeof(*r));
}

static int ring_grow(RingBuf *r, size_t needed_len) {
  size_t new_cap = r->cap ? r->cap : 64;
  while (new_cap < needed_len) {
    if (new_cap >= r->max_cap) {
      new_cap = r->max_cap;
      break;
    }
    if (new_cap > r->max_cap / 2)
      new_cap = r->max_cap;
    else
      new_cap *= 2;
  }
  if (new_cap < needed_len)
    return -ENOSPC;

  uint8_t *nb = malloc(new_cap);
  if (!nb)
    return -ENOMEM;

  if (r->len > 0) {
    size_t tail = (r->head + r->len <= r->cap) ? r->len : (r->cap - r->head);
    memcpy(nb, r->buf + r->head, tail);
    if (tail < r->len)
      memcpy(nb + tail, r->buf, r->len - tail);
  }

  free(r->buf);
  r->buf = nb;
  r->cap = new_cap;
  r->head = 0;
  return 0;
}

int ring_write(RingBuf *r, const void *data, size_t n) {
  if (!r || (!data && n > 0))
    return -EINVAL;
  if (n == 0)
    return 0;
  if (n > r->max_cap || r->len > r->max_cap - n)
    return -ENOSPC;

  size_t needed = r->len + n;
  if (needed > r->cap) {
    int err = ring_grow(r, needed);
    if (err < 0)
      return err;
  }

  size_t write_pos = (r->head + r->len) % r->cap;
  size_t first = (write_pos + n <= r->cap) ? n : (r->cap - write_pos);
  const uint8_t *src = (const uint8_t *)data;
  memcpy(r->buf + write_pos, src, first);
  if (first < n)
    memcpy(r->buf, src + first, n - first);

  r->len += n;
  return 0;
}

void ring_peek(const RingBuf *r, const uint8_t **ptr, size_t *avail) {
  if (!r || r->len == 0) {
    if (ptr)
      *ptr = NULL;
    if (avail)
      *avail = 0;
    return;
  }

  size_t contig = (r->head + r->len <= r->cap) ? r->len : (r->cap - r->head);
  if (ptr)
    *ptr = r->buf + r->head;
  if (avail)
    *avail = contig;
}

void ring_consume(RingBuf *r, size_t n) {
  if (!r || n == 0)
    return;
  if (n >= r->len) {
    r->head = 0;
    r->len = 0;
    return;
  }
  r->head = (r->head + n) % r->cap;
  r->len -= n;
}

void ring_clear(RingBuf *r) {
  if (!r)
    return;
  r->head = 0;
  r->len = 0;
}
