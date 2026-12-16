#include "mux/layout.h"

#include <errno.h>
#include <stdlib.h>

LayoutNode *layout_create_leaf(void *pane) {
  LayoutNode *n = calloc(1, sizeof(*n));
  if (!n)
    return NULL;
  n->kind = LAYOUT_LEAF;
  n->ratio = 0.5f;
  n->pane = pane;
  return n;
}

void layout_destroy(LayoutNode *node, void (*free_pane)(void *pane, void *ud),
                    void *ud) {
  if (!node)
    return;
  layout_destroy(node->first, free_pane, ud);
  layout_destroy(node->second, free_pane, ud);
  if (node->kind == LAYOUT_LEAF && free_pane && node->pane)
    free_pane(node->pane, ud);
  free(node);
}

LayoutNode *layout_split(LayoutNode **root, LayoutNode *leaf,
                         LayoutKind split_kind, void *new_pane) {
  if (!root || !leaf || leaf->kind != LAYOUT_LEAF || split_kind == LAYOUT_LEAF)
    return NULL;

  LayoutNode *split = calloc(1, sizeof(*split));
  LayoutNode *second = layout_create_leaf(new_pane);
  if (!split || !second) {
    free(split);
    free(second);
    return NULL;
  }

  LayoutNode *parent = leaf->parent;
  split->kind = split_kind;
  split->ratio = 0.5f;
  split->parent = parent;
  split->first = leaf;
  split->second = second;

  leaf->parent = split;
  second->parent = split;

  if (!parent) {
    *root = split;
  } else if (parent->first == leaf) {
    parent->first = split;
  } else {
    parent->second = split;
  }

  return second;
}

LayoutNode *layout_first_leaf(LayoutNode *node) {
  while (node && node->kind != LAYOUT_LEAF)
    node = node->first;
  return node;
}

LayoutNode *layout_remove(LayoutNode **root, LayoutNode *leaf) {
  if (!root || !*root || !leaf)
    return NULL;

  if (!leaf->parent) {
    if (*root == leaf)
      *root = NULL;
    free(leaf);
    return NULL;
  }

  LayoutNode *parent = leaf->parent;
  LayoutNode *sibling =
      (parent->first == leaf) ? parent->second : parent->first;
  LayoutNode *grandparent = parent->parent;

  if (sibling)
    sibling->parent = grandparent;

  if (!grandparent) {
    *root = sibling;
  } else if (grandparent->first == parent) {
    grandparent->first = sibling;
  } else {
    grandparent->second = sibling;
  }

  free(leaf);
  free(parent);
  return layout_first_leaf(sibling);
}

void layout_compute(LayoutNode *node, LayoutRect area) {
  if (!node)
    return;
  node->rect = area;

  if (node->kind == LAYOUT_LEAF)
    return;

  if (node->kind == LAYOUT_SPLIT_V) {
    int first_cols = (int)((float)area.cols * node->ratio);
    if (area.cols >= 4) {
      if (first_cols < 2)
        first_cols = 2;
      if (first_cols > area.cols - 2)
        first_cols = area.cols - 2;
    } else if (area.cols >= 2) {
      if (first_cols < 1)
        first_cols = 1;
      if (first_cols > area.cols - 1)
        first_cols = area.cols - 1;
    } else {
      first_cols = area.cols;
    }

    LayoutRect r1 = {area.col, area.row, first_cols, area.rows};
    LayoutRect r2 = {area.col + first_cols, area.row, area.cols - first_cols,
                     area.rows};
    layout_compute(node->first, r1);
    layout_compute(node->second, r2);
  } else {
    int first_rows = (int)((float)area.rows * node->ratio);
    if (area.rows >= 4) {
      if (first_rows < 2)
        first_rows = 2;
      if (first_rows > area.rows - 2)
        first_rows = area.rows - 2;
    } else if (area.rows >= 2) {
      if (first_rows < 1)
        first_rows = 1;
      if (first_rows > area.rows - 1)
        first_rows = area.rows - 1;
    } else {
      first_rows = area.rows;
    }

    LayoutRect r1 = {area.col, area.row, area.cols, first_rows};
    LayoutRect r2 = {area.col, area.row + first_rows, area.cols,
                     area.rows - first_rows};
    layout_compute(node->first, r1);
    layout_compute(node->second, r2);
  }
}

int layout_resize_pane(LayoutNode *leaf, MuxDir dir, float delta) {
  if (!leaf)
    return -EINVAL;

  LayoutKind target_kind =
      (dir == MUX_DIR_LEFT || dir == MUX_DIR_RIGHT) ? LAYOUT_SPLIT_V
                                                    : LAYOUT_SPLIT_H;
  float sign = (dir == MUX_DIR_RIGHT || dir == MUX_DIR_DOWN) ? 1.0f : -1.0f;

  for (LayoutNode *p = leaf->parent; p != NULL; p = p->parent) {
    if (p->kind == target_kind) {
      float next = p->ratio + sign * delta;
      if (next < 0.15f)
        next = 0.15f;
      if (next > 0.85f)
        next = 0.85f;
      p->ratio = next;
      return 0;
    }
  }
  return -ENOENT;
}

typedef struct {
  const LayoutNode *cur;
  MuxDir dir;
  LayoutNode *best;
  int best_overlap;
  int best_dist;
} NeighborSearch;

static void check_neighbor(LayoutNode *cand, void *ud) {
  NeighborSearch *s = ud;
  if (cand == s->cur)
    return;

  const LayoutRect *a = &s->cur->rect;
  const LayoutRect *b = &cand->rect;
  int overlap = 0;
  int dist = 0;

  if (s->dir == MUX_DIR_LEFT || s->dir == MUX_DIR_RIGHT) {
    if (s->dir == MUX_DIR_LEFT && b->col + b->cols != a->col)
      return;
    if (s->dir == MUX_DIR_RIGHT && b->col != a->col + a->cols)
      return;
    int top = a->row > b->row ? a->row : b->row;
    int bot = (a->row + a->rows) < (b->row + b->rows) ? (a->row + a->rows)
                                                     : (b->row + b->rows);
    overlap = bot - top;
    int ca = a->row * 2 + a->rows;
    int cb = b->row * 2 + b->rows;
    dist = ca > cb ? (ca - cb) : (cb - ca);
  } else {
    if (s->dir == MUX_DIR_UP && b->row + b->rows != a->row)
      return;
    if (s->dir == MUX_DIR_DOWN && b->row != a->row + a->rows)
      return;
    int left = a->col > b->col ? a->col : b->col;
    int right = (a->col + a->cols) < (b->col + b->cols) ? (a->col + a->cols)
                                                        : (b->col + b->cols);
    overlap = right - left;
    int ca = a->col * 2 + a->cols;
    int cb = b->col * 2 + b->cols;
    dist = ca > cb ? (ca - cb) : (cb - ca);
  }

  if (overlap <= 0)
    return;
  if (!s->best || overlap > s->best_overlap ||
      (overlap == s->best_overlap && dist < s->best_dist)) {
    s->best = cand;
    s->best_overlap = overlap;
    s->best_dist = dist;
  }
}

LayoutNode *layout_find_neighbor(LayoutNode *root, const LayoutNode *cur,
                                 MuxDir dir) {
  if (!root || !cur)
    return NULL;
  NeighborSearch s = {
      .cur = cur,
      .dir = dir,
      .best = NULL,
      .best_overlap = 0,
      .best_dist = 0,
  };
  layout_foreach_leaf(root, check_neighbor, &s);
  return s.best;
}

size_t layout_leaf_count(const LayoutNode *root) {
  if (!root)
    return 0;
  if (root->kind == LAYOUT_LEAF)
    return 1;
  return layout_leaf_count(root->first) + layout_leaf_count(root->second);
}

void layout_foreach_leaf(LayoutNode *node,
                         void (*cb)(LayoutNode *leaf, void *ud), void *ud) {
  if (!node || !cb)
    return;
  if (node->kind == LAYOUT_LEAF) {
    cb(node, ud);
    return;
  }
  layout_foreach_leaf(node->first, cb, ud);
  layout_foreach_leaf(node->second, cb, ud);
}

void layout_foreach_split(const LayoutNode *node,
                          void (*cb)(const LayoutNode *split, void *ud),
                          void *ud) {
  if (!node || !cb || node->kind == LAYOUT_LEAF)
    return;
  cb(node, ud);
  layout_foreach_split(node->first, cb, ud);
  layout_foreach_split(node->second, cb, ud);
}
