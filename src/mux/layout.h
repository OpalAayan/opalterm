#ifndef OPALTERM_MUX_LAYOUT_H
#define OPALTERM_MUX_LAYOUT_H

#include <stddef.h>

typedef enum {
  LAYOUT_LEAF = 0,
  LAYOUT_SPLIT_V,
  LAYOUT_SPLIT_H,
} LayoutKind;

typedef enum {
  MUX_DIR_LEFT = 0,
  MUX_DIR_RIGHT,
  MUX_DIR_UP,
  MUX_DIR_DOWN,
} MuxDir;

typedef struct {
  int col;
  int row;
  int cols;
  int rows;
} LayoutRect;

typedef struct LayoutNode {
  LayoutKind kind;
  struct LayoutNode *parent;
  struct LayoutNode *first;
  struct LayoutNode *second;
  float ratio;
  LayoutRect rect;
  void *pane;
} LayoutNode;

/* Create a new leaf node owning an opaque pane pointer. */
LayoutNode *layout_create_leaf(void *pane);

/* Recursively destroy tree, invoking free_pane on each leaf's pane if set. */
void layout_destroy(LayoutNode *node, void (*free_pane)(void *pane, void *ud),
                    void *ud);

/* Split leaf in-place into split_kind (first=leaf, second=new_leaf), returning
 * the newly created leaf owning new_pane, or NULL on error.
 */
LayoutNode *layout_split(LayoutNode **root, LayoutNode *leaf,
                         LayoutKind split_kind, void *new_pane);

/* Remove leaf from *root and promote its sibling. Returns the first leaf of
 * the promoted sibling subtree, or NULL if the tree became empty.
 */
LayoutNode *layout_remove(LayoutNode **root, LayoutNode *leaf);

/* Recursively compute integer cell rectangles inside area. */
void layout_compute(LayoutNode *node, LayoutRect area);

/* Adjust nearest matching ancestor split ratio toward dir by delta. */
int layout_resize_pane(LayoutNode *leaf, MuxDir dir, float delta);

/* Find adjacent leaf touching cur's edge in dir with maximum span overlap. */
LayoutNode *layout_find_neighbor(LayoutNode *root, const LayoutNode *cur,
                                 MuxDir dir);

size_t layout_leaf_count(const LayoutNode *root);
LayoutNode *layout_first_leaf(LayoutNode *node);

void layout_foreach_leaf(LayoutNode *node,
                         void (*cb)(LayoutNode *leaf, void *ud), void *ud);
void layout_foreach_split(const LayoutNode *node,
                          void (*cb)(const LayoutNode *split, void *ud),
                          void *ud);

#endif /* OPALTERM_MUX_LAYOUT_H */
