#include "mux/layout.h"

#include <assert.h>
#include <stdio.h>

static int id_a = 1, id_b = 2, id_c = 3, id_d = 4;

int main(void) {
  LayoutNode *root = layout_create_leaf(&id_a);
  assert(root != NULL);
  assert(layout_leaf_count(root) == 1);

  /* Split root vertically -> A (left) | B (right) */
  LayoutNode *nb = layout_split(&root, root, LAYOUT_SPLIT_V, &id_b);
  assert(nb != NULL);
  LayoutNode *na = layout_first_leaf(root);
  assert(na && na->pane == &id_a);
  assert(layout_leaf_count(root) == 2);

  /* Split B horizontally -> B (top-right) / C (bot-right) */
  LayoutNode *nc = layout_split(&root, nb, LAYOUT_SPLIT_H, &id_c);
  assert(nc != NULL);
  /* Split A horizontally -> A (top-left) / D (bot-left) */
  LayoutNode *nd = layout_split(&root, na, LAYOUT_SPLIT_H, &id_d);
  assert(nd != NULL);
  assert(layout_leaf_count(root) == 4);

  LayoutRect area = {0, 0, 80, 24};
  layout_compute(root, area);

  assert(na->rect.col == 0 && na->rect.row == 0 && na->rect.cols == 40 &&
         na->rect.rows == 12);
  assert(nd->rect.col == 0 && nd->rect.row == 12 && nd->rect.cols == 40 &&
         nd->rect.rows == 12);
  assert(nb->rect.col == 40 && nb->rect.row == 0 && nb->rect.cols == 40 &&
         nb->rect.rows == 12);
  assert(nc->rect.col == 40 && nc->rect.row == 12 && nc->rect.cols == 40 &&
         nc->rect.rows == 12);

  /* Neighbor navigation in 2x2 grid */
  assert(layout_find_neighbor(root, na, MUX_DIR_RIGHT) == nb);
  assert(layout_find_neighbor(root, na, MUX_DIR_DOWN) == nd);
  assert(layout_find_neighbor(root, na, MUX_DIR_LEFT) == NULL);
  assert(layout_find_neighbor(root, nc, MUX_DIR_LEFT) == nd);
  assert(layout_find_neighbor(root, nc, MUX_DIR_UP) == nb);

  /* Resize A right and down, verify clamping and recompute */
  assert(layout_resize_pane(na, MUX_DIR_RIGHT, 0.1f) == 0);
  assert(layout_resize_pane(na, MUX_DIR_DOWN, 0.1f) == 0);
  layout_compute(root, area);
  assert(na->rect.cols == 48 && nb->rect.col == 48 && nb->rect.cols == 32);
  assert(na->rect.rows == 14 && nd->rect.row == 14 && nd->rect.rows == 10);

  /* Clamp extreme ratio */
  for (int i = 0; i < 20; i++)
    layout_resize_pane(na, MUX_DIR_RIGHT, 0.1f);
  layout_compute(root, area);
  assert(na->rect.cols <= 68 && nb->rect.cols >= 12);

  /* Remove D -> A expands vertically to full height */
  LayoutNode *surv = layout_remove(&root, nd);
  assert(surv == na);
  assert(layout_leaf_count(root) == 3);
  layout_compute(root, area);
  assert(na->rect.rows == 24);

  /* Destroy remaining nodes cleanly */
  layout_destroy(root, NULL, NULL);

  printf("test_layout: PASS\n");
  return 0;
}
