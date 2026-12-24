/* How a session ends when the DTE is a real TTY. In app-I/O mode the DTE
   cannot end it (test_app_io.c). */

#include "test.h"
#include "m2k_private.h"
#include "m2k_ctx.h"
#include "test_helpers.h"
#include <string.h>
#include <unistd.h>

static char verbose_capture[2048];
static size_t verbose_capture_len;

static void
verbose_capture_cb(const char *msg, void *userdata)
{
  (void) userdata;
  size_t mlen = strlen(msg);
  if (verbose_capture_len + mlen >= sizeof(verbose_capture))
    return;
  memcpy(verbose_capture + verbose_capture_len, msg, mlen);
  verbose_capture_len += mlen;
  verbose_capture[verbose_capture_len] = '\0';
}

static void
type_and_step(m2k_t *ctx, int sfd, const char *s, int max_iters)
{
  assert(write(sfd, s, strlen(s)) == (ssize_t) strlen(s));
  for (int i = 0; i < max_iters && !m2k_run_done(ctx); i++)
    test_step(ctx);
}

static void
test_atcmd_quit(void)
{
  int sfd;
  m2k_t *ctx = test_pty_ctx(&sfd);
  m2k_set_log_fn(ctx, verbose_capture_cb, NULL);
  assert(m2k_atcmd(ctx, "AT%V3") == M2K_OK);
  assert(!m2k_run_done(ctx));
  type_and_step(ctx, sfd, "at%q\r", 32);
  assert(m2k_run_done(ctx));
  assert(strstr(verbose_capture, "dispatch: at%q"));
  assert(strstr(verbose_capture, "state: CMD -> DONE"));

  char out[256];
  test_drain_slave(sfd, out, sizeof out);
  assert(strstr(out, "OK"));
  close(sfd);
  m2k_free(ctx);
}

static void
test_double_ctrl_c_quits(void)
{
  int sfd;
  m2k_t *ctx = test_pty_ctx(&sfd);
  type_and_step(ctx, sfd, "\x03\x03", 32);
  assert(m2k_run_done(ctx));
  close(sfd);
  m2k_free(ctx);
}

static void
test_single_ctrl_c_does_not_quit(void)
{
  int sfd;
  m2k_t *ctx = test_pty_ctx(&sfd);
  /* Ctrl-C arms; intervening "AT\r" disarms and dispatches. Then a
     lone Ctrl-C without a partner should NOT quit. */
  type_and_step(ctx, sfd, "\x03\x41T\r\x03", 16);
  assert(!m2k_run_done(ctx));
  close(sfd);
  m2k_free(ctx);
}

/* A closed socket's fd is 0. With the DTE also on fd 0, as in the CLI,
   the step after a hangup must not recv() from the DTE. */
static void
test_hangup_leaves_dte_fd_alone(void)
{
  int sfd;
  m2k_t *ctx = test_pty_ctx(&sfd);
  int saved = dup(0);
  if (ctx->tty.rfd != 0)
  {
    assert(dup2(ctx->tty.rfd, 0) == 0);
    close(ctx->tty.rfd);
    ctx->tty.rfd = ctx->tty.wfd = 0;
  }
  m2k_set_log_fn(ctx, verbose_capture_cb, NULL);
  assert(m2k_setup_answer(ctx, "0") == M2K_OK);
  int client = test_connect_client(test_local_port(m2k_get_answer_fd(ctx)));
  type_and_step(ctx, sfd, "ATA\r", 5);
  assert(m2k_is_online(ctx));

  verbose_capture_len = 0;
  verbose_capture[0] = '\0';
  assert(m2k_hangup(ctx) == M2K_OK);
  type_and_step(ctx, sfd, "x", 1);
  assert(!m2k_is_online(ctx));
  assert(!strstr(verbose_capture, "recv():"));

  close(client);
  close(sfd);
  m2k_free(ctx);
  if (saved >= 0)
  {
    dup2(saved, 0);
    close(saved);
  }
}

int
main(void)
{
  test_atcmd_quit();
  test_double_ctrl_c_quits();
  test_single_ctrl_c_does_not_quit();
  test_hangup_leaves_dte_fd_alone();
  return 0;
}
