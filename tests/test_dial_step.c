/* Exercises the step-mode (non-blocking) dial path:
   m2k_step on CMDST_ATD must not block on connect(); it should either
   complete immediately (local loopback usually does) or transition to
   the DIAL state and resolve via subsequent m2k_step calls.

   Also verifies m2k_hangup can abort a dial-in-progress without
   waiting for the S7 timeout. */

#include "test.h"
#include "test_helpers.h"
#include "../modemu2k.h"
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static int
bind_listener(int *port_out)
{
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  assert(fd >= 0);
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in addr = {0};
  addr.sin_family = AF_INET;
  inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
  addr.sin_port = 0;
  assert(bind(fd, (struct sockaddr *) &addr, sizeof addr) == 0);
  assert(listen(fd, 5) == 0);
  socklen_t len = sizeof addr;
  getsockname(fd, (struct sockaddr *) &addr, &len);
  *port_out = ntohs(addr.sin_port);
  return fd;
}

static void
push_atd(m2k_t *ctx, const char *host, int port)
{
  char line[128];
  int n = snprintf(line, sizeof line, "ATD\"%s %d\"\r", host, port);
  assert(n > 0 && (size_t) n < sizeof line);
  size_t consumed = 0;
  assert(m2k_write_from_app(ctx, line, (size_t) n, &consumed) == M2K_OK);
  assert(consumed == (size_t) n);
}

static void
test_step_dial_reaches_online(void)
{
  int port;
  int srv = bind_listener(&port);

  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);
  m2k_atcmd(ctx, "ATS7=5");
  m2k_atcmd(ctx, "AT%D1");        /* disable +++/keypress dial cancel */

  push_atd(ctx, "127.0.0.1", port);

  /* Drive m2k_step until ONLINE. Each step must return quickly. */
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    test_step(ctx);

  assert(m2k_is_online(ctx));
  assert(m2k_has_carrier(ctx));

  /* Server-side accept proves connect actually landed. */
  int conn = accept(srv, NULL, NULL);
  assert(conn >= 0);
  close(conn);

  m2k_hangup(ctx);
  m2k_free(ctx);
  close(srv);
}

static void
test_step_dial_no_blocking(void)
{
  /* Dial an address on a port nobody answers on a routable but firewalled
     subnet. RFC 5737 TEST-NET-1 (192.0.2.0/24) is documentation-only and
     usually drops/rejects, so connect() goes EINPROGRESS without ever
     completing — m2k_step must come back immediately, not stall. */
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);
  m2k_atcmd(ctx, "ATS7=30");
  m2k_atcmd(ctx, "AT%D1");

  push_atd(ctx, "192.0.2.1", 1);

  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  test_step(ctx);
  clock_gettime(CLOCK_MONOTONIC, &t1);

  double elapsed = (t1.tv_sec - t0.tv_sec) +
                   (t1.tv_nsec - t0.tv_nsec) / 1e9;
  /* The step_once helper caps timeout_ms at 100; total must be well
     under the S7=30 second synchronous blocking window. */
  assert(elapsed < 1.0);

  /* Aborting a dial-in-progress should be immediate and leave the
     state machine back in CMD — not stuck in DIAL with a dead fd. A
     subsequent m2k_step must not poll a closed socket. */
  assert(m2k_hangup(ctx) == M2K_OK);
  assert(!m2k_is_online(ctx));
  assert(!m2k_has_carrier(ctx));

  /* In app_io mode + CMD state, get_pollfds must return zero fds with
     an indefinite timeout (waiting for the host to push data). If
     hangup left us in DIAL, get_pollfds would report a socket fd and
     a finite S7 timeout instead. */
  struct pollfd fds[M2K_MAX_POLLFDS];
  size_t nfds = M2K_MAX_POLLFDS;
  int timeout_ms;
  assert(m2k_get_pollfds(ctx, fds, &nfds, &timeout_ms) == M2K_OK);
  assert(nfds == 0);
  assert(timeout_ms < 0);

  m2k_free(ctx);
}


/* Return 1 when the ctx is back in idle CMD (app_io: no fds, infinite
   timeout, nothing pending) — how a resolved-and-failed dial must end. */
static int
is_idle_cmd(m2k_t *ctx)
{
  struct pollfd fds[M2K_MAX_POLLFDS];
  size_t nfds = M2K_MAX_POLLFDS;
  int timeout_ms;
  assert(m2k_get_pollfds(ctx, fds, &nfds, &timeout_ms) == M2K_OK);
  return nfds == 0 && timeout_ms < 0 && !m2k_is_online(ctx);
}

static void
test_step_dial_refused(void)
{
  /* Bind an ephemeral port, then close it — nothing listens there, so
     the loopback dial gets an immediate RST. */
  int port;
  int srv = bind_listener(&port);
  close(srv);

  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);
  m2k_atcmd(ctx, "ATS7=5");
  m2k_atcmd(ctx, "AT%D1");
  push_atd(ctx, "127.0.0.1", port);

  int idle = 0;
  for (int i = 0; i < 50 && !idle; i++)
  {
    test_step(ctx);
    idle = is_idle_cmd(ctx);
  }
  assert(idle);
  assert(!m2k_has_carrier(ctx));
  m2k_free(ctx);
}

/* A dial is abandoned by typing, but not by the LF of a CR LF line end,
   and not at all with %D1. */
static void
test_step_dial_canceled_by_input(void)
{
  static const struct
  {
    const char *typed, *setting;
    int cancels;
  } cases[] = {{"\n", "AT%D0", 0}, {"x", "AT%D1", 0}, {"ATH\r", "AT%D0", 1}};

  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++)
  {
    m2k_t *ctx = m2k_new();
    assert(ctx);
    assert(m2k_setup_app_io(ctx) == M2K_OK);
    m2k_atcmd(ctx, "ATS7=30");
    m2k_atcmd(ctx, cases[i].setting);
    push_atd(ctx, "192.0.2.1", 1);
    test_step_nowait(ctx);
    if (is_idle_cmd(ctx)) /* no route: the dial failed outright */
    {
      m2k_free(ctx);
      return;
    }

    size_t consumed, total = 0;
    char out[256];
    assert(m2k_write_from_app(ctx, cases[i].typed, strlen(cases[i].typed),
                              &consumed) == M2K_OK);
    test_step_drain(ctx, out, sizeof out, &total);
    assert(is_idle_cmd(ctx) == cases[i].cancels);
    assert(!strstr(out, "NO CARRIER") == !cases[i].cancels);
    /* What was typed is used up, not left to run as a command. */
    assert(m2k_pending_to_line(ctx) == 0);
    m2k_free(ctx);
  }
}

static void
test_step_dial_s7_timeout(void)
{
  /* RFC 5737 TEST-NET-1 drops the SYN; with S7=1 the DIAL state must
     expire on its own and land back in idle CMD (no m2k_hangup). */
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);
  m2k_atcmd(ctx, "ATS7=1");
  m2k_atcmd(ctx, "AT%D1");
  push_atd(ctx, "192.0.2.1", 1);

  int idle = 0;
  for (int i = 0; i < 40 && !idle; i++)
  {
    test_step(ctx);
    idle = is_idle_cmd(ctx);
  }
  assert(idle);
  assert(!m2k_has_carrier(ctx));
  m2k_free(ctx);
}

static void
test_step_dial_localhost_fallback(void)
{
  /* "localhost" usually resolves ::1 first; the server only listens on
     127.0.0.1, so the dial must iterate to the next getaddrinfo result
     under the step path (the sync m2k_dial version of this lives in
     test_localhost.c until 0.3.0 removes it). */
  int port;
  if (start_loopback_listener(AF_INET, &port) < 0)
    return;

  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);
  m2k_atcmd(ctx, "ATS7=5");
  m2k_atcmd(ctx, "AT%D1");
  push_atd(ctx, "localhost", port);

  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    test_step(ctx);
  assert(m2k_is_online(ctx));
  assert(m2k_has_carrier(ctx));
  m2k_hangup(ctx);
  m2k_free(ctx);
}

int
main(void)
{
  test_step_dial_reaches_online();
  test_step_dial_no_blocking();
  test_step_dial_refused();
  test_step_dial_canceled_by_input();
  test_step_dial_s7_timeout();
  test_step_dial_localhost_fallback();
  return 0;
}
