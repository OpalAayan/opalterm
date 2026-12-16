#include "core/lru.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static int g_freed_sum = 0;
static int g_freed_count = 0;

static void track_free(void *ptr) {
  int *v = ptr;
  if (v) {
    g_freed_sum += *v;
    g_freed_count++;
    free(v);
  }
}

static int *make_int(int v) {
  int *p = malloc(sizeof(*p));
  assert(p != NULL);
  *p = v;
  return p;
}

int main(void) {
  assert(lru_create(0, track_free) == NULL);

  LruCache *lru = lru_create(3, track_free);
  assert(lru != NULL);
  assert(lru_capacity(lru) == 3);
  assert(lru_size(lru) == 0);

  assert(lru_put(lru, 1, make_int(10)) == 0);
  assert(lru_put(lru, 2, make_int(20)) == 0);
  assert(lru_put(lru, 3, make_int(30)) == 0);
  assert(lru_size(lru) == 3);

  /* Promote key 1 to MRU; key 2 becomes LRU. */
  int *got1 = lru_get(lru, 1);
  assert(got1 && *got1 == 10);

  /* Insert key 4 -> evicts key 2 (value 20). */
  assert(lru_put(lru, 4, make_int(40)) == 0);
  assert(lru_size(lru) == 3);
  assert(g_freed_count == 1 && g_freed_sum == 20);
  assert(lru_get(lru, 2) == NULL);
  assert(lru_get(lru, 1) != NULL);
  assert(lru_get(lru, 3) != NULL);
  assert(lru_get(lru, 4) != NULL);

  /* Overwrite key 3 -> frees old 30 and keeps size 3. */
  assert(lru_put(lru, 3, make_int(300)) == 0);
  assert(lru_size(lru) == 3);
  assert(g_freed_count == 2 && g_freed_sum == 50);
  int *got3 = lru_get(lru, 3);
  assert(got3 && *got3 == 300);

  /* Clear frees 10, 40, 300 -> total freed_sum = 400. */
  lru_clear(lru);
  assert(lru_size(lru) == 0);
  assert(g_freed_count == 5 && g_freed_sum == 400);

  /* Cache stays usable after clear. */
  assert(lru_put(lru, 99, make_int(99)) == 0);
  assert(lru_size(lru) == 1);

  lru_destroy(lru);
  assert(g_freed_count == 6 && g_freed_sum == 499);

  printf("test_lru: PASS\n");
  return 0;
}
