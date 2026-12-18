#ifndef OPALTERM_MUX_MUX_H
#define OPALTERM_MUX_MUX_H

#include "app.h"
#include "core/eloop.h"
#include "input/input.h"
#include "mux/layout.h"
#include "mux/scrollback.h"
#include "sys/pty.h"
#include "video/sixel.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <vterm.h>

typedef struct Mux Mux;
typedef struct Tab Tab;
typedef struct Pane Pane;

typedef void (*mux_empty_cb)(void *userdata);

typedef struct {
  uint64_t id;
  SixelImage *img;
  int anchor_line;
  int anchor_col;
  bool altscreen;
  bool just_added;
} PaneSixel;

typedef struct {
  bool active;
  bool selecting;
  int cursor_line; /* < 0 inside scrollback, >= 0 on live screen */
  int cursor_col;
  int anchor_line;
  int anchor_col;
  bool search_input;
  bool search_forward;
  char search_query[64];
  size_t search_len;
  bool search_no_match;
} PaneCopyMode;

typedef struct {
  bool active;
  int anchor_line;
  int anchor_col;
  int end_line;
  int end_col;
} PaneMouseSel;

struct Pane {
  uint64_t id;
  Pty *pty;
  VTerm *vt;
  VTermScreen *vtscreen;
  Scrollback *scrollback;
  LayoutNode *node;

  int term_cols;
  int term_rows;
  int start_col_px;
  int start_row_px;

  bool cursor_visible;
  bool cursor_blink;
  int cursor_shape;
  bool altscreen;
  bool reverse_screen;
  bool focus_report;
  int mouse_mode;

  bool bell_flash;
  uint32_t bell_count;

  char title[128];
  char title_accum[128];
  size_t title_accum_len;

  size_t scroll_offset;
  PaneCopyMode copy;
  PaneMouseSel mouse_sel;
  SixelDecoder sixel_dec;
  bool sixel_active;
  int pending_sixel_newlines;
  PaneSixel sixels[SIXEL_MAX_IMAGES_PER_PANE];
  size_t num_sixels;
  char cwd[512];
  char osc_accum[512];
  size_t osc_accum_len;
#define MUX_MAX_PROMPTS 256U
  int prompt_lines[MUX_MAX_PROMPTS];
  size_t num_prompts;
  bool vt_dirty;

  Tab *tab;
};

struct Tab {
  uint64_t id;
  LayoutNode *root;
  Pane *active_pane;
  int term_cols;
  int term_rows;
  Mux *mux;
};

Mux *mux_create(Eloop *el, const AppConfig *cfg, uint32_t screen_w,
                uint32_t screen_h, int cell_w, int cell_h,
                const PtySpawnOpts *spawn_opts, mux_empty_cb on_empty,
                void *userdata);
void mux_destroy(Mux *mux);

int mux_new_tab(Mux *mux);
int mux_next_tab(Mux *mux);
int mux_prev_tab(Mux *mux);
int mux_select_tab(Mux *mux, size_t index);
int mux_split_v(Mux *mux);
int mux_split_h(Mux *mux);
int mux_focus_dir(Mux *mux, MuxDir dir);
int mux_resize_pane(Mux *mux, MuxDir dir);
int mux_close_active_pane(Mux *mux);
int mux_close_active_tab(Mux *mux);
int mux_resize(Mux *mux, uint32_t screen_w, uint32_t screen_h, int cell_w,
               int cell_h);

int mux_scroll_up(Mux *mux, int lines);
int mux_scroll_down(Mux *mux, int lines);
int mux_scroll_top(Mux *mux);
int mux_scroll_bottom(Mux *mux);
int mux_jump_prompt(Mux *mux, int dir);
int mux_enter_copy_mode(Mux *mux);
void mux_exit_copy_mode(Mux *mux);
bool mux_in_copy_mode(const Mux *mux);
int mux_copy_yank(Mux *mux);
int mux_paste(Mux *mux);
const char *mux_clipboard(const Mux *mux, size_t *out_len);
int mux_set_clipboard(Mux *mux, const char *utf8, size_t len);

int mux_feed_input(Mux *mux, const char *data, size_t len);
void mux_flush_sixel_newlines(Pane *pane);
void mux_handle_key(Mux *mux, const InputKeyEvent *ev);
void mux_handle_pointer(Mux *mux, const InputPointerEvent *ev);
void mux_handle_child_exit(Mux *mux, pid_t pid, int wait_status);

size_t mux_tab_count(const Mux *mux);
size_t mux_active_tab_index(const Mux *mux);
const Tab *mux_active_tab(const Mux *mux);
const Tab *mux_get_tab(const Mux *mux, size_t index);
Pane *mux_active_pane(const Mux *mux);
size_t tab_pane_count(const Tab *tab);
uint64_t mux_layout_generation(const Mux *mux);
int mux_format_tab_label(const Tab *tab, size_t index, char *buf, size_t cap);
Pane *mux_pane_at_pixel(const Mux *mux, int px_x, int px_y, int *out_row,
                        int *out_col);
int mux_tab_at_pixel(const Mux *mux, int px_x, int px_y);

int pane_get_logical_cell(const Pane *pane, int logical_line, int col,
                          VTermScreenCell *out_cell);
bool pane_copy_cell_selected(const Pane *pane, int logical_line, int col);
bool pane_cell_selected(const Pane *pane, int logical_line, int col);

bool mux_needs_render(const Mux *mux);
void mux_clear_render_flag(Mux *mux);
void mux_request_render(Mux *mux);

static inline bool mux_utf8_next(const char *s, size_t len, size_t *pos,
                                 uint32_t *out_cp) {
  if (!s || !pos || *pos >= len)
    return false;
  unsigned char c0 = (unsigned char)s[*pos];
  if (c0 < 0x80U) {
    (*pos)++;
    *out_cp = c0;
    return true;
  }
  if ((c0 & 0xE0U) == 0xC0U && *pos + 1U < len) {
    unsigned char c1 = (unsigned char)s[*pos + 1U];
    if ((c1 & 0xC0U) == 0x80U) {
      *pos += 2U;
      *out_cp = ((uint32_t)(c0 & 0x1FU) << 6) | (uint32_t)(c1 & 0x3FU);
      return true;
    }
  } else if ((c0 & 0xF0U) == 0xE0U && *pos + 2U < len) {
    unsigned char c1 = (unsigned char)s[*pos + 1U];
    unsigned char c2 = (unsigned char)s[*pos + 2U];
    if ((c1 & 0xC0U) == 0x80U && (c2 & 0xC0U) == 0x80U) {
      *pos += 3U;
      *out_cp = ((uint32_t)(c0 & 0x0FU) << 12) |
                ((uint32_t)(c1 & 0x3FU) << 6) | (uint32_t)(c2 & 0x3FU);
      return true;
    }
  } else if ((c0 & 0xF8U) == 0xF0U && *pos + 3U < len) {
    unsigned char c1 = (unsigned char)s[*pos + 1U];
    unsigned char c2 = (unsigned char)s[*pos + 2U];
    unsigned char c3 = (unsigned char)s[*pos + 3U];
    if ((c1 & 0xC0U) == 0x80U && (c2 & 0xC0U) == 0x80U &&
        (c3 & 0xC0U) == 0x80U) {
      *pos += 4U;
      *out_cp = ((uint32_t)(c0 & 0x07U) << 18) |
                ((uint32_t)(c1 & 0x3FU) << 12) |
                ((uint32_t)(c2 & 0x3FU) << 6) | (uint32_t)(c3 & 0x3FU);
      return true;
    }
  }
  (*pos)++;
  *out_cp = 0xFFFD;
  return true;
}

#endif /* OPALTERM_MUX_MUX_H */
