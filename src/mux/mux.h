#ifndef OPALTERM_MUX_MUX_H
#define OPALTERM_MUX_MUX_H

#include "app.h"
#include "core/eloop.h"
#include "input/input.h"
#include "sys/pty.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <vterm.h>

#define MUX_MAX_TABS 32
#define MUX_MAX_PANES 2

typedef struct Mux Mux;
typedef struct Tab Tab;
typedef struct Pane Pane;

typedef void (*mux_empty_cb)(void *userdata);

typedef enum {
  SPLIT_NONE = 0,
  SPLIT_VERTICAL,
  SPLIT_HORIZONTAL,
} SplitDir;

typedef enum {
  MUX_DIR_LEFT = 0,
  MUX_DIR_RIGHT,
  MUX_DIR_UP,
  MUX_DIR_DOWN,
} MuxDir;

struct Pane {
  Pty *pty;
  VTerm *vt;
  VTermScreen *vtscreen;
  int term_cols;
  int term_rows;
  int start_col_px;
  int start_row_px;
  Tab *tab;
};

struct Tab {
  Pane *panes[MUX_MAX_PANES];
  int num_panes;
  int active_pane;
  int term_rows;
  SplitDir split_dir;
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
int mux_split_v(Mux *mux);
int mux_split_h(Mux *mux);
int mux_focus_pane(Mux *mux, int pane_idx);
int mux_focus_dir(Mux *mux, MuxDir dir);
int mux_close_active_pane(Mux *mux);
int mux_resize(Mux *mux, uint32_t screen_w, uint32_t screen_h, int cell_w,
               int cell_h);

int mux_feed_input(Mux *mux, const char *data, size_t len);
void mux_handle_key(Mux *mux, const InputKeyEvent *ev);
void mux_handle_child_exit(Mux *mux, pid_t pid, int wait_status);

size_t mux_tab_count(const Mux *mux);
size_t mux_active_tab_index(const Mux *mux);
const Tab *mux_active_tab(const Mux *mux);

bool mux_needs_render(const Mux *mux);
void mux_clear_render_flag(Mux *mux);
void mux_request_render(Mux *mux);

#endif /* OPALTERM_MUX_MUX_H */
