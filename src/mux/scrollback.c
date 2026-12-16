#include "mux/scrollback.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct Scrollback {
  ScrollbackLine *lines;
  size_t capacity;
  size_t head;  /* Index of oldest line */
  size_t count; /* Number of stored lines */
};

Scrollback *scrollback_create(size_t capacity) {
  if (capacity == 0)
    return NULL;

  Scrollback *sb = calloc(1, sizeof(*sb));
  if (!sb)
    return NULL;

  sb->lines = calloc(capacity, sizeof(*sb->lines));
  if (!sb->lines) {
    free(sb);
    return NULL;
  }
  sb->capacity = capacity;
  return sb;
}

void scrollback_clear(Scrollback *sb) {
  if (!sb)
    return;
  for (size_t i = 0; i < sb->count; i++) {
    size_t idx = (sb->head + i) % sb->capacity;
    free(sb->lines[idx].cells);
    sb->lines[idx].cells = NULL;
    sb->lines[idx].cols = 0;
  }
  sb->head = 0;
  sb->count = 0;
}

void scrollback_destroy(Scrollback *sb) {
  if (!sb)
    return;
  scrollback_clear(sb);
  free(sb->lines);
  free(sb);
}

int scrollback_push(Scrollback *sb, int cols, const VTermScreenCell *cells) {
  if (!sb)
    return -EINVAL;
  if (cols < 0)
    cols = 0;

  VTermScreenCell *copy = NULL;
  if (cols > 0) {
    if (!cells)
      return -EINVAL;
    copy = calloc((size_t)cols, sizeof(*copy));
    if (!copy)
      return -ENOMEM;
    memcpy(copy, cells, (size_t)cols * sizeof(*copy));
  }

  size_t write_idx;
  if (sb->count == sb->capacity) {
    write_idx = sb->head;
    free(sb->lines[write_idx].cells);
    sb->head = (sb->head + 1U) % sb->capacity;
  } else {
    write_idx = (sb->head + sb->count) % sb->capacity;
    sb->count++;
  }

  sb->lines[write_idx].cols = cols;
  sb->lines[write_idx].cells = copy;
  return 0;
}

int scrollback_pop(Scrollback *sb, int cols, VTermScreenCell *out_cells,
                   VTermColor def_fg, VTermColor def_bg) {
  if (!sb || sb->count == 0)
    return 0;
  if (cols < 0 || (cols > 0 && !out_cells))
    return -EINVAL;

  size_t newest_idx = (sb->head + sb->count - 1U) % sb->capacity;
  ScrollbackLine line = sb->lines[newest_idx];
  sb->lines[newest_idx].cells = NULL;
  sb->lines[newest_idx].cols = 0;
  sb->count--;

  int copy_cols = line.cols < cols ? line.cols : cols;
  if (copy_cols > 0 && line.cells)
    memcpy(out_cells, line.cells, (size_t)copy_cols * sizeof(*out_cells));

  for (int i = copy_cols; i < cols; i++) {
    memset(&out_cells[i], 0, sizeof(out_cells[i]));
    out_cells[i].width = 1;
    out_cells[i].fg = def_fg;
    out_cells[i].bg = def_bg;
  }

  free(line.cells);
  return 1;
}

const ScrollbackLine *scrollback_get_line(const Scrollback *sb,
                                          size_t age_from_bottom) {
  if (!sb || age_from_bottom >= sb->count)
    return NULL;
  size_t idx =
      (sb->head + sb->count - 1U - age_from_bottom) % sb->capacity;
  return &sb->lines[idx];
}

size_t scrollback_count(const Scrollback *sb) { return sb ? sb->count : 0; }

size_t scrollback_capacity(const Scrollback *sb) {
  return sb ? sb->capacity : 0;
}
