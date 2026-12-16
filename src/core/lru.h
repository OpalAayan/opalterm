#ifndef OPALTERM_CORE_LRU_H
#define OPALTERM_CORE_LRU_H

#include <stddef.h>
#include <stdint.h>

typedef struct LruCache LruCache;
typedef void (*LruFreeFn)(void *val);

/* Create an O(1) bounded LRU cache with positive capacity. */
LruCache *lru_create(size_t capacity, LruFreeFn free_fn);

/* Destroy the cache and invoke free_fn on all stored values. */
void lru_destroy(LruCache *lru);

/* Remove all entries from the cache and invoke free_fn on each value. */
void lru_clear(LruCache *lru);

/* Look up key and promote the entry to MRU. Returns NULL if absent. */
void *lru_get(LruCache *lru, uint64_t key);

/* Insert or replace key -> val and mark MRU, evicting LRU if at capacity. */
int lru_put(LruCache *lru, uint64_t key, void *val);

size_t lru_size(const LruCache *lru);
size_t lru_capacity(const LruCache *lru);

#endif /* OPALTERM_CORE_LRU_H */
