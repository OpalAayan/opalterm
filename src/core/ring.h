#ifndef OPALTERM_CORE_RING_H
#define OPALTERM_CORE_RING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
  uint8_t *buf;
  size_t cap;
  size_t max_cap;
  size_t head;
  size_t len;
} RingBuf;

int ring_init(RingBuf *r, size_t init_cap, size_t max_cap);
void ring_free(RingBuf *r);

static inline size_t ring_len(const RingBuf *r) { return r ? r->len : 0; }
static inline bool ring_is_empty(const RingBuf *r) {
  return !r || r->len == 0;
}

int ring_write(RingBuf *r, const void *data, size_t n);
void ring_peek(const RingBuf *r, const uint8_t **ptr, size_t *avail);
void ring_consume(RingBuf *r, size_t n);
void ring_clear(RingBuf *r);

#endif /* OPALTERM_CORE_RING_H */
