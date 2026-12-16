#ifndef OPALTERM_MUX_SCROLLBACK_H
#define OPALTERM_MUX_SCROLLBACK_H

#include <stddef.h>
#include <vterm.h>

typedef struct {
  int cols;
  VTermScreenCell *cells;
} ScrollbackLine;

typedef struct Scrollback Scrollback;

/* Create a bounded circular scrollback buffer with capacity lines. */
Scrollback *scrollback_create(size_t capacity);

/* Free all buffered lines and the scrollback ring itself. */
void scrollback_destroy(Scrollback *sb);

/* Drop all stored scrollback lines without freeing the ring container. */
void scrollback_clear(Scrollback *sb);

/* Push a new line at the bottom of scrollback, evicting the oldest if full. */
int scrollback_push(Scrollback *sb, int cols, const VTermScreenCell *cells);

/* Pop the newest scrollback line into out_cells (padding/truncating to cols).
 * Returns 1 if a line was popped, 0 if empty.
 */
int scrollback_pop(Scrollback *sb, int cols, VTermScreenCell *out_cells,
                   VTermColor def_fg, VTermColor def_bg);

/* Return stored line at age_from_bottom (0 = newest pushed), or NULL. */
const ScrollbackLine *scrollback_get_line(const Scrollback *sb,
                                          size_t age_from_bottom);

size_t scrollback_count(const Scrollback *sb);
size_t scrollback_capacity(const Scrollback *sb);

#endif /* OPALTERM_MUX_SCROLLBACK_H */
