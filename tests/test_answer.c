/* Answer-side (ATA/RING/S0) tests — line-side listener bound by
   m2k_setup_answer; incoming TCP connections are "calls". */

#include "test.h"
#include "m2k_private.h"
#include "m2k_ctx.h"
#include "test_helpers.h"
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <arpa/telnet.h>

/* Discover the ephemeral port of the bound answer listener. */
static int
answer_port(m2k_t *ctx)
{
  return test_local_port(m2k_get_answer_fd(ctx));
}

static char outbuf[8192];
static size_t outlen;

static void
out_reset(void)
{
  outlen = 0;
  outbuf[0] = '\0';
}

static void
step_once(m2k_t *ctx)
{
  test_step_drain(ctx, outbuf, sizeof outbuf, &outlen);
}

static int
count_substr(const char *hay, const char *needle)
{
  int n = 0;
  size_t len = strlen(needle);
  for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += len)
    n++;
  return n;
}

static void
push_line(m2k_t *ctx, const char *line)
{
  char buf[128];
  int n = snprintf(buf, sizeof buf, "%s\r", line);
  assert(n > 0 && (size_t) n < sizeof buf);
  size_t consumed = 0;
  assert(m2k_write_from_app(ctx, buf, (size_t) n, &consumed) == M2K_OK);
  assert(consumed == (size_t) n);
}

static m2k_t *
new_answer_ctx(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);
  assert(m2k_atcmd(ctx, "AT%R1") == M2K_OK); /* raw: no IAC noise in bridge checks */
  assert(m2k_setup_answer(ctx, "0") == M2K_OK);
  out_reset();
  return ctx;
}

static void
test_setup_answer_binds(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_get_answer_fd(ctx) == -1);
  assert(m2k_setup_answer(ctx, "0") == M2K_OK);
  assert(m2k_get_answer_fd(ctx) >= 0);
  assert(answer_port(ctx) > 0);
  /* Second bind while one is active is an error; the first survives. */
  int fd = m2k_get_answer_fd(ctx);
  assert(m2k_setup_answer(ctx, "0") != M2K_OK);
  assert(m2k_get_answer_fd(ctx) == fd);
  m2k_free(ctx);
}

static void
test_ata_lexes(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  char errbuf[256] = "";
  m2k_set_error_buffer(ctx, errbuf, sizeof errbuf);
  /* ATA is a stepping-loop command, not actionable synchronously —
     same contract as ATD/ATO in m2k_atcmd(). */
  assert(m2k_atcmd(ctx, "ATA") == M2K_ERR_AT);
  assert(strstr(errbuf, "ATA is not actionable") != NULL);
  /* Garbage after AT still errors (lexer catch-all intact). */
  assert(m2k_atcmd(ctx, "ATY") == M2K_ERR_AT);
  m2k_free(ctx);
}

static void
test_ata_no_listener_errors(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);
  out_reset();
  push_line(ctx, "ATA");
  for (int i = 0; i < 10 && strstr(outbuf, "ERROR") == NULL; i++)
    step_once(ctx);
  assert(strstr(outbuf, "ERROR") != NULL);
  assert(!m2k_is_online(ctx));
  m2k_free(ctx);
}

static void
test_ata_accepts_pending_caller(void)
{
  m2k_t *ctx = new_answer_ctx();
  int client = test_connect_client(answer_port(ctx));

  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));
  assert(m2k_has_carrier(ctx));
  assert(strstr(outbuf, "CONNECT") != NULL);

  /* Bytes bridge both ways (raw mode, no telnet negotiation). */
  size_t consumed = 0;
  assert(m2k_write_from_app(ctx, "hello", 5, &consumed) == M2K_OK);
  for (int i = 0; i < 20; i++)
    step_once(ctx);
  char rbuf[16] = "";
  ssize_t got = -1;
  for (int i = 0; i < 50 && got < 0; i++)
  {
    got = recv(client, rbuf, sizeof rbuf - 1, MSG_DONTWAIT);
    if (got < 0)
      usleep(20000); /* bounded wait: fail diagnosably instead of hanging */
  }
  assert(got == 5);
  assert(memcmp(rbuf, "hello", 5) == 0);

  assert(send(client, "world", 5, 0) == 5);
  out_reset();
  for (int i = 0; i < 20 && strstr(outbuf, "world") == NULL; i++)
    step_once(ctx);
  assert(strstr(outbuf, "world") != NULL);

  /* Answer listener survived the accept. */
  assert(m2k_get_answer_fd(ctx) >= 0);

  close(client);
  m2k_free(ctx);
}

static void
test_ata_no_caller_s7_zero_nocarrier(void)
{
  m2k_t *ctx = new_answer_ctx();
  assert(m2k_atcmd(ctx, "ATS7=0") == M2K_OK);
  push_line(ctx, "ATA");
  for (int i = 0; i < 10 && strstr(outbuf, "NO CARRIER") == NULL; i++)
    step_once(ctx);
  assert(strstr(outbuf, "NO CARRIER") != NULL);
  assert(!m2k_is_online(ctx));
  assert(m2k_get_answer_fd(ctx) >= 0);
  m2k_free(ctx);
}

static void
test_ata_s7_timeout_nocarrier(void)
{
  m2k_t *ctx = new_answer_ctx();
  assert(m2k_atcmd(ctx, "ATS7=1") == M2K_OK);
  push_line(ctx, "ATA");
  /* ~2 s of stepping at <=100 ms per step covers the 1 s window. */
  for (int i = 0; i < 40 && strstr(outbuf, "NO CARRIER") == NULL; i++)
    step_once(ctx);
  assert(strstr(outbuf, "NO CARRIER") != NULL);
  assert(!m2k_is_online(ctx));
  /* Back in CMD: a caller arriving now can still be answered. */
  int client = test_connect_client(answer_port(ctx));
  out_reset();
  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));
  close(client);
  m2k_free(ctx);
}

static void
test_second_call_after_hangup(void)
{
  m2k_t *ctx = new_answer_ctx();
  int c1 = test_connect_client(answer_port(ctx));
  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));

  /* Peer disconnect -> NO CARRIER -> CMD. */
  close(c1);
  out_reset();
  for (int i = 0; i < 50 && m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(!m2k_is_online(ctx));
  assert(strstr(outbuf, "NO CARRIER") != NULL);

  /* Second caller, second ATA, no re-bind. */
  int c2 = test_connect_client(answer_port(ctx));
  out_reset();
  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));
  assert(strstr(outbuf, "CONNECT") != NULL);
  close(c2);
  m2k_free(ctx);
}

static void
test_ring_emitted_for_pending_caller(void)
{
  m2k_t *ctx = new_answer_ctx();
  int client = test_connect_client(answer_port(ctx));

  for (int i = 0; i < 50 && strstr(outbuf, "RING") == NULL; i++)
    step_once(ctx);
  assert(strstr(outbuf, "RING") != NULL);
  assert(!m2k_is_online(ctx)); /* S0=0: never auto-answers */
  assert(ctx->atcmd.s[1] == 1); /* one ring so far (cadence is 6 s) */

  /* Explicit ATA answers the ringing call. */
  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));
  assert(ctx->atcmd.s[1] == 0); /* counter rests once answered */

  close(client);
  m2k_free(ctx);
}

/* m2k_get_ring_count() lets a host driving a UART raise RI without
   white-boxing the context. */
static void
test_ring_count_tracks_pending_call(void)
{
  m2k_t *ctx = new_answer_ctx();
  assert(m2k_get_ring_count(ctx) == 0);

  int client = test_connect_client(answer_port(ctx));
  for (int i = 0; i < 50 && m2k_get_ring_count(ctx) == 0; i++)
    step_once(ctx);
  assert(m2k_get_ring_count(ctx) == 1);

  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));
  assert(m2k_get_ring_count(ctx) == 0);

  close(client);
  m2k_free(ctx);
}

/* The count must not stay latched once the modem goes off-hook for an
   outbound call: a host mapping it to RI would otherwise assert Ring
   Indicator for the whole data call. Covers both dial paths -- the
   asynchronous one through stepEnterDial() and the immediate-connect
   one that skips it -- since stepEnterOnline() clears the count too. */
static void
test_ring_count_cleared_by_outbound_dial(void)
{
  m2k_t *ctx = new_answer_ctx();
  int client = test_connect_client(answer_port(ctx));
  for (int i = 0; i < 50 && m2k_get_ring_count(ctx) == 0; i++)
    step_once(ctx);
  assert(m2k_get_ring_count(ctx) == 1);

  /* Dial out instead of answering. */
  int port;
  assert(start_loopback_listener(AF_INET, &port) == 0);
  char cmd[64];
  snprintf(cmd, sizeof cmd, "atd\"127.0.0.1 %d\"", port);
  push_line(ctx, cmd);
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));
  assert(m2k_get_ring_count(ctx) == 0);

  close(client);
  m2k_free(ctx);
}

/* The count reports what the line did, not what the DTE typed. S1 is
   writable with ATS1=n, so forwarding it would let a modem init string
   raise RI on a host that maps the two together, with no call at all.
   No answer listener here on purpose: with one bound, cmdRingCheck()
   forces S1 back to 0 on every step while nobody is calling, which
   would hide the leak rather than test it. */
static void
test_ring_count_ignores_dte_written_s1(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);
  out_reset();

  push_line(ctx, "ATS1=5");
  for (int i = 0; i < 20; i++)
    step_once(ctx);
  assert(ctx->atcmd.s[1] == 5);         /* the register took the write */
  assert(m2k_get_ring_count(ctx) == 0); /* but nothing is ringing */

  m2k_free(ctx);
}

/* Going off-hook must not disturb S1, because cmdRingCheck() uses a
   zero S1 to mean "ring now, ignore the cadence". Clearing it under a
   caller who is still waiting emitted a second RING immediately and
   restarted the auto-answer countdown. */
static void
test_failed_dial_keeps_ring_cadence(void)
{
  m2k_t *ctx = new_answer_ctx();
  int client = test_connect_client(answer_port(ctx));

  for (int i = 0; i < 50 && m2k_get_ring_count(ctx) == 0; i++)
    step_once(ctx);
  assert(m2k_get_ring_count(ctx) == 1);
  assert(ctx->atcmd.s[1] == 1);
  assert(count_substr(outbuf, "RING") == 1);

  /* Dial a port nothing is listening on, so it fails back to CMD.
     Stepping is unconditional: the state is CMD both before the dial
     and after it fails, so it cannot be used as a loop guard -- doing
     that is what made an earlier version of this test run zero steps
     and never dial at all. NO CARRIER is what proves the dial really
     happened; M2K_STATE_DIAL cannot be used for that, because whether
     the state machine passes through it depends on the platform. On
     Linux the refused connect() returns EINPROGRESS and DIAL is
     entered; on FreeBSD it fails outright and m2k_step goes straight
     to NO CARRIER (m2k_step.c, the r < 0 arm of m2k_sockDialStart). */
  push_line(ctx, "atd\"127.0.0.1 1\"");
  for (int i = 0; i < 80; i++)
    step_once(ctx);
  assert(strstr(outbuf, "NO CARRIER") != NULL);
  assert(!m2k_is_online(ctx));
  assert(ctx->step.state == M2K_STATE_CMD);

  /* The caller is still waiting, and the ~6 s cadence gate has not
     expired, so no further RING may be emitted. Zeroing S1 on going
     off-hook breaks exactly this: cmdRingCheck() reads S1 == 0 as
     "ring now, ignore the cadence", so a second RING appears at once
     and the S0 auto-answer countdown restarts. Counting RINGs is the
     assertion that separates the two -- S1 itself is back to 1 either
     way, because that extra RING increments it again. */
  assert(count_substr(outbuf, "RING") == 1);
  assert(ctx->atcmd.s[1] == 1);

  close(client);
  m2k_free(ctx);
}

static void
test_s0_auto_answer(void)
{
  m2k_t *ctx = new_answer_ctx();
  assert(m2k_atcmd(ctx, "ATS0=1") == M2K_OK);
  int client = test_connect_client(answer_port(ctx));

  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));
  assert(strstr(outbuf, "RING") != NULL);
  assert(strstr(outbuf, "CONNECT") != NULL);

  close(client);
  m2k_free(ctx);
}

static void
test_ath_keeps_listener(void)
{
  m2k_t *ctx = new_answer_ctx();
  int client = test_connect_client(answer_port(ctx));
  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));

  /* +++ escape back to CMD, then ATH hangs up the call only. */
  assert(m2k_escape(ctx) == M2K_OK);
  for (int i = 0; i < 10 && m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(!m2k_is_online(ctx));
  push_line(ctx, "ATH");
  for (int i = 0; i < 10 && m2k_has_carrier(ctx); i++)
    step_once(ctx);
  assert(!m2k_has_carrier(ctx));
  assert(m2k_get_answer_fd(ctx) >= 0);

  close(client);
  m2k_free(ctx);
}

static void
test_aborted_caller_does_not_hang(void)
{
  /* A caller that RSTs before ATA is silently removed from the accept
     queue on Linux; a blocking accept() would then hang m2k_step. The
     answer listener is non-blocking so the step loop must stay prompt
     and resolve to NO CARRIER (or answer a real caller) either way. */
  m2k_t *ctx = new_answer_ctx();
  assert(m2k_atcmd(ctx, "ATS7=1") == M2K_OK);

  int client = test_connect_client(answer_port(ctx));
  struct linger lg = {1, 0};
  assert(setsockopt(client, SOL_SOCKET, SO_LINGER, &lg, sizeof lg) == 0);
  close(client); /* RST */
  usleep(100 * 1000);

  struct timespec t0, t1;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  push_line(ctx, "ATA");
  for (int i = 0; i < 40 && strstr(outbuf, "NO CARRIER") == NULL; i++)
    step_once(ctx);
  clock_gettime(CLOCK_MONOTONIC, &t1);
  double elapsed = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
  assert(elapsed < 3.0); /* never wedged in a blocking accept() */
  assert(strstr(outbuf, "NO CARRIER") != NULL);
  assert(!m2k_is_online(ctx));

  /* Listener still healthy for a well-behaved caller. */
  int c2 = test_connect_client(answer_port(ctx));
  out_reset();
  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));
  close(c2);
  m2k_free(ctx);
}

static void
write_bytewise(m2k_t *ctx, const char *s)
{
  for (; *s; s++)
  {
    size_t consumed = 0;
    assert(m2k_write_from_app(ctx, s, 1, &consumed) == M2K_OK);
    assert(consumed == 1);
  }
}

/* Real guard-time +++ escape through escSeqHandle — m2k_escape() used
   elsewhere bypasses the detector entirely, so this is its only
   coverage. S12=5 → 100 ms guard windows keep the test fast. */
static void
test_plus_escape_guard_time(void)
{
  m2k_t *ctx = new_answer_ctx();
  assert(m2k_atcmd(ctx, "ATS12=5") == M2K_OK);
  int client = test_connect_client(answer_port(ctx));
  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));

  /* +++ with no preceding guard silence must NOT escape. */
  size_t consumed = 0;
  assert(m2k_write_from_app(ctx, "x", 1, &consumed) == M2K_OK);
  assert(m2k_write_from_app(ctx, "+++", 3, &consumed) == M2K_OK);
  for (int i = 0; i < 5; i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));

  /* Guard silence, then +++, then trailing silence: escapes to CMD
     with OK; the connection itself stays up. */
  out_reset();
  usleep(150 * 1000);
  assert(m2k_write_from_app(ctx, "+++", 3, &consumed) == M2K_OK);
  for (int i = 0; i < 30 && m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(!m2k_is_online(ctx));
  assert(m2k_has_carrier(ctx));
  assert(strstr(outbuf, "OK") != NULL);

  /* ATO returns to the same connection. */
  out_reset();
  push_line(ctx, "ATO");
  for (int i = 0; i < 20 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));
  assert(strstr(outbuf, "CONNECT") != NULL);

  /* A UART host writes one byte at a time, and several can queue before
     the next step. Data right before the +++ still blocks the escape... */
  usleep(150 * 1000);
  write_bytewise(ctx, "x+++");
  step_once(ctx);
  usleep(150 * 1000);
  for (int i = 0; i < 5; i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));

  /* ...and silence before it still allows one. */
  write_bytewise(ctx, "+++");
  for (int i = 0; i < 30 && m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(!m2k_is_online(ctx));
  assert(m2k_has_carrier(ctx));

  close(client);
  m2k_free(ctx);
}

/* Bytes can wait unread for a while, so the guard has to be measured from
   when each one arrived, not from when its batch did. */
static void
test_plus_escape_times_each_byte(void)
{
  m2k_t *ctx = new_answer_ctx();
  assert(m2k_atcmd(ctx, "ATS12=10") == M2K_OK); /* 200 ms */
  int client = test_connect_client(answer_port(ctx));
  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));

  /* Trailing guard runs from the last '+', not the first. */
  usleep(250 * 1000);
  write_bytewise(ctx, "+");
  usleep(150 * 1000);
  write_bytewise(ctx, "++");
  test_step_nowait(ctx);
  usleep(80 * 1000);
  test_step_nowait(ctx);
  assert(m2k_is_online(ctx));
  write_bytewise(ctx, "x"); /* cancels it */
  test_step_nowait(ctx);

  /* So does data that arrived inside the guard but was not read until
     after it. */
  usleep(250 * 1000);
  write_bytewise(ctx, "+++");
  test_step_nowait(ctx);
  usleep(100 * 1000);
  write_bytewise(ctx, "x");
  usleep(150 * 1000);
  test_step_nowait(ctx);
  assert(m2k_is_online(ctx));

  /* Silence counts even when older data is still unread. */
  write_bytewise(ctx, "abc");
  usleep(250 * 1000);
  write_bytewise(ctx, "+++");
  for (int i = 0; i < 30 && m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(!m2k_is_online(ctx));

  /* S12=0 means no guard, so +++ may follow data directly. */
  assert(m2k_atcmd(ctx, "ATS12=0") == M2K_OK);
  push_line(ctx, "ATO");
  for (int i = 0; i < 20 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));
  size_t consumed = 0;
  assert(m2k_write_from_app(ctx, "bye+++", 6, &consumed) == M2K_OK);
  for (int i = 0; i < 10 && m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(!m2k_is_online(ctx));

  close(client);
  m2k_free(ctx);
}

/* A command sent after the trailing guard has to run even when the host
   was slow to step: either not since before the +++, or not since the
   +++ was read. */
static void
test_plus_escape_then_late_command(void)
{
  for (int step_after_plus = 0; step_after_plus <= 1; step_after_plus++)
  {
    m2k_t *ctx = new_answer_ctx();
    assert(m2k_atcmd(ctx, "ATS12=5") == M2K_OK); /* 100 ms */
    int client = test_connect_client(answer_port(ctx));
    push_line(ctx, "ATA");
    for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
      step_once(ctx);
    assert(m2k_is_online(ctx));

    usleep(150 * 1000);
    write_bytewise(ctx, "+++");
    if (step_after_plus)
      test_step_nowait(ctx);
    usleep(150 * 1000);
    push_line(ctx, "ATH");
    for (int i = 0; i < 10; i++)
      test_step_nowait(ctx);
    if (m2k_has_carrier(ctx))
      fprintf(stderr, "ATH lost, step_after_plus=%d\n", step_after_plus);
    assert(!m2k_has_carrier(ctx));

    close(client);
    m2k_free(ctx);
  }
}

/* The peer can hang up while the trailing guard is still running. That
   must not carry over and drop the next call to CMD. */
static void
test_plus_escape_pending_at_hangup(void)
{
  m2k_t *ctx = new_answer_ctx();
  assert(m2k_atcmd(ctx, "ATS12=10") == M2K_OK); /* 200 ms */
  int client = test_connect_client(answer_port(ctx));
  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));

  usleep(250 * 1000);
  write_bytewise(ctx, "+++");
  test_step_nowait(ctx);
  assert(ctx->escSeq.checkSilence);
  close(client);
  for (int i = 0; i < 50 && m2k_has_carrier(ctx); i++)
    test_step_nowait(ctx);
  assert(!m2k_has_carrier(ctx));
  usleep(250 * 1000);

  client = test_connect_client(answer_port(ctx));
  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));
  for (int i = 0; i < 5; i++)
    test_step_nowait(ctx);
  assert(m2k_is_online(ctx));

  close(client);
  m2k_free(ctx);
}

/* socket() and accept() return 0 in a host started with stdin closed.
   Such a call is live and must relay like any other. */
static void
test_call_on_fd_0_relays(void)
{
  m2k_t *ctx = new_answer_ctx();
  int client = test_connect_client(answer_port(ctx));
  int saved = dup(0);
  close(0);
  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));
  assert(ctx->sock.conn.fd == 0);

  out_reset();
  assert(send(client, "hello", 5, 0) == 5);
  for (int i = 0; i < 20 && !strstr(outbuf, "hello"); i++)
    step_once(ctx);
  assert(strstr(outbuf, "hello"));

  close(client);
  m2k_free(ctx);
  close(0);
  if (saved >= 0)
  {
    dup2(saved, 0);
    close(saved);
  }
}

/* &D2 semantics: dropping DTR with a live connection hangs up; raising
   it again leaves the line answerable. */
static void
test_dtr_drop_hangs_up(void)
{
  m2k_t *ctx = new_answer_ctx();
  int client = test_connect_client(answer_port(ctx));
  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));

  m2k_set_dtr(ctx, 0);
  /* Before the next step the closed socket must not be offered (its fd
     is 0, the host's stdin), and a blocking host must not wait. */
  struct pollfd fds[M2K_MAX_POLLFDS];
  size_t nfds = M2K_MAX_POLLFDS;
  int timeout_ms = -1;
  assert(m2k_get_pollfds(ctx, fds, &nfds, &timeout_ms) == M2K_OK);
  assert(nfds == 0);
  assert(timeout_ms == 0);
  for (int i = 0; i < 20 && (m2k_has_carrier(ctx) || m2k_is_online(ctx)); i++)
    step_once(ctx);
  assert(!m2k_has_carrier(ctx));
  assert(!m2k_is_online(ctx));

  /* Peer sees EOF, not silence. */
  char rb[4];
  ssize_t got = -1;
  for (int i = 0; i < 50 && got < 0; i++)
  {
    got = recv(client, rb, sizeof rb, MSG_DONTWAIT);
    if (got < 0)
      usleep(20000);
  }
  assert(got == 0);
  close(client);

  m2k_set_dtr(ctx, 1);
  int c2 = test_connect_client(answer_port(ctx));
  out_reset();
  push_line(ctx, "ATA");
  for (int i = 0; i < 50 && !m2k_is_online(ctx); i++)
    step_once(ctx);
  assert(m2k_is_online(ctx));
  close(c2);
  m2k_free(ctx);
}

/* Like new_answer_ctx but WITHOUT %R1 — the telnet IAC relay stays live. */
static m2k_t *
new_telnet_answer_ctx(void)
{
  m2k_t *ctx = m2k_new();
  assert(ctx);
  assert(m2k_setup_app_io(ctx) == M2K_OK);
  /* Request binary both ways so the peer's WILL BINARY is accepted
     deterministically (the %B default depends on BINMODE_AS_DEFAULT). */
  assert(m2k_atcmd(ctx, "AT%B0=1%B1=1") == M2K_OK);
  assert(m2k_setup_answer(ctx, "0") == M2K_OK);
  return ctx;
}

/* Regression guard: sockReadLoop's IAC stream parser state used to be
   function-local statics, shared across every context. Two interleaved
   online contexts — one paused mid-IAC — corrupted each other: the
   other ctx's payload byte was swallowed as a telnet command. State now
   lives in ctx->srl. */
static void
test_iac_parser_multi_ctx_isolation(void)
{
  m2k_t *a = new_telnet_answer_ctx();
  m2k_t *b = new_telnet_answer_ctx();
  int ca = test_connect_client(answer_port(a));
  int cb = test_connect_client(answer_port(b));

  char abuf[2048] = "", bbuf[2048] = "";
  size_t alen = 0, blen = 0;

  size_t consumed = 0;
  assert(m2k_write_from_app(a, "ATA\r", 4, &consumed) == M2K_OK);
  assert(m2k_write_from_app(b, "ATA\r", 4, &consumed) == M2K_OK);
  for (int i = 0; i < 50 && !(m2k_is_online(a) && m2k_is_online(b)); i++)
  {
    test_step_drain(a, abuf, sizeof abuf, &alen);
    test_step_drain(b, bbuf, sizeof bbuf, &blen);
  }
  assert(m2k_is_online(a) && m2k_is_online(b));

  /* Park ctx A mid-IAC: a lone IAC byte, nothing else. */
  assert(send(ca, "\xff", 1, 0) == 1);
  for (int i = 0; i < 10; i++)
    test_step_drain(a, abuf, sizeof abuf, &alen);

  /* Now ctx B receives a plain payload byte. With shared parser state
     it was consumed as a telnet command; it must reach B's app. */
  alen = blen = 0; abuf[0] = bbuf[0] = '\0';
  assert(send(cb, "X", 1, 0) == 1);
  for (int i = 0; i < 20 && strchr(bbuf, 'X') == NULL; i++)
    test_step_drain(b, bbuf, sizeof bbuf, &blen);
  assert(strchr(bbuf, 'X') != NULL);

  /* And ctx A's suspended sequence still completes correctly: the rest
     of "IAC WILL BINARY" arrives, negotiation lands in A's state. */
  assert(send(ca, "\xfb\x00", 2, 0) == 2); /* WILL TELOPT_BINARY */
  for (int i = 0; i < 20 && !a->telOpt.binrecv; i++)
    test_step_drain(a, abuf, sizeof abuf, &alen);
  assert(a->telOpt.stTab[TELOPT_BINARY]->remote.state == 1);
  assert(a->telOpt.binrecv == 1);
  /* B's negotiation state must be untouched by A's traffic. */
  assert(b->telOpt.binrecv == 0);

  close(ca);
  close(cb);
  m2k_free(a);
  m2k_free(b);
}

int
main(void)
{
  test_setup_answer_binds();
  test_ata_lexes();
  test_ata_no_listener_errors();
  test_ata_accepts_pending_caller();
  test_ata_no_caller_s7_zero_nocarrier();
  test_ata_s7_timeout_nocarrier();
  test_second_call_after_hangup();
  test_ring_emitted_for_pending_caller();
  test_ring_count_tracks_pending_call();
  test_ring_count_cleared_by_outbound_dial();
  test_ring_count_ignores_dte_written_s1();
  test_failed_dial_keeps_ring_cadence();
  test_s0_auto_answer();
  test_ath_keeps_listener();
  test_aborted_caller_does_not_hang();
  test_iac_parser_multi_ctx_isolation();
  test_plus_escape_guard_time();
  test_plus_escape_times_each_byte();
  test_plus_escape_then_late_command();
  test_plus_escape_pending_at_hangup();
  test_call_on_fd_0_relays();
  test_dtr_drop_hangs_up();
  return 0;
}
