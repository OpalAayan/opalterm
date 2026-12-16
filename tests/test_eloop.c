#include "core/eloop.h"

#include <assert.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
  Eloop *el;
  EloopSource *src_a;
  EloopSource *src_b;
  int pipe_a[2];
  int pipe_b[2];
  bool a_called;
  bool b_called;
  bool timer_called;
  bool sig_called;
  pid_t expected_child;
  bool child_reaped;
} TestCtx;

static void on_pipe_a(int fd, uint32_t events, void *userdata) {
  TestCtx *ctx = userdata;
  (void)events;
  char ch = 0;
  ssize_t n = read(fd, &ch, 1);
  assert(n == 1 && ch == 'A');
  ctx->a_called = true;
  /* Remove self AND sibling during dispatch; sibling must NOT fire! */
  eloop_del_fd(ctx->el, ctx->src_a);
  ctx->src_a = NULL;
  if (ctx->src_b) {
    eloop_del_fd(ctx->el, ctx->src_b);
    ctx->src_b = NULL;
  }
}

static void on_pipe_b(int fd, uint32_t events, void *userdata) {
  TestCtx *ctx = userdata;
  (void)events;
  char ch = 0;
  ssize_t n = read(fd, &ch, 1);
  assert(n == 1 && ch == 'B');
  ctx->b_called = true;
  eloop_del_fd(ctx->el, ctx->src_b);
  ctx->src_b = NULL;
  if (ctx->src_a) {
    eloop_del_fd(ctx->el, ctx->src_a);
    ctx->src_a = NULL;
  }
}

static void on_timer(EloopTimer *t, uint64_t exp, void *userdata) {
  TestCtx *ctx = userdata;
  (void)t;
  assert(exp >= 1);
  ctx->timer_called = true;
  eloop_stop(ctx->el);
}

static void on_sigusr1(int signo, void *userdata) {
  TestCtx *ctx = userdata;
  assert(signo == SIGUSR1);
  ctx->sig_called = true;
}

static void on_child(pid_t pid, int status, void *userdata) {
  TestCtx *ctx = userdata;
  if (pid == ctx->expected_child) {
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 42);
    ctx->child_reaped = true;
  }
}

int main(void) {
  TestCtx ctx = {0};
  ctx.el = eloop_create();
  assert(ctx.el != NULL);

  assert(pipe(ctx.pipe_a) == 0);
  assert(pipe(ctx.pipe_b) == 0);

  ctx.src_a = eloop_add_fd(ctx.el, ctx.pipe_a[0], EPOLLIN, on_pipe_a, &ctx);
  ctx.src_b = eloop_add_fd(ctx.el, ctx.pipe_b[0], EPOLLIN, on_pipe_b, &ctx);
  assert(ctx.src_a && ctx.src_b);

  /* Write to both pipes so both are ready in same epoll_wait batch */
  assert(write(ctx.pipe_a[1], "A", 1) == 1);
  assert(write(ctx.pipe_b[1], "B", 1) == 1);

  assert(eloop_add_signal(ctx.el, SIGUSR1, on_sigusr1, &ctx) == 0);
  assert(eloop_ignore_signal(ctx.el, SIGPIPE) == 0);
  eloop_set_child_cb(ctx.el, on_child, &ctx);

  /* Raise SIGUSR1 and SIGPIPE (SIGPIPE must be safely ignored) */
  raise(SIGUSR1);
  raise(SIGPIPE);

  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0)
    _exit(42);
  ctx.expected_child = pid;

  EloopTimer *timer = eloop_add_timer(ctx.el, 30, 0, on_timer, &ctx);
  assert(timer != NULL);

  assert(eloop_run(ctx.el) == 0);

  assert(ctx.a_called != ctx.b_called);
  assert(ctx.timer_called);
  assert(ctx.sig_called);
  assert(ctx.child_reaped);

  eloop_del_timer(ctx.el, timer);
  if (ctx.src_a)
    eloop_del_fd(ctx.el, ctx.src_a);
  if (ctx.src_b)
    eloop_del_fd(ctx.el, ctx.pipe_b[0] >= 0 ? ctx.src_b : NULL);
  close(ctx.pipe_a[0]);
  close(ctx.pipe_a[1]);
  close(ctx.pipe_b[0]);
  close(ctx.pipe_b[1]);
  eloop_destroy(ctx.el);

  printf("test_eloop: PASS\n");
  return 0;
}
