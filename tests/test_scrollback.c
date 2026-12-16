#include "mux/scrollback.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void make_line(VTermScreenCell *cells, int cols, uint32_t first_cp) {
  for (int i = 0; i < cols; i++) {
    memset(&cells[i], 0, sizeof(cells[i]));
    cells[i].chars[0] = first_cp + (uint32_t)i;
    cells[i].width = 1;
  }
}

int main(void) {
  assert(scrollback_create(0) == NULL);

  Scrollback *sb = scrollback_create(3);
  assert(sb != NULL);
  assert(scrollback_capacity(sb) == 3);
  assert(scrollback_count(sb) == 0);

  VTermScreenCell row[4];
  make_line(row, 4, 'A');
  assert(scrollback_push(sb, 4, row) == 0);
  make_line(row, 4, 'B');
  assert(scrollback_push(sb, 4, row) == 0);
  make_line(row, 4, 'C');
  assert(scrollback_push(sb, 4, row) == 0);
  assert(scrollback_count(sb) == 3);

  /* Pushing 4th line evicts oldest ('A') cleanly. */
  make_line(row, 3, 'D');
  assert(scrollback_push(sb, 3, row) == 0);
  assert(scrollback_count(sb) == 3);

  const ScrollbackLine *l0 = scrollback_get_line(sb, 0);
  const ScrollbackLine *l1 = scrollback_get_line(sb, 1);
  const ScrollbackLine *l2 = scrollback_get_line(sb, 2);
  assert(l0 && l0->cols == 3 && l0->cells[0].chars[0] == 'D');
  assert(l1 && l1->cols == 4 && l1->cells[0].chars[0] == 'C');
  assert(l2 && l2->cols == 4 && l2->cells[0].chars[0] == 'B');
  assert(scrollback_get_line(sb, 3) == NULL);

  /* Pop newer 3-col line into 5-col buffer -> pads columns 3..4 with defaults. */
  VTermColor def_fg, def_bg;
  vterm_color_rgb(&def_fg, 200, 210, 220);
  vterm_color_rgb(&def_bg, 10, 20, 30);

  VTermScreenCell out[5];
  assert(scrollback_pop(sb, 5, out, def_fg, def_bg) == 1);
  assert(out[0].chars[0] == 'D' && out[2].chars[0] == 'F');
  assert(out[3].chars[0] == 0 && out[3].width == 1);
  assert(out[4].fg.rgb.red == 200 && out[4].bg.rgb.blue == 30);
  assert(scrollback_count(sb) == 2);

  /* Pop into narrower buffer -> truncates safely. */
  VTermScreenCell narrow[2];
  assert(scrollback_pop(sb, 2, narrow, def_fg, def_bg) == 1);
  assert(narrow[0].chars[0] == 'C' && narrow[1].chars[0] == 'D');
  assert(scrollback_count(sb) == 1);

  scrollback_clear(sb);
  assert(scrollback_count(sb) == 0);
  assert(scrollback_pop(sb, 2, narrow, def_fg, def_bg) == 0);

  scrollback_destroy(sb);
  printf("test_scrollback: PASS\n");
  return 0;
}
