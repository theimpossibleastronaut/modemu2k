/* m2k_step.c — the steppable state machine: relay loops, command-mode
   input, app-IO, poll-set builders, per-state iterators, and the
   public m2k_get_pollfds/m2k_step/m2k_run surface. Split out of
   m2k_api.c (issue #71). */

#include <assert.h>
#include <arpa/telnet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include "m2k_private.h"
#include "m2k_ctx.h"

/* ── relay helpers (moved from main.c) ───────────────────────────── */

/* socket input processing loop — IAC stream parser state lives in
   ctx->srl so coexisting contexts (and successive connections) don't
   share or inherit it. */
enum
{
  SRL_NORM,
  SRL_IAC,
  SRL_CMD,
  SRL_SB,
  SRL_SBC,
  SRL_SBS,
  SRL_SBI
};

static void
sockReadLoop(m2k_t *ctx, st_sock *sock)
{
  int c;

  if (ctx->atcmd.pr)
  {
    while ((c = getSock1(ctx)) >= 0)
      putTty1(ctx, c);
  }
  else
  {
    while ((c = getSock1(ctx)) >= 0)
    {
      switch (ctx->srl.state)
      {
      case SRL_IAC:
        switch (c)
        {
        case WILL:
        case WONT:
        case DO:
        case DONT:
          ctx->srl.cmd = c;
          ctx->srl.state = SRL_CMD;
          break;
        case IAC:
          putTty1(ctx, c);
          ctx->srl.state = SRL_NORM;
          break;
        case SB:
          ctx->srl.state = SRL_SB;
          break;
        default:
          ctx->srl.state = SRL_NORM;
          telOptPrintCmd(ctx, "<", c);
        }
        break;
      case SRL_CMD:
        if (telOptHandle(ctx, ctx->srl.cmd, c))
          sock->alive = 0;
        ctx->srl.state = SRL_NORM;
        break;
      case SRL_SB:
        ctx->srl.opt = c;
        ctx->srl.state = SRL_SBC;
        break;
      case SRL_SBC:
        ctx->srl.state = (c == TELQUAL_SEND) ? SRL_SBS : SRL_NORM;
        break;
      case SRL_SBS:
        ctx->srl.state = (c == IAC) ? SRL_SBI : SRL_NORM;
        break;
      case SRL_SBI:
        if (telOptSBHandle(ctx, ctx->srl.opt) != 0)
          m2k_log(ctx, M2K_LOG_DEBUG, "unhandled telnet SB option %d\n",
                  ctx->srl.opt);
        ctx->srl.state = SRL_NORM;
        break;
      default:
        if (c == IAC)
          ctx->srl.state = SRL_IAC;
        else
          putTty1(ctx, c);
      }
    }
  }
}


/* escape-sequence (+++) detection — state lives in ctx->escSeq so two
   coexisting m2k_t instances don't share/corrupt timing. */

void
escSeqReset(m2k_t *ctx)
{
  ctx->escSeq.state = ESH_NORM;
  ctx->escSeq.checkSilence = 0;
}

static int
s12timePassed(m2k_t *ctx, const struct timeval *t1p, const struct timeval *t2p)
{
  struct timeval t;

  timevalSet10ms(&t, ctx->atcmd.s[12] * 2);
  timevalAdd(&t, t2p);
  return (timevalCmp(t1p, &t) > 0);
}

static void
escSeqHandle(m2k_t *ctx, int c)
{
  struct m2k_escseq *es = &ctx->escSeq;
  /* S12=0 turns the guard off, so timing must not rule anything out. */
  const bool guard = ctx->atcmd.s[12] != 0;
  switch (es->state)
  {
  case ESH_P1:
    if (c == CHAR_ESC(ctx) &&
        !(guard && s12timePassed(ctx, &ctx->tty.bufR.newT, &es->plus1T)))
      es->state = ESH_P2;
    else
      es->state = ESH_NORM;
    break;
  case ESH_P2:
    if (c == CHAR_ESC(ctx) &&
        !(guard && s12timePassed(ctx, &ctx->tty.bufR.newT, &es->plus1T)))
    {
      es->checkSilence = 1;
      timevalSet10ms(&es->expireT, ctx->atcmd.s[12] * 2);
      timevalAdd(&es->expireT, &ctx->tty.bufR.newT);
      es->state = ESH_P3;
      verboseOut(ctx, VERB_BYTES, "+++ seen; escape arms after guard silence\r\n");
    }
    else
      es->state = ESH_NORM;
    break;
  case ESH_P3:
    es->checkSilence = 0;
    es->state = ESH_NORM;
    /* fall through — same as ESH_NORM first-char logic */
    /* FALLTHROUGH */
  case ESH_NORM:
    if (c == CHAR_ESC(ctx) &&
        (!guard || s12timePassed(ctx, &ctx->tty.bufR.newT, &ctx->tty.bufR.prevT)))
    {
      es->plus1T = ctx->tty.bufR.newT;
      es->state = ESH_P1;
    }
  }
}


/* line buffer (for non-SGA mode) — state lives in ctx->lineBuf. */

#define lineBufReset(ctx) ((ctx)->lineBuf.ptr = (ctx)->lineBuf.buf)
#define putLine1(ctx, c)                                       \
  do                                                           \
  {                                                            \
    struct m2k_linebuf *_lb = &(ctx)->lineBuf;                 \
    if (_lb->ptr < _lb->buf + LINEBUF_SIZE) *_lb->ptr++ = (c); \
  } while (0)
#define lineBufBS(ctx)                         \
  do                                           \
  {                                            \
    struct m2k_linebuf *_lb = &(ctx)->lineBuf; \
    if (_lb->ptr > _lb->buf) _lb->ptr--;       \
  } while (0)


/* True if the next unread DTE byte arrived before the trailing guard of a
   +++ ran out, which makes it data that cancels the escape. An equal time
   is the rest of the same write when S12=0. */
static bool
nextTtyInGuard(m2k_t *ctx)
{
  struct st_ttyBufR *b = &ctx->tty.bufR;

  return ttyBufRHasData(ctx) &&
         timevalCmp(&b->at[b->ptr - b->buf], &ctx->escSeq.expireT) <= 0;
}

/* True once a +++ and its trailing guard are complete. Call it after
   waiting for input and before reading any, so that what is typed after
   the guard is left for command mode. */
static bool
escGuardOver(m2k_t *ctx)
{
  if (!ctx->escSeq.checkSilence)
    return false;
  if (nextTtyInGuard(ctx))
  {
    escSeqReset(ctx);
    return false;
  }
  if (timevalRemainingMs(&ctx->escSeq.expireT) > 0)
    return false;
  ctx->escSeq.checkSilence = 0;
  return true;
}

/* Next DTE byte to relay, or -1 if there is none, the socket buffer is
   full, or the byte came after a +++ and its trailing guard. That last
   one is command input: onlineIter escapes and CMD reads it. App-I/O mode
   only: what is read off a TTY was already waiting before the guard ended. */
static int
getTtyOnline(m2k_t *ctx)
{
  if (!sockBufWReady(ctx))
    return -1;
  if (ctx->step.app_io && ctx->escSeq.checkSilence && ctx->atcmd.s[12] != 0 &&
      !nextTtyInGuard(ctx))
    return -1;
  return getTty1(ctx);
}

/* TTY input processing loop */
static void
ttyReadLoop(m2k_t *ctx)
{
  int c;

  if (ctx->atcmd.pr)
  {
    while ((c = getTtyOnline(ctx)) >= 0)
    {
      putSock1(ctx, c);
      escSeqHandle(ctx, c);
    }
  }
  else if (ctx->telOpt.sgasend)
  {
    while ((c = getTtyOnline(ctx)) >= 0)
    {
      if (c == IAC)
        putSock1(ctx, IAC);
      putSock1(ctx, c);
      escSeqHandle(ctx, c);
    }
  }
  else
  {
    /* Same flow-control gate as the two branches above. Line mode can
       emit two socket bytes per input byte (CR becomes CRLF), so a
       full DTE buffer overshoots the headroom putSock1() keeps past
       the soft limit, and the excess is dropped rather than sent. */
    while ((c = getTtyOnline(ctx)) >= 0)
    {
      putTty1(ctx, c);
      if (c == CHAR_CR(ctx))
      {
        putTty1(ctx, CHAR_LF(ctx));
        putSockN(ctx, ctx->lineBuf.buf, ctx->lineBuf.ptr - ctx->lineBuf.buf);
        putSock1(ctx, '\r');
        putSock1(ctx, '\n');
        lineBufReset(ctx);
      }
      else if (c == CHAR_LF(ctx))
      {
        /* ignore LFs */
      }
      else if (c == CHAR_BS(ctx))
      {
        lineBufBS(ctx);
      }
      else
      {
        if (c == IAC)
          putLine1(ctx, IAC);
        putLine1(ctx, c);
      }
      escSeqHandle(ctx, c);
    }
  }
}


/* online mode relay loop — returns 0=connection lost, 1=+++ escape.
   Non-static: the deprecated m2k_online() in m2k_api.c still calls it. */
int
onlineMode(m2k_t *ctx, st_sock *sock)
{
  fd_set rfds, wfds;
  struct timeval t;

  sockBufRReset(ctx);
  sockBufWReset(ctx);
  ttyBufRReset(ctx);
  lineBufReset(ctx);
  escSeqReset(ctx);
  ctx->srl.state = SRL_NORM; /* don't inherit mid-IAC state from a
                                 previous connection */

  if (!ctx->telOpt.sentReqs && !ctx->atcmd.pr)
    telOptSendReqs(ctx);

  t.tv_sec = 0;
  while (sock->alive)
  {
    struct timeval *tp;

    FD_ZERO(&rfds);
    FD_ZERO(&wfds);

    if (ttyBufWReady(ctx))
      FD_SET(sock->fd, &rfds);
    if (sockBufWHasData(ctx))
      FD_SET(sock->fd, &wfds);
    if (sockBufWReady(ctx) && !ttyBufRHasData(ctx))
      FD_SET(ctx->tty.rfd, &rfds);
    if (ttyBufWHasData(ctx))
      FD_SET(ctx->tty.wfd, &wfds);

    if (ctx->escSeq.checkSilence)
    {
      int ms = timevalRemainingMs(&ctx->escSeq.expireT);
      t.tv_sec = ms / 1000;
      t.tv_usec = (ms % 1000) * 1000;
      tp = &t;
    }
    else
    {
      tp = NULL;
    }

    if (select(sock->fd + 1, &rfds, &wfds, NULL, tp) < 0)
    {
      if (errno != EINTR)
        m2k_log(ctx, M2K_LOG_ERROR, "select(): %s\n", strerror(errno));
      continue;
    }
    if (escGuardOver(ctx))
      return 1;

    if (FD_ISSET(sock->fd, &wfds))
    {
      sockBufWrite(ctx, sock);
      if (sock->alive && ttyBufRHasData(ctx) && sockBufWReady(ctx))
        ttyReadLoop(ctx);
    }
    if (FD_ISSET(ctx->tty.wfd, &wfds))
    {
      if (ttyBufWrite(ctx, sock) != M2K_OK)
        break;
    }
    if (FD_ISSET(sock->fd, &rfds))
    {
      sockBufRead(ctx, sock);
      sockReadLoop(ctx, sock);
    }
    if (FD_ISSET(ctx->tty.rfd, &rfds))
    {
      if (ttyBufRead(ctx, sock) != M2K_OK)
        break;
      ttyReadLoop(ctx);
    }
  }
  sockShutdown(sock);
  return 0;
}


/* output modem result code to tty */
void
putTtyCmdstat(m2k_t *ctx, Cmdstat s)
{
  static const char *cmdstatStr[] = {
    "OK",
    "ERROR",
    "CONNECT",
    "NO CARRIER",
    "",
    "",
    "",
    "",
    "", /* CMDST_ATA — never printed */
    "RING",
  };

  putTty1(ctx, CHAR_CR(ctx));
  putTty1(ctx, CHAR_LF(ctx));
  putTtyN(ctx, cmdstatStr[s], strlen(cmdstatStr[s]));

  if (s == CMDST_CONNECT)
  {
    static const char msg_escape_seq[] = "To escape to command mode, use '+++'.";
    static const char msg_return_online[] = "Use ATO to return to online mode.";

    putTty1(ctx, CHAR_CR(ctx));
    putTty1(ctx, CHAR_LF(ctx));
    putTtyN(ctx, msg_escape_seq, sizeof msg_escape_seq - 1);

    putTty1(ctx, CHAR_CR(ctx));
    putTty1(ctx, CHAR_LF(ctx));
    putTtyN(ctx, msg_return_online, sizeof msg_return_online - 1);
  }

  putTty1(ctx, CHAR_CR(ctx));
  putTty1(ctx, CHAR_LF(ctx));
}


void
cmdBufReset(struct m2k_cmdbuf *x)
{
  x->ptr = x->buf;
  x->eol = 0;
}


m2k_err_t
m2k_escape(m2k_t *ctx)
{
  if (ctx->step.state == M2K_STATE_ONLINE)
    ctx->step.escape_req = true;
  return M2K_OK;
}

/* ── Command mode (moved from main.c) ───────────────────────────── */

/* struct m2k_cmdbuf is defined in m2k_private.h so the m2k_t context
   can embed one for the steppable m2k_step() API. */

static void
putCmd1(const int c, struct m2k_cmdbuf *cmdBuf)
{
  if (cmdBuf->ptr < cmdBuf->buf + CMDBUF_MAX)
    *cmdBuf->ptr++ = c;
}

static void
cmdBufBS(struct m2k_cmdbuf *cmdBuf)
{
  if (cmdBuf->ptr > cmdBuf->buf)
    cmdBuf->ptr--;
}

static void
cmdReadLoop(m2k_t *ctx, struct m2k_cmdbuf *cmdBuf)
{
  int c;

  while ((c = getTty1(ctx)) >= 0)
  {
    if (c == 0x03) /* Ctrl-C (ETX) */
    {
      if (ctx->step.intr_armed && !ctx->step.app_io)
      {
        ctx->step.quit_req = true;
        ctx->step.intr_armed = false;
        return;
      }
      ctx->step.intr_armed = true;
      cmdBufReset(cmdBuf);
      continue;
    }
    ctx->step.intr_armed = false;
    putTty1(ctx, c);
    if (c == CHAR_CR(ctx))
    {
      cmdBuf->eol = 1;
      *cmdBuf->ptr = '\0';
      return;
    }
    else if (c == CHAR_BS(ctx))
      cmdBufBS(cmdBuf);
    else if (c < ' ' || c == 127)
      ; /* ignore */
    else
      putCmd1(c, cmdBuf);
  }
}

/* cmdMode and onlineMode are now expressed via the cmdPollfds/cmdIter
   and onlinePollfds/onlineIter primitives further below (used by
   m2k_step). m2k_online() still calls the legacy onlineMode wrapper
   because the public m2k_dial/m2k_online surface is synchronous. */


/* ── App-IO (embed) data path ──────────────────────────────────── */

m2k_err_t
m2k_write_from_app(m2k_t *ctx, const void *buf, size_t len, size_t *consumed)
{
  *consumed = 0;
  if (!ctx->step.app_io)
  {
    m2k_err_set(ctx, "m2k_write_from_app: not in app-I/O mode (call m2k_setup_app_io first)\n");
    return M2K_ERR_PTY;
  }
  if (len == 0)
    return M2K_OK;

  size_t residue = ctx->tty.bufR.end - ctx->tty.bufR.ptr;
  size_t cap = sizeof(ctx->tty.bufR.buf);
  if (residue >= cap)
  {
    m2k_err_set(ctx, "m2k_write_from_app: TTY read buffer full (%zu bytes pending)\n",
                residue);
    return M2K_ERR_WOULDBLOCK;
  }
  size_t room = cap - residue;
  size_t take = len < room ? len : room;

  if (residue && ctx->tty.bufR.ptr != ctx->tty.bufR.buf)
  {
    memmove(ctx->tty.bufR.at, ctx->tty.bufR.at + (ctx->tty.bufR.ptr - ctx->tty.bufR.buf),
            residue * sizeof ctx->tty.bufR.at[0]);
    memmove(ctx->tty.bufR.buf, ctx->tty.bufR.ptr, residue);
  }
  memcpy(ctx->tty.bufR.buf + residue, buf, take);
  ctx->tty.bufR.ptr = ctx->tty.bufR.buf;
  ctx->tty.bufR.end = ctx->tty.bufR.buf + residue + take;
  ttyBufRStamp(ctx, residue);
  *consumed = take;
  return M2K_OK;
}

m2k_err_t
m2k_read_to_app(m2k_t *ctx, void *buf, size_t max, size_t *len_out)
{
  if (!ctx->step.app_io)
  {
    *len_out = 0;
    return M2K_ERR_PTY;
  }
  size_t available = ctx->tty.bufW.ptr - ctx->tty.bufW.top;
  size_t n = available < max ? available : max;
  if (n)
    memcpy(buf, ctx->tty.bufW.top, n);
  ctx->tty.bufW.top += n;
  if (ctx->tty.bufW.top >= ctx->tty.bufW.ptr)
  {
    /* Buffer fully drained — rewind to make room for new output. */
    ctx->tty.bufW.ptr = ctx->tty.bufW.top = ctx->tty.bufW.buf;
    ctx->tty.bufW.stop = 0;
  }
  *len_out = n;
  return M2K_OK;
}

int
m2k_has_pending_output(const m2k_t *ctx)
{
  if (!ctx || !ctx->step.app_io)
    return 0;
  return ctx->tty.bufW.ptr > ctx->tty.bufW.top;
}

size_t
m2k_pending_to_dte(const m2k_t *ctx)
{
  if (!ctx)
    return 0;
  return (size_t) (ctx->tty.bufW.ptr - ctx->tty.bufW.top);
}

size_t
m2k_pending_to_line(const m2k_t *ctx)
{
  if (!ctx)
    return 0;
  size_t n = (size_t) (ctx->tty.bufR.end - ctx->tty.bufR.ptr);
  /* A dead socket's queue can never be sent. m2k_hangup() and a DTR
     drop close it outside m2k_step(), so sockBufWDropIfDead() may not
     get to run before the host next asks. */
  if (ctx->sock.conn.alive)
    n += (size_t) (ctx->sock.bufW.ptr - ctx->sock.bufW.top);
  return n;
}

/* ── Steppable event-loop API ────────────────────────────────────────
   m2k_run() is a poll()-driven wrapper over m2k_get_pollfds + m2k_step.

       CMD    ── ATD (alive=0) ──▶ (dial inline) ──▶ ONLINE on success
                                                  ──▶ CMD on dial fail
       CMD    ── ATO (alive=1) ──▶ ONLINE
       CMD    ── ATA (caller)   ──▶ ONLINE (CONNECT)
       CMD    ── ATA (none)     ──▶ ANSWER (wait ≤ S7)
       ANSWER ── caller arrives ──▶ ONLINE (CONNECT)
       ANSWER ── S7 / keypress  ──▶ CMD (NO CARRIER)
       CMD    ── PTY closed    ──▶ DONE
       ONLINE ── +++ escape    ──▶ CMD
       ONLINE ── sock dead     ──▶ CMD
       ONLINE ── PTY closed    ──▶ DONE                                 */

static const char *
stepStateName(m2k_step_state s)
{
  switch (s)
  {
  case M2K_STATE_CMD:
    return "CMD";
  case M2K_STATE_DIAL:
    return "DIAL";
  case M2K_STATE_ANSWER:
    return "ANSWER";
  case M2K_STATE_ONLINE:
    return "ONLINE";
  case M2K_STATE_DONE:
    return "DONE";
  }
  return "?";
}

/* A +++ escape leaves the call up with bytes still queued for the peer,
   and CMD keeps flushing them (cmdPollfds/cmdIter) so ATO can resume
   with nothing lost. Once the socket is gone there is nothing left to
   send them on, so they go: otherwise m2k_pending_to_line() reports a
   count that can never reach zero and a host watching it for a
   transmit-empty bit holds that bit off forever. Called on entry to CMD
   and again each iteration, because ATH and ATZ close the connection
   from inside CMD, without another state transition. */
static void
sockBufWDropIfDead(m2k_t *ctx)
{
  if (!ctx->sock.conn.alive && sockBufWHasData(ctx))
    sockBufWReset(ctx);
}

/* @param keep_input leave unread DTE input for CMD to parse, rather than
   discarding it. */
static void
stepEnterCmd(m2k_t *ctx, bool keep_input)
{
  verboseOut(ctx, VERB_MISC, "state: %s -> CMD\r\n", stepStateName(ctx->step.state));
  cmdBufReset(&ctx->step.cmdbuf);
  if (!keep_input)
    ttyBufRReset(ctx);
  sockBufWDropIfDead(ctx);
  ctx->step.state = M2K_STATE_CMD;
}

/* @param resume ATO returning to a call that is still up, rather than a
   new connection. The socket buffers carry that call's traffic, so they
   survive: what the DTE queued before the escape is still owed to the
   peer, and what the peer sent is still owed to the DTE. A fresh call
   must not inherit either. */
static void
stepEnterOnline(m2k_t *ctx, int resume)
{
  verboseOut(ctx, VERB_MISC, "state: %s -> ONLINE\r\n", stepStateName(ctx->step.state));
  if (!resume)
  {
    sockBufRReset(ctx);
    sockBufWReset(ctx);
    /* Don't inherit mid-IAC state from a previous connection. On a
       resume it is this connection's own state, and sock.bufR may hold
       bytes from the middle of a sequence, so clearing it would
       misdecode them. */
    ctx->srl.state = SRL_NORM;
  }
  ttyBufRReset(ctx);
  lineBufReset(ctx);
  escSeqReset(ctx);
  /* Nothing is ringing once a call is up, whichever way we got here.
     Every path lands here: an answered call, and a dial that connected
     either asynchronously (via stepEnterDial) or immediately, which
     skips stepEnterDial altogether. */
  ctx->answer.rings = 0;
  if (!ctx->telOpt.sentReqs && !ctx->atcmd.pr)
    telOptSendReqs(ctx);
  putTtyCmdstat(ctx, CMDST_CONNECT);
  ctx->step.state = M2K_STATE_ONLINE;
}

static void
stepEnterDial(m2k_t *ctx)
{
  verboseOut(ctx, VERB_MISC, "state: %s -> DIAL\r\n", stepStateName(ctx->step.state));
  /* Drop any pending TTY input — semantics of going off-hook. */
  ttyBufRReset(ctx);
  /* Off-hook ends any inbound ring cycle, so a stale count cannot hold
     RI asserted for the whole outbound call. S1 is left alone: it also
     gates the RING cadence in cmdRingCheck(), and zeroing it would
     restart the auto-answer countdown for a caller still waiting. */
  ctx->answer.rings = 0;
  cmdBufReset(&ctx->step.cmdbuf);
  ctx->step.state = M2K_STATE_DIAL;
}

static void
stepEnterAnswer(m2k_t *ctx)
{
  verboseOut(ctx, VERB_MISC, "state: %s -> ANSWER\r\n", stepStateName(ctx->step.state));
  /* Drop any pending TTY input — semantics of going off-hook. */
  ttyBufRReset(ctx);
  cmdBufReset(&ctx->step.cmdbuf);
  gettimeofday(&ctx->answer.deadline, NULL);
  ctx->answer.deadline.tv_sec += ctx->atcmd.s[7];
  ctx->step.state = M2K_STATE_ANSWER;
}

m2k_err_t
m2k_hangup(m2k_t *ctx)
{
  /* Abort a dial-in-progress so the host can recover the context
     without waiting out the S7 timeout. */
  if (ctx->step.state == M2K_STATE_DIAL)
  {
    m2k_sockDialAbort(ctx, &ctx->sock.conn);
    putTtyCmdstat(ctx, CMDST_NOCARRIER);
    stepEnterCmd(ctx, false);
    return M2K_OK;
  }
  if (ctx->step.state == M2K_STATE_ANSWER)
  {
    putTtyCmdstat(ctx, CMDST_NOCARRIER);
    stepEnterCmd(ctx, false);
    return M2K_OK;
  }
  sockShutdown(&ctx->sock.conn);
  return M2K_OK;
}

static struct pollfd *
findPollfd(struct pollfd *fds, size_t nfds, int fd)
{
  for (size_t i = 0; i < nfds; i++)
    if (fds[i].fd == fd)
      return &fds[i];
  return NULL;
}

/* POLLHUP/POLLERR fire regardless of requested events — fold them into
   the read trigger so EOF closure flows through the read path. */
#define READ_EV (POLLIN | POLLHUP | POLLERR)
#define WRITE_EV (POLLOUT | POLLERR)

/* Send whatever the poll reported the socket can take. Shared by CMD
   and ONLINE, which both drain the socket write buffer while the call
   is up. */
static void
sockFlushIfWritable(m2k_t *ctx, struct pollfd *fds, size_t nfds)
{
  st_sock *sock = &ctx->sock.conn;

  if (!sock->alive)
    return;
  struct pollfd *p = findPollfd(fds, nfds, sock->fd);
  if (p && (p->revents & WRITE_EV))
    sockBufWrite(ctx, sock);
}

/* Seconds between RING emissions while a caller waits (US ring cadence). */
#define RING_INTERVAL_SEC 6

/* One entry if rfd==wfd; else one per fd, each only when its mask is set. */
static void
appendTtyPollfds(m2k_t *ctx, struct pollfd *fds, size_t *n,
                 short read_ev, short write_ev)
{
  if (ctx->step.app_io)
    return;
  if (ctx->tty.rfd == ctx->tty.wfd)
  {
    fds[*n].fd = ctx->tty.rfd;
    fds[*n].events = read_ev | write_ev;
    fds[*n].revents = 0;
    (*n)++;
  }
  else
  {
    if (read_ev)
    {
      fds[*n].fd = ctx->tty.rfd;
      fds[*n].events = read_ev;
      fds[*n].revents = 0;
      (*n)++;
    }
    if (write_ev)
    {
      fds[*n].fd = ctx->tty.wfd;
      fds[*n].events = write_ev;
      fds[*n].revents = 0;
      (*n)++;
    }
  }
}

static void
cmdPollfds(m2k_t *ctx, struct pollfd *fds, size_t *nfds_inout, int *timeout_ms)
{
  size_t n = 0;

  if (ctx->step.app_io)
  {
    /* timeout=0 only if there's already work to do; otherwise let the
       host's poll() block on its own fds until it has bytes to push us. */
    *timeout_ms = (ttyBufRHasData(ctx) || ctx->step.cmdbuf.eol) ? 0 : -1;
  }
  else
  {
    appendTtyPollfds(ctx, fds, &n,
                     ttyBufWReady(ctx) ? POLLIN : 0,
                     ttyBufWHasData(ctx) ? POLLOUT : 0);
    *timeout_ms = -1;
  }

  /* Escaped out of a call that is still up, with bytes owed to the
     peer. ONLINE is not running to drain them, so CMD does.

     This entry and the answer-listener one below are mutually
     exclusive -- one needs a live connection, the other needs no
     connection -- which is what keeps CMD inside M2K_MAX_POLLFDS
     alongside the two TTY fds. M2K_MAX_POLLFDS is public API and sizes
     the caller's array, so a third watcher here overruns the host's
     stack, not ours. The assert below is the backstop. */
  if (ctx->sock.conn.alive && sockBufWHasData(ctx))
  {
    fds[n].fd = ctx->sock.conn.fd;
    fds[n].events = POLLOUT;
    fds[n].revents = 0;
    n++;
  }

  if (ctx->answer.fd != -1 && !ctx->sock.conn.alive)
  {
    if (ctx->atcmd.s[1] == 0)
    {
      /* No ring cycle yet — wake when a caller arrives. */
      fds[n].fd = ctx->answer.fd;
      fds[n].events = POLLIN;
      fds[n].revents = 0;
      n++;
    }
    else
    {
      /* Ring cycle in progress: the listener stays readable (level-
         triggered), so wake on the next-RING deadline instead. */
      int ms = timevalRemainingMs(&ctx->answer.ring_next);
      if (*timeout_ms < 0 || ms < *timeout_ms)
        *timeout_ms = ms;
    }
  }
  assert(n <= M2K_MAX_POLLFDS);
  *nfds_inout = n;
}

static Cmdstat
cmdDispatchIfReady(m2k_t *ctx, struct m2k_cmdbuf *cmdBuf, st_sock *sock)
{
  if (!cmdBuf->eol)
    return CMDST_OK;
  verboseOut(ctx, VERB_MISC, "dispatch: %s\r\n", (char *) cmdBuf->buf);
  Cmdstat stat = cmdLex(ctx, (char *) cmdBuf->buf, sock);
  cmdBufReset(cmdBuf);
  switch (stat)
  {
  case CMDST_ATD:
  case CMDST_ATO:
  case CMDST_ATA:
    return stat;
  case CMDST_OK:
  case CMDST_ERROR:
    putTtyCmdstat(ctx, stat);
    break;
  default:;
  }
  return CMDST_OK;
}

static Cmdstat
cmdIterBody(m2k_t *ctx, struct pollfd *fds, size_t nfds)
{
  st_sock *sock = &ctx->sock.conn;
  struct m2k_cmdbuf *cmdBuf = &ctx->step.cmdbuf;

  /* CMD doesn't read the socket, so a hangup is only seen here. Waiting
     for send() to fail kept carrier up on the BSDs and macOS
     (test_peer_reset_in_cmd_is_survivable). */
  struct pollfd *sp = sock->alive ? findPollfd(fds, nfds, sock->fd) : NULL;
  if (sp && (sp->revents & POLLHUP))
  {
    sock->alive = 0;
    verboseOut(ctx, VERB_MISC, MSG_CONNECTION_CLOSED_BY_PEER);
  }

  sockFlushIfWritable(ctx, fds, nfds);

  if (ctx->step.app_io)
  {
    for (;;)
    {
      Cmdstat s = cmdDispatchIfReady(ctx, cmdBuf, sock);
      if (s != CMDST_OK)
        return s;
      if (!ttyBufRHasData(ctx))
        return CMDST_OK;
      cmdReadLoop(ctx, cmdBuf);
      if (!cmdBuf->eol)
        return CMDST_OK;
    }
  }

  struct pollfd *p;
  p = findPollfd(fds, nfds, ctx->tty.wfd);
  if (p && (p->revents & WRITE_EV))
  {
    if (ttyBufWrite(ctx, sock) != M2K_OK)
      return CMDST_PTY_CLOSED;
    Cmdstat s = cmdDispatchIfReady(ctx, cmdBuf, sock);
    if (s != CMDST_OK)
      return s;
  }
  p = findPollfd(fds, nfds, ctx->tty.rfd);
  if (p && (p->revents & READ_EV))
  {
    if (ttyBufRead(ctx, sock) != M2K_OK)
      return CMDST_PTY_CLOSED;
    cmdReadLoop(ctx, cmdBuf);
  }
  if (ctx->step.quit_req && !ttyBufWHasData(ctx))
    return CMDST_PTY_CLOSED;
  return CMDST_OK;
}

static Cmdstat
cmdIter(m2k_t *ctx, struct pollfd *fds, size_t nfds)
{
  /* The drop has to come after the body, not before it: ATH and ATZ
     close the connection from inside the dispatch the body runs, and
     they do it without a state transition to hang the cleanup on. */
  Cmdstat s = cmdIterBody(ctx, fds, nfds);
  sockBufWDropIfDead(ctx);
  return s;
}

/* Dial mode: wait on the in-progress connect socket (POLLOUT) plus the
   TTY rfd (so a keypress can cancel the dial). Timeout is the remaining
   time until the S7 deadline. */
static void
dialPollfds(m2k_t *ctx, struct pollfd *fds, size_t *nfds_inout, int *timeout_ms)
{
  size_t n = 0;

  fds[n].fd = ctx->sock.conn.fd;
  fds[n].events = POLLOUT;
  fds[n].revents = 0;
  n++;

  /* Allow tty read so the user can cancel by typing. No write side here
     — we have nothing to emit until the dial resolves. */
  appendTtyPollfds(ctx, fds, &n, POLLIN, 0);
  *nfds_inout = n;

  *timeout_ms = timevalRemainingMs(&ctx->dial.deadline);
}

/* V.250 abort-on-input, unless turned off with %D1.

   Tolerate line terminators trailing the ATD command itself: DOS-style
   DTEs send the command line as CR LF (e.g. `echo atd... > com1`), and
   the LF arrives after dispatch, mid-DIAL. Real modem firmware ignores
   CR/LF/NUL here; only a substantive byte cancels the dial. */
static bool
inputCancelsDial(m2k_t *ctx, const uchar *buf, size_t n)
{
  if (ctx->atcmd.pd)
    return false;
  for (size_t i = 0; i < n; i++)
    if (buf[i] != '\r' && buf[i] != '\n' && buf[i] != '\0')
      return true;
  return false;
}

/* Returns 1 (connected — caller transitions to ONLINE), 0 (continue
   polling), -1 (dial failed — caller emits NOCARRIER + back to CMD). */
static int
dialIter(m2k_t *ctx, struct pollfd *fds, size_t nfds)
{
  bool cancel = false;
  if (ctx->step.app_io)
  {
    /* stepEnterDial() emptied the buffer, so all of this is new. */
    cancel = inputCancelsDial(ctx, ctx->tty.bufR.ptr,
                              ctx->tty.bufR.end - ctx->tty.bufR.ptr);
    ttyBufRReset(ctx);
  }
  else
  {
    struct pollfd *p = findPollfd(fds, nfds, ctx->tty.rfd);
    if (p && (p->revents & READ_EV))
    {
      uchar junk[64];
      ssize_t n = read(ctx->tty.rfd, junk, sizeof junk);
      if (n > 0)
        cancel = inputCancelsDial(ctx, junk, n);
      else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK &&
                          errno != EINTR))
        cancel = true; /* TTY gone (EOF/EIO): no one left to answer to. */
    }
  }
  if (cancel)
  {
    m2k_sockDialAbort(ctx, &ctx->sock.conn);
    return -1;
  }
  /* Whether the socket fired or the deadline elapsed, ask Progress. */
  return m2k_sockDialProgress(ctx, &ctx->sock.conn);
}

/* Non-blocking "is a caller waiting in the accept queue?" check. */
static int
answerPending(m2k_t *ctx)
{
  if (ctx->answer.fd == -1 || ctx->sock.conn.alive)
    return 0;
  struct pollfd p = {.fd = ctx->answer.fd, .events = POLLIN, .revents = 0};
  return poll(&p, 1, 0) == 1 && (p.revents & POLLIN);
}

/* Accept the pending caller and adopt it as the connection. Returns 0
   on success, -1 on accept failure (the listener stays bound). */
static int
answerAccept(m2k_t *ctx)
{
  int fd = m2k_sockAcceptKeep(ctx, ctx->answer.fd);
  if (fd == -1)
    return -1;
  telOptReset(ctx);
  sockInit(&ctx->sock.conn);
  ctx->sock.conn.fd = fd;
  ctx->sock.conn.alive = 1;
  ctx->atcmd.s[1] = 0; /* call answered — ring counter rests */
  return 0;
}

/* Answer mode: wait for the listener to become readable, plus the TTY
   rfd (a keypress cancels, like dial cancel). Timeout runs to the S7
   deadline. */
static void
answerPollfds(m2k_t *ctx, struct pollfd *fds, size_t *nfds_inout, int *timeout_ms)
{
  size_t n = 0;

  fds[n].fd = ctx->answer.fd;
  fds[n].events = POLLIN;
  fds[n].revents = 0;
  n++;

  /* No TTY write side here (same as dialPollfds): nothing is emitted
     until the answer resolves, so output buffered at ANSWER entry
     stalls for up to S7 seconds. */
  appendTtyPollfds(ctx, fds, &n, POLLIN, 0);
  *nfds_inout = n;

  *timeout_ms = timevalRemainingMs(&ctx->answer.deadline);
}

/* Returns 1 (accepted — caller transitions to ONLINE), 0 (continue
   polling), -1 (canceled or timed out — caller emits NOCARRIER + CMD). */
static int
answerIter(m2k_t *ctx, struct pollfd *fds, size_t nfds)
{
  if (!ctx->step.app_io)
  {
    struct pollfd *p = findPollfd(fds, nfds, ctx->tty.rfd);
    if (p && (p->revents & READ_EV))
      return -1;
  }
  struct pollfd *p = findPollfd(fds, nfds, ctx->answer.fd);
  if (p && (p->revents & READ_EV))
    return answerAccept(ctx) == 0 ? 1 : -1;

  struct timeval now;
  gettimeofday(&now, NULL);
  if (timevalCmp(&now, &ctx->answer.deadline) >= 0)
    return -1;
  return 0;
}

/* timeout_ms is driven by the +++ escape silence guard; expiry is
   detected inside onlineIter after poll returns. */
static void
onlinePollfds(m2k_t *ctx, struct pollfd *fds, size_t *nfds_inout, int *timeout_ms)
{
  st_sock *sock = &ctx->sock.conn;
  size_t n = 0;

  short sock_ev = 0;
  if (ttyBufWReady(ctx)) sock_ev |= POLLIN;
  if (sockBufWHasData(ctx)) sock_ev |= POLLOUT;
  /* m2k_hangup() closes the socket (fd 0) but leaves the move to CMD to
     the next step; offering fd 0 here would be the host's stdin. */
  /* Nor offer a socket there is nothing to do with: poll() reports POLLHUP
     even when it isn't asked for, so a loop would spin on it. */
  if (sock->alive && sock_ev)
  {
    fds[n].fd = sock->fd;
    fds[n].events = sock_ev;
    fds[n].revents = 0;
    n++;
  }

  appendTtyPollfds(ctx, fds, &n,
                   (sockBufWReady(ctx) && !ttyBufRHasData(ctx)) ? POLLIN : 0,
                   ttyBufWHasData(ctx) ? POLLOUT : 0);
  *nfds_inout = n;

  /* Compute timeout for the +++ silence guard. */
  if (!sock->alive)
  {
    *timeout_ms = 0;
  }
  else if (ctx->escSeq.checkSilence)
  {
    *timeout_ms = timevalRemainingMs(&ctx->escSeq.expireT);
  }
  else
  {
    *timeout_ms = -1;
  }
}

/* Returns 0 (continue), 1 (+++ escape elapsed or m2k_escape requested),
   -1 (sock or PTY closed). */
static int
onlineIter(m2k_t *ctx, struct pollfd *fds, size_t nfds)
{
  st_sock *sock = &ctx->sock.conn;
  struct pollfd *p;
  /* Looked up before the flush below: a failed send() clears alive, but
     what the peer already sent is still worth reading. */
  struct pollfd *sp = sock->alive ? findPollfd(fds, nfds, sock->fd) : NULL;

  if (ctx->step.escape_req)
  {
    ctx->step.escape_req = false;
    ctx->escSeq.checkSilence = 0;
    /* Unlike after a +++, what is still unread was meant for the peer. */
    ttyBufRReset(ctx);
    return 1;
  }

  if (escGuardOver(ctx))
    return 1;

  sockFlushIfWritable(ctx, fds, nfds);
  /* A flush that cleared the stop flag makes room for more DTE input. */
  if (sock->alive && ttyBufRHasData(ctx) && sockBufWReady(ctx))
    ttyReadLoop(ctx);

  if (ctx->step.app_io)
  {
    if (ttyBufRHasData(ctx))
      ttyReadLoop(ctx);
  }
  else
  {
    p = findPollfd(fds, nfds, ctx->tty.wfd);
    if (p && (p->revents & WRITE_EV))
    {
      if (ttyBufWrite(ctx, sock) != M2K_OK)
        return -1;
    }
  }

  /* POLLHUP can come with more to read than the DTE has room for. */
  if (sp && (sp->revents & READ_EV) && ttyBufWReady(ctx))
  {
    sockBufRead(ctx, sock);
    sockReadLoop(ctx, sock);
  }

  if (!ctx->step.app_io)
  {
    p = findPollfd(fds, nfds, ctx->tty.rfd);
    if (p && (p->revents & READ_EV))
    {
      if (ttyBufRead(ctx, sock) != M2K_OK)
        return -1;
      ttyReadLoop(ctx);
    }
  }
  if (!sock->alive)
    return -1;
  return 0;
}

/* RING/S0 bookkeeping for CMD state. Returns 1 when S0 auto-answer
   accepted a caller (caller transitions to ONLINE), else 0. */
static int
cmdRingCheck(m2k_t *ctx)
{
  if (ctx->answer.fd == -1 || ctx->sock.conn.alive)
    return 0;
  if (!answerPending(ctx))
  {
    ctx->atcmd.s[1] = 0; /* caller gone (or none): ring cycle over */
    ctx->answer.rings = 0;
    return 0;
  }
  struct timeval now;
  gettimeofday(&now, NULL);
  if (ctx->atcmd.s[1] != 0 && timevalCmp(&now, &ctx->answer.ring_next) < 0)
    return 0; /* between rings */
  putTtyCmdstat(ctx, CMDST_RING);
  if (ctx->atcmd.s[1] < 255)
    ctx->atcmd.s[1]++;
  if (ctx->answer.rings < 255)
    ctx->answer.rings++;
  ctx->answer.ring_next = now;
  ctx->answer.ring_next.tv_sec += RING_INTERVAL_SEC;
  if (ctx->atcmd.s[0] > 0 && ctx->atcmd.s[1] >= ctx->atcmd.s[0])
    return answerAccept(ctx) == 0;
  return 0;
}

m2k_err_t
m2k_get_pollfds(m2k_t *ctx, struct pollfd *fds, size_t *nfds_inout, int *timeout_ms)
{
  if (*nfds_inout < M2K_MAX_POLLFDS)
    return M2K_ERR_BUG;

  switch (ctx->step.state)
  {
  case M2K_STATE_CMD:
    cmdPollfds(ctx, fds, nfds_inout, timeout_ms);
    return M2K_OK;
  case M2K_STATE_DIAL:
    dialPollfds(ctx, fds, nfds_inout, timeout_ms);
    return M2K_OK;
  case M2K_STATE_ANSWER:
    answerPollfds(ctx, fds, nfds_inout, timeout_ms);
    return M2K_OK;
  case M2K_STATE_ONLINE:
    onlinePollfds(ctx, fds, nfds_inout, timeout_ms);
    return M2K_OK;
  case M2K_STATE_DONE:
    *nfds_inout = 0;
    *timeout_ms = 0;
    return M2K_OK;
  default:
    return M2K_ERR_BUG;
  }
}

m2k_err_t
m2k_step(m2k_t *ctx, struct pollfd *fds, size_t nfds)
{
  switch (ctx->step.state)
  {
  case M2K_STATE_CMD:
  {
    if (cmdRingCheck(ctx))
    {
      stepEnterOnline(ctx, 0);
      return M2K_OK;
    }
    Cmdstat s = cmdIter(ctx, fds, nfds);
    switch (s)
    {
    case CMDST_ATD:
      if (ctx->sock.conn.alive)
      {
        putTtyCmdstat(ctx, CMDST_ERROR);
        return M2K_OK;
      }
      telOptReset(ctx);
      {
        int r = m2k_sockDialStart(ctx, &ctx->sock.conn);
        if (r == 1)
        {
          stepEnterOnline(ctx, 0);
        }
        else if (r == 0)
        {
          stepEnterDial(ctx);
        }
        else
        {
          putTtyCmdstat(ctx, CMDST_NOCARRIER);
        }
      }
      return M2K_OK;
    case CMDST_ATO:
      if (!ctx->sock.conn.alive)
      {
        putTtyCmdstat(ctx, CMDST_NOCARRIER);
        return M2K_OK;
      }
      stepEnterOnline(ctx, 1); /* same call: keep its queued traffic */
      return M2K_OK;
    case CMDST_ATA:
      if (ctx->sock.conn.alive || ctx->answer.fd == -1)
      {
        putTtyCmdstat(ctx, CMDST_ERROR);
        return M2K_OK;
      }
      if (answerPending(ctx))
      {
        if (answerAccept(ctx) == 0)
          stepEnterOnline(ctx, 0);
        else
          putTtyCmdstat(ctx, CMDST_NOCARRIER);
      }
      else if (ctx->atcmd.s[7] == 0)
      {
        putTtyCmdstat(ctx, CMDST_NOCARRIER);
      }
      else
      {
        stepEnterAnswer(ctx);
      }
      return M2K_OK;
    case CMDST_PTY_CLOSED:
      verboseOut(ctx, VERB_MISC, "state: %s -> DONE\r\n", stepStateName(ctx->step.state));
      ctx->step.state = M2K_STATE_DONE;
      return M2K_OK;
    default:
      return M2K_OK;
    }
  }
  case M2K_STATE_DIAL:
  {
    int r = dialIter(ctx, fds, nfds);
    if (r == 1)
    {
      stepEnterOnline(ctx, 0);
    }
    else if (r == -1)
    {
      putTtyCmdstat(ctx, CMDST_NOCARRIER);
      stepEnterCmd(ctx, false);
    }
    return M2K_OK;
  }
  case M2K_STATE_ANSWER:
  {
    int r = answerIter(ctx, fds, nfds);
    if (r == 1)
    {
      stepEnterOnline(ctx, 0);
    }
    else if (r == -1)
    {
      putTtyCmdstat(ctx, CMDST_NOCARRIER);
      stepEnterCmd(ctx, false);
    }
    return M2K_OK;
  }
  case M2K_STATE_ONLINE:
  {
    int r = onlineIter(ctx, fds, nfds);
    if (r == 1)
    {
      /* +++ escape: stay connected, drop back to cmd mode with OK. */
      putTtyCmdstat(ctx, CMDST_OK);
      stepEnterCmd(ctx, true);
    }
    else if (r == -1)
    {
      /* Connection or PTY ended. Tear down the socket and report. */
      sockShutdown(&ctx->sock.conn);
      putTtyCmdstat(ctx, CMDST_NOCARRIER);
      stepEnterCmd(ctx, false);
    }
    return M2K_OK;
  }
  case M2K_STATE_DONE:
    return M2K_OK;
  default:
    return M2K_ERR_BUG;
  }
}

int
m2k_run_done(const m2k_t *ctx)
{
  return ctx->step.state == M2K_STATE_DONE;
}

int
m2k_is_online(const m2k_t *ctx)
{
  return ctx->step.state == M2K_STATE_ONLINE;
}

int
m2k_describe_state(const m2k_t *ctx, char *buf, size_t cap)
{
  char tmp[512];
  int n = snprintf(tmp, sizeof tmp,
                   "state=%s carrier=%s app_io=%s\n"
                   "tty: rfd=%d wfd=%d owned=%s bufR=%zu/%zu bufW=%zu/%zu\n"
                   "sock: fd=%d alive=%s bufR=%zu/%zu bufW=%zu/%zu listen_fd=%d\n"
                   "line: answer_fd=%d rings=%u s1=%u dial=%s dtr=%d rts=%d "
                   "verbose=0x%02x force=%s",
                   stepStateName(ctx->step.state),
                   ctx->sock.conn.alive ? "yes" : "no",
                   ctx->step.app_io ? "yes" : "no",
                   ctx->tty.rfd, ctx->tty.wfd,
                   ctx->tty.owned ? "yes" : "no",
                   (size_t) (ctx->tty.bufR.end - ctx->tty.bufR.ptr),
                   sizeof ctx->tty.bufR.buf,
                   (size_t) (ctx->tty.bufW.ptr - ctx->tty.bufW.top),
                   sizeof ctx->tty.bufW.buf,
                   /* sockInit's "no socket" sentinel is 0, not -1; present
                      it as -1 so it can't be read as stdin. */
                   ctx->sock.conn.fd > 0 ? ctx->sock.conn.fd : -1,
                   ctx->sock.conn.alive ? "yes" : "no",
                   (size_t) (ctx->sock.bufR.end - ctx->sock.bufR.ptr),
                   sizeof ctx->sock.bufR.buf,
                   (size_t) (ctx->sock.bufW.ptr - ctx->sock.bufW.top),
                   sizeof ctx->sock.bufW.buf,
                   ctx->sock.listen_fd,
                   ctx->answer.fd, (unsigned) ctx->answer.rings,
                   (unsigned) ctx->atcmd.s[1],
                   ctx->dial.result ? "in-progress" : "idle",
                   ctx->ctrl.dtr, ctx->ctrl.rts,
                   (unsigned) ctx->atcmd.pv,
                   ctx->log.force_verbose ? "yes" : "no");
  if (cap > 0 && buf != NULL)
  {
    size_t copy = (size_t) n < cap - 1 ? (size_t) n : cap - 1;
    if (copy > sizeof tmp - 1) /* unreachable while the format's worst
                                  case (~450 bytes) fits tmp; guards a
                                  future fifth line. */
      copy = sizeof tmp - 1;
    memcpy(buf, tmp, copy);
    buf[copy] = '\0';
  }
  return n;
}

int
m2k_has_carrier(const m2k_t *ctx)
{
  return ctx->sock.conn.alive;
}

int
m2k_get_ring_count(const m2k_t *ctx)
{
  if (!ctx)
    return 0;
  return ctx->answer.rings;
}
