#include "core/ring.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static void test_basic_wrap_and_consume(void) {
  RingBuf r;
  assert(ring_init(&r, 64, 256) == 0);
  assert(ring_is_empty(&r));
  assert(ring_len(&r) == 0);

  const char *msg1 = "0123456789abcdef0123456789abcdef01234567";
  assert(ring_write(&r, msg1, 40) == 0);
  assert(ring_len(&r) == 40);

  const uint8_t *ptr = NULL;
  size_t avail = 0;
  ring_peek(&r, &ptr, &avail);
  assert(avail == 40);
  assert(memcmp(ptr, msg1, 40) == 0);
  ring_consume(&r, 30);
  assert(ring_len(&r) == 10);

  /* Write 50 more bytes so head+len wraps past cap=64 */
  char msg2[50];
  memset(msg2, 'X', sizeof(msg2));
  assert(ring_write(&r, msg2, sizeof(msg2)) == 0);
  assert(ring_len(&r) == 60);

  /* First peek returns contiguous tail from head(30) to cap(64) = 34 bytes */
  ring_peek(&r, &ptr, &avail);
  assert(avail == 34);
  assert(memcmp(ptr, msg1 + 30, 10) == 0);
  assert(memcmp(ptr + 10, msg2, 24) == 0);
  ring_consume(&r, avail);

  /* Second peek returns wrapped portion = 26 bytes */
  ring_peek(&r, &ptr, &avail);
  assert(avail == 26);
  assert(memcmp(ptr, msg2 + 24, 26) == 0);
  ring_consume(&r, avail);
  assert(ring_is_empty(&r));

  ring_free(&r);
}

static void test_grow_and_max_cap(void) {
  RingBuf r;
  assert(ring_init(&r, 64, 200) == 0);

  /* Advance head into the middle before growing */
  char a[50];
  memset(a, 'A', sizeof(a));
  assert(ring_write(&r, a, sizeof(a)) == 0);
  ring_consume(&r, 40);

  char b[180];
  for (size_t i = 0; i < sizeof(b); i++)
    b[i] = (char)('a' + (i % 26));
  assert(ring_write(&r, b, sizeof(b)) == 0);
  assert(ring_len(&r) == 190);

  /* Exceeding max_cap (200) returns -ENOSPC without corrupting state */
  char extra[11];
  memset(extra, 'Z', sizeof(extra));
  assert(ring_write(&r, extra, sizeof(extra)) == -ENOSPC);
  assert(ring_len(&r) == 190);

  /* Exact fill to 200 succeeds */
  assert(ring_write(&r, extra, 10) == 0);
  assert(ring_len(&r) == 200);

  /* Read all back and verify order */
  char out[200];
  size_t off = 0;
  while (!ring_is_empty(&r)) {
    const uint8_t *p = NULL;
    size_t av = 0;
    ring_peek(&r, &p, &av);
    memcpy(out + off, p, av);
    off += av;
    ring_consume(&r, av);
  }
  assert(off == 200);
  assert(memcmp(out, a + 40, 10) == 0);
  assert(memcmp(out + 10, b, 180) == 0);
  assert(memcmp(out + 190, extra, 10) == 0);

  ring_clear(&r);
  assert(ring_is_empty(&r));
  ring_free(&r);
}

int main(void) {
  test_basic_wrap_and_consume();
  test_grow_and_max_cap();
  printf("test_ring: PASS\n");
  return 0;
}
