#include "test.h"
#include "test_helpers.h"
#include <stdio.h>
#include <string.h>

static void
test_at_round_trip(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);

  size_t consumed = 0;
  assert(m2k_write_from_app(ctx, "AT\r", 3, &consumed) == M2K_OK);
  assert(consumed == 3);

  char drained[512];
  size_t total = 0;
  for (int i = 0; i < 32; i++)
  {
    test_step_drain(ctx, drained, sizeof(drained), &total);
    if (strstr(drained, "OK"))
      break;
  }
  assert(strstr(drained, "OK"));
  m2k_free(ctx);
}

static void
test_multi_line_in_one_write(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);

  const char *batch = "ATZ\rAT\r";
  size_t consumed = 0;
  assert(m2k_write_from_app(ctx, batch, strlen(batch), &consumed) == M2K_OK);
  assert(consumed == strlen(batch));

  char drained[512];
  size_t total = 0;
  for (int i = 0; i < 9; i++)
    test_step_drain(ctx, drained, sizeof(drained), &total);

  size_t hits = 0;
  for (size_t i = 0; i + 1 < total; i++)
    if (drained[i] == 'O' && drained[i + 1] == 'K')
      hits++;
  assert(hits >= 2);
  m2k_free(ctx);
}

static void
test_full_buffer_returns_full(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);

  char big[8192];
  memset(big, 'x', sizeof(big));

  for (int i = 0; i < 16; i++)
  {
    size_t consumed = 0;
    m2k_err_t r = m2k_write_from_app(ctx, big, sizeof(big), &consumed);
    if (r == M2K_ERR_WOULDBLOCK)
    {
      assert(consumed == 0);
      m2k_free(ctx);
      return;
    }
    assert(r == M2K_OK);
  }
  assert(0 && "expected M2K_ERR_WOULDBLOCK before 128KB consumed");
}

/* A host emulating a UART needs byte counts, not just predicates: the
   transmit-empty bit depends on how much it wrote that is still short
   of the line. Bytes sit in the DTE-side read buffer until a step
   consumes them, so an unterminated command stays queued. */
static void
test_pending_to_line_counts_unconsumed_bytes(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);
  assert(m2k_pending_to_line(ctx) == 0);

  size_t consumed = 0;
  assert(m2k_write_from_app(ctx, "ATZ", 3, &consumed) == M2K_OK);
  assert(consumed == 3);
  assert(m2k_pending_to_line(ctx) == 3);

  m2k_free(ctx);
}

/* Leaving ONLINE must take the count back to zero. Only ONLINE drains
   the socket write buffer, so anything left there when carrier drops
   can never be sent; a host watching this for a transmit-empty bit
   would hold that bit off forever. */
static void
test_pending_to_line_clears_when_carrier_drops(void)
{
  int port;
  assert(start_loopback_listener(AF_INET, &port) == 0);

  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);
  assert(m2k_atcmd(ctx, "AT%R1") == M2K_OK); /* raw: no telnet line mode */

  char cmd[64];
  int n = snprintf(cmd, sizeof cmd, "atd\"127.0.0.1 %d\"\r", port);
  size_t consumed = 0;
  assert(m2k_write_from_app(ctx, cmd, n, &consumed) == M2K_OK);
  for (int i = 0; i < 200 && !m2k_is_online(ctx); i++)
    test_step(ctx);
  assert(m2k_is_online(ctx));

  /* Queue for the socket, then drop carrier before a step can send it. */
  assert(m2k_write_from_app(ctx, "queued", 6, &consumed) == M2K_OK);
  assert(consumed == 6);
  assert(m2k_pending_to_line(ctx) > 0);

  assert(m2k_hangup(ctx) == M2K_OK);
  for (int i = 0; i < 50 && m2k_is_online(ctx); i++)
    test_step(ctx);
  assert(!m2k_is_online(ctx));
  assert(m2k_pending_to_line(ctx) == 0);

  m2k_free(ctx);
}

/* A peer that resets the call after its last data (closing with our bytes
   unread) raises POLLHUP while the DTE still has a backlog. Nothing that
   arrived may be lost, however slowly the DTE reads. */
static void
test_slow_reader_gets_everything_after_reset(void)
{
  int srv = socket(AF_INET, SOCK_STREAM, 0);
  assert(srv >= 0);
  struct sockaddr_in addr = {0};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  assert(bind(srv, (struct sockaddr *) &addr, sizeof addr) == 0);
  assert(listen(srv, 1) == 0);

  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);
  assert(m2k_atcmd(ctx, "AT%R1") == M2K_OK);

  char cmd[64];
  int n = snprintf(cmd, sizeof cmd, "atd\"127.0.0.1 %d\"\r",
                   test_local_port(srv));
  size_t consumed = 0;
  assert(m2k_write_from_app(ctx, cmd, n, &consumed) == M2K_OK);
  for (int i = 0; i < 200 && !m2k_is_online(ctx); i++)
    test_step(ctx);
  assert(m2k_is_online(ctx));
  int peer = accept(srv, NULL, NULL);
  assert(peer >= 0);

  assert(m2k_write_from_app(ctx, "unread", 6, &consumed) == M2K_OK);
  for (int i = 0; i < 50 && m2k_pending_to_line(ctx); i++)
    test_step_nowait(ctx);
  static char data[8192];
  memset(data, '#', sizeof data);
  assert(write(peer, data, sizeof data) == (ssize_t) sizeof data);
  close(peer);

  size_t hashes = 0;
  for (int i = 0; i < 2000 && (m2k_is_online(ctx) || m2k_has_pending_output(ctx));
       i++)
  {
    char buf[64];
    size_t got = 0;
    test_step_nowait(ctx);
    assert(m2k_read_to_app(ctx, buf, sizeof buf, &got) == M2K_OK);
    for (size_t k = 0; k < got; k++)
      hashes += buf[k] == '#';
  }
  assert(!m2k_is_online(ctx));
  assert(hashes == sizeof data);

  m2k_free(ctx);
  close(srv);
}

static void
test_pending_to_dte_counts_queued_bytes(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);
  assert(m2k_pending_to_dte(ctx) == 0);

  size_t consumed = 0;
  assert(m2k_write_from_app(ctx, "ATZ\r", 4, &consumed) == M2K_OK);
  test_step(ctx);
  assert(m2k_has_pending_output(ctx) != 0);

  size_t queued = m2k_pending_to_dte(ctx);
  assert(queued > 0);

  char buf[512];
  size_t got = 0;
  assert(m2k_read_to_app(ctx, buf, sizeof buf, &got) == M2K_OK);
  assert(got == queued);
  assert(m2k_pending_to_dte(ctx) == 0);

  m2k_free(ctx);
}

/* The drain-pattern test for m2k_has_pending_output(). Without the
   predicate, a host doing a tiny-buffer drain has no precise way to
   know whether more bytes are queued — only a heuristic ("did I get
   back as many bytes as I asked for"). This test pins the predicate's
   contract: true iff a subsequent read_to_app would return data. */
static void
test_has_pending_output(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);

  /* Off by default — context is fresh, no output queued. */
  assert(m2k_has_pending_output(ctx) == 0);

  /* Push an AT command. The lexer's local echo (default ATE1) and the
     OK response together produce TTY-bound bytes after a step. */
  size_t consumed = 0;
  assert(m2k_write_from_app(ctx, "ATZ\r", 4, &consumed) == M2K_OK);
  assert(consumed == 4);

  test_step(ctx);

  /* After the step, output is queued. */
  assert(m2k_has_pending_output(ctx) != 0);

  /* Drain in tiny chunks and verify the predicate stays true until the
     final read empties the buffer. */
  char buf[4];
  for (;;) {
    size_t got = 0;
    assert(m2k_read_to_app(ctx, buf, sizeof buf, &got) == M2K_OK);
    if (got == 0)
      break;
    /* If we got fewer than requested, that's the last chunk — the
       predicate must now report empty. */
    if (got < sizeof buf) {
      assert(m2k_has_pending_output(ctx) == 0);
      break;
    }
    /* Full chunk: more *might* be pending. Predicate tells the truth. */
    int pending = m2k_has_pending_output(ctx);
    /* If predicate says no pending, next read returns 0. If yes, > 0. */
    size_t peek = 0;
    char tmp[4];
    assert(m2k_read_to_app(ctx, tmp, sizeof tmp, &peek) == M2K_OK);
    if (pending) {
      assert(peek > 0);
      /* Put nothing back — m2k_read_to_app is destructive, but we've
         verified the predicate agreed with reality for this iteration. */
    } else {
      assert(peek == 0);
      break;
    }
  }

  /* Now empty. */
  assert(m2k_has_pending_output(ctx) == 0);

  m2k_free(ctx);
}

/* Outside app-I/O mode, has_pending_output must return 0 unconditionally
   (the function isn't meaningful there). */
static void
test_has_pending_output_wrong_mode(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  /* No m2k_setup_app_io call. */
  assert(m2k_has_pending_output(ctx) == 0);
  m2k_free(ctx);
}

/* Verify m2k_escape() is a no-op outside online mode. The full
   online→cmd escape path is exercised indirectly by test_connect; we
   just confirm the API doesn't crash or misbehave in the easy case. */
static void
test_escape_in_cmd_mode(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);

  /* Starts in cmd mode — escape should be a no-op, return OK. */
  assert(m2k_escape(ctx) == M2K_OK);

  /* Cmd mode still works afterwards. */
  size_t consumed = 0;
  assert(m2k_write_from_app(ctx, "AT\r", 3, &consumed) == M2K_OK);
  assert(consumed == 3);

  m2k_free(ctx);
}

/* A host's emulated modem has nothing to quit to, so neither quit
   sequence may leave it dead. */
static void
test_app_io_dte_cannot_quit(void)
{
  static const char *const quits[] = {"at%q\r", "\x03\x03"};
  for (size_t i = 0; i < sizeof quits / sizeof quits[0]; i++)
  {
    m2k_t *ctx = m2k_new();
    assert(ctx);
    assert(m2k_setup_app_io(ctx) == M2K_OK);

    char out[256] = "";
    size_t total = 0, consumed = 0;
    assert(m2k_write_from_app(ctx, quits[i], strlen(quits[i]), &consumed) == M2K_OK);
    for (int n = 0; n < 5; n++)
      test_step_drain(ctx, out, sizeof out, &total);
    assert(!m2k_run_done(ctx));

    total = 0;
    out[0] = '\0';
    assert(m2k_write_from_app(ctx, "AT\r", 3, &consumed) == M2K_OK);
    for (int n = 0; n < 5; n++)
      test_step_drain(ctx, out, sizeof out, &total);
    assert(strstr(out, "OK"));
    m2k_free(ctx);
  }
}

int
main(void)
{
  test_at_round_trip();
  test_multi_line_in_one_write();
  test_full_buffer_returns_full();
  test_has_pending_output();
  test_has_pending_output_wrong_mode();
  test_pending_to_line_counts_unconsumed_bytes();
  test_pending_to_line_clears_when_carrier_drops();
  test_slow_reader_gets_everything_after_reset();
  test_pending_to_dte_counts_queued_bytes();
  test_escape_in_cmd_mode();
  test_app_io_dte_cannot_quit();
  return 0;
}
