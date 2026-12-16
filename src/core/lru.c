#include "lru.h"

#include <errno.h>
#include <stdlib.h>

typedef struct LruNode {
  uint64_t key;
  void *val;
  struct LruNode *prev;
  struct LruNode *next;
  struct LruNode *hnext;
} LruNode;

struct LruCache {
  size_t capacity;
  size_t count;
  size_t bucket_mask;
  LruNode **buckets;
  LruNode *head; /* Most recently used */
  LruNode *tail; /* Least recently used */
  LruFreeFn free_fn;
};

static inline size_t lru_hash(uint64_t x) {
  x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
  x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
  x = x ^ (x >> 31);
  return (size_t)x;
}

static size_t next_pow2(size_t n) {
  size_t p = 16;
  while (p < n && p <= (SIZE_MAX / 2))
    p <<= 1;
  return p;
}

static void list_unlink(LruCache *lru, LruNode *node) {
  if (node->prev)
    node->prev->next = node->next;
  else
    lru->head = node->next;

  if (node->next)
    node->next->prev = node->prev;
  else
    lru->tail = node->prev;

  node->prev = NULL;
  node->next = NULL;
}

static void list_push_front(LruCache *lru, LruNode *node) {
  node->prev = NULL;
  node->next = lru->head;
  if (lru->head)
    lru->head->prev = node;
  else
    lru->tail = node;
  lru->head = node;
}

static void list_move_front(LruCache *lru, LruNode *node) {
  if (lru->head == node)
    return;
  list_unlink(lru, node);
  list_push_front(lru, node);
}

static LruNode *hash_find(const LruCache *lru, uint64_t key, size_t *out_idx) {
  size_t idx = lru_hash(key) & lru->bucket_mask;
  if (out_idx)
    *out_idx = idx;
  for (LruNode *n = lru->buckets[idx]; n; n = n->hnext) {
    if (n->key == key)
      return n;
  }
  return NULL;
}

static void hash_remove(LruCache *lru, LruNode *node) {
  size_t idx = lru_hash(node->key) & lru->bucket_mask;
  LruNode **pp = &lru->buckets[idx];
  while (*pp) {
    if (*pp == node) {
      *pp = node->hnext;
      node->hnext = NULL;
      return;
    }
    pp = &(*pp)->hnext;
  }
}

static void evict_tail(LruCache *lru) {
  LruNode *victim = lru->tail;
  if (!victim)
    return;
  hash_remove(lru, victim);
  list_unlink(lru, victim);
  lru->count--;
  if (lru->free_fn && victim->val)
    lru->free_fn(victim->val);
  free(victim);
}

LruCache *lru_create(size_t capacity, LruFreeFn free_fn) {
  if (capacity == 0)
    return NULL;

  LruCache *lru = calloc(1, sizeof(*lru));
  if (!lru)
    return NULL;

  size_t target_buckets = capacity <= (SIZE_MAX / 2) ? capacity * 2 : capacity;
  size_t nbuckets = next_pow2(target_buckets);
  lru->buckets = calloc(nbuckets, sizeof(*lru->buckets));
  if (!lru->buckets) {
    free(lru);
    return NULL;
  }

  lru->capacity = capacity;
  lru->bucket_mask = nbuckets - 1;
  lru->free_fn = free_fn;
  return lru;
}

void lru_clear(LruCache *lru) {
  if (!lru)
    return;
  LruNode *cur = lru->head;
  while (cur) {
    LruNode *next = cur->next;
    if (lru->free_fn && cur->val)
      lru->free_fn(cur->val);
    free(cur);
    cur = next;
  }
  for (size_t i = 0; i <= lru->bucket_mask; i++)
    lru->buckets[i] = NULL;
  lru->head = NULL;
  lru->tail = NULL;
  lru->count = 0;
}

void lru_destroy(LruCache *lru) {
  if (!lru)
    return;
  lru_clear(lru);
  free(lru->buckets);
  free(lru);
}

void *lru_get(LruCache *lru, uint64_t key) {
  if (!lru)
    return NULL;
  LruNode *node = hash_find(lru, key, NULL);
  if (!node)
    return NULL;
  list_move_front(lru, node);
  return node->val;
}

int lru_put(LruCache *lru, uint64_t key, void *val) {
  if (!lru)
    return -EINVAL;

  size_t idx = 0;
  LruNode *existing = hash_find(lru, key, &idx);
  if (existing) {
    if (existing->val != val && lru->free_fn && existing->val)
      lru->free_fn(existing->val);
    existing->val = val;
    list_move_front(lru, existing);
    return 0;
  }

  LruNode *node = malloc(sizeof(*node));
  if (!node)
    return -ENOMEM;

  if (lru->count >= lru->capacity)
    evict_tail(lru);

  node->key = key;
  node->val = val;
  node->prev = NULL;
  node->next = NULL;
  node->hnext = lru->buckets[idx];
  lru->buckets[idx] = node;
  list_push_front(lru, node);
  lru->count++;
  return 0;
}

size_t lru_size(const LruCache *lru) { return lru ? lru->count : 0; }

size_t lru_capacity(const LruCache *lru) { return lru ? lru->capacity : 0; }
