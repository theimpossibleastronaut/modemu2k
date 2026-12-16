#pragma once

/**
 * @file modemu2k.h
 * @brief Public API for the modemu2k PTY-based modem emulator library.
 *
 * ## Typical usage
 *
 * The pattern used by the bundled `modemu2k` executable (see `src/main.c`)
 * shows the recommended way to use the library:
 *
 * @code{.c}
 *   m2k_t *ctx = m2k_new();
 *   if (!ctx) return EXIT_FAILURE;
 *
 *   // Choose one setup mode:
 *   m2k_setup_stdin(ctx);                              // read/write stdin/stdout
 *   // m2k_setup_comm_program(ctx, "minicom -p %s");   // fork a comm program on a PTY
 *   // m2k_setup_listen(ctx, "5000");                  // bind a TCP port, then
 *   // m2k_listen_accept(ctx);                         //   wait for a client to connect
 *   // m2k_setup_app_io(ctx);                          // or: host supplies TTY bytes itself
 *
 *   // Optional, combines with any mode: answer incoming "calls" (RING/ATA/S0)
 *   // m2k_setup_answer(ctx, "2400");
 *
 *   // Optional: apply AT commands before entering the command loop
 *   m2k_atcmd(ctx, "ATS7=30");
 *
 *   // Run the full command/online state machine (blocks until session ends)
 *   m2k_run(ctx);
 *
 *   m2k_free(ctx);
 * @endcode
 *
 * For finer control — driving the state machine yourself rather than
 * letting m2k_run() block — replace m2k_run() with a poll loop built
 * around m2k_get_pollfds() + m2k_step(), exiting when m2k_run_done()
 * returns nonzero. Dialing from code is done by feeding the ATD string
 * through the CMD-mode line buffer (write to the TTY in standalone mode,
 * or m2k_write_from_app() in embed mode); m2k_step() then walks the
 * DIAL → ONLINE transition. m2k_escape() and m2k_hangup() drive the
 * online→cmd and disconnect transitions programmatically.
 *
 * @example main.c
 * The full source of the bundled `modemu2k` executable.
 */

#include <poll.h>     /* struct pollfd, used by m2k_get_pollfds()/m2k_step() below */
#include <stddef.h>   /* size_t */

#include "modemu2k_version.h"  /* M2K_VERSION_MAJOR / _MINOR / _PATCH / M2K_VERSION */

/**
 * @brief Public-symbol visibility/export marker.
 *
 * On platforms where it matters (Windows DLLs, ELF builds with
 * `-fvisibility=hidden`) this macro decorates every documented public
 * function below. Defaults to nothing on Unix-default builds, where
 * symbols are visible already. Define M2K_BUILDING_DLL before including
 * this header inside the modemu2k source tree on Windows to flip the
 * dllimport/dllexport direction; consumers leave it undefined.
 *
 * Borrowed from libuv (UV_EXTERN) / libcurl (CURL_EXTERN) /
 * libssh2 (LIBSSH2_API).
 */
#ifndef M2K_API
# if defined(_WIN32)
#  if defined(M2K_BUILDING_DLL)
#   define M2K_API __declspec(dllexport)
#  else
#   define M2K_API __declspec(dllimport)
#  endif
# elif defined(__GNUC__) && __GNUC__ >= 4
#  define M2K_API __attribute__((visibility("default")))
# else
#  define M2K_API
# endif
#endif

/* Deprecation marker. Consumers see a -Wdeprecated-declarations
 * warning at the call site. modemu2k's own build defines
 * M2K_SUPPRESS_DEPRECATED so the in-tree tests that still exercise
 * the deprecated path build clean. */
#if defined(M2K_SUPPRESS_DEPRECATED)
# define M2K_DEPRECATED(msg)
#elif defined(__GNUC__) || defined(__clang__)
# define M2K_DEPRECATED(msg) __attribute__((deprecated(msg)))
#elif defined(_MSC_VER)
# define M2K_DEPRECATED(msg) __declspec(deprecated(msg))
#else
# define M2K_DEPRECATED(msg)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Opaque modem emulator context. Create with m2k_new(), destroy with m2k_free(). */
typedef struct m2k_s m2k_t;

/**
 * @brief Runtime version string of the linked libmodemu2k.
 *
 * Lets a caller detect a header/library version mismatch by comparing
 * @ref M2K_VERSION (the value at the time the caller's translation unit
 * was compiled) against m2k_version() (the value the linked library was
 * built with).
 *
 * @return Static "MAJOR.MINOR.PATCH" string; never NULL, never owned by
 *         the caller.
 */
M2K_API const char *m2k_version(void);

/**
 * @brief Log callback type.
 * @param msg      NUL-terminated log message.
 * @param userdata Caller-supplied pointer passed unchanged from m2k_set_log_fn().
 */
typedef void (*m2k_log_fn)(const char *msg, void *userdata);

/**
 * @brief Log severity levels, ordered from most to least severe.
 *
 * Every message the library emits carries one of these levels; only
 * messages at or above the threshold set by m2k_set_log_level() reach
 * the log callback (or stderr). DEBUG opens the state-machine and
 * telnet-negotiation narration; TRACE additionally opens byte-level
 * buffer traffic. The Hayes-side AT%V mask can still open individual
 * DEBUG/TRACE categories independently of the level.
 *
 * @since 0.2.3
 */
typedef enum {
  M2K_LOG_ERROR = 0, /**< Failures: syscall errors, rejected commands. */
  M2K_LOG_WARN,      /**< Abnormal but survivable: peer resets, overruns. */
  M2K_LOG_INFO,      /**< Notable lifecycle events (default threshold). */
  M2K_LOG_DEBUG,     /**< State transitions, AT dispatch, telnet options. */
  M2K_LOG_TRACE      /**< Byte-level buffer traffic. Very noisy. */
} m2k_log_level_t;

/**
 * @brief Return codes used by all m2k_* functions.
 *
 * Values are stable across releases: new codes are appended and existing
 * values are never reordered, so callers can safely cache the numbers.
 */
typedef enum {
  M2K_OK = 0,       /**< Success. */
  M2K_ERR_NOMEM,    /**< Memory allocation failed. */
  M2K_ERR_PTY,      /**< PTY open or allocation failed. */
  M2K_ERR_SOCKET,   /**< TCP connect or I/O error. */
  M2K_ERR_TIMEOUT,  /**< Operation timed out. (Reserved; not currently
                         returned — dial timeouts surface as NO CARRIER
                         through the step machine.) */
  M2K_ERR_CANCELED, /**< Operation canceled (e.g., +++ escape sequence). */
  M2K_ERR_BUG,      /**< Internal assertion failure — should not happen. */
  M2K_ERR_WOULDBLOCK, /**< Operation would block; call m2k_step() (or wait
                           for the relevant fd to become ready) and retry.
                           Mirrors libssh2's LIBSSH2_ERROR_EAGAIN. */
  M2K_ERR_AT,       /**< AT command rejected by the lexer (malformed input). */
} m2k_err_t;

/**
 * @brief Allocate and initialise a new modem context.
 * @return Newly allocated context, or NULL on memory exhaustion.
 */
M2K_API m2k_t      *m2k_new(void);

/**
 * @brief Release all resources held by @p ctx.
 * @param ctx Context to destroy. Safe to call with NULL.
 */
M2K_API void        m2k_free(m2k_t *ctx);

/**
 * @brief Install a log callback.
 *
 * When @p fn is non-NULL, all diagnostic messages are routed to it instead of
 * stderr.  Pass @p fn = NULL to restore the default stderr output.
 *
 * @param ctx      Modem context.
 * @param fn       Callback to receive log messages, or NULL.
 * @param userdata Opaque pointer forwarded to every @p fn invocation.
 *
 * @snippet examples/m2k_set_log_fn.c set_log_fn-callback
 *
 * @snippet examples/m2k_set_log_fn.c set_log_fn-install
 */
M2K_API void        m2k_set_log_fn(m2k_t *ctx, m2k_log_fn fn, void *userdata);

/** Recommended minimum size for the m2k_set_error_buffer() buffer. */
#define M2K_ERROR_BUFFER_SIZE 256

/**
 * @brief Install a buffer that receives a detailed message for the most
 *        recent error.
 *
 * When @p buf is non-NULL, internal error paths write a human-readable,
 * contextual message into @p buf (NUL-terminated, truncated to fit) in
 * addition to any logging via m2k_set_log_fn(). The caller can then
 * present the message after a function returns a non-OK m2k_err_t —
 * curl-style CURLOPT_ERRORBUFFER semantics.
 *
 * The buffer is only updated when an error actually occurs; successful
 * calls leave it untouched, so callers should check the function's
 * return code first.
 *
 * @param ctx  Modem context.
 * @param buf  Caller-owned buffer that outlives the context, or NULL
 *             to detach. Recommended size: @ref M2K_ERROR_BUFFER_SIZE.
 * @param size Capacity of @p buf in bytes (including the trailing NUL).
 *             Ignored when @p buf is NULL. Passing @p size = 0 with a
 *             non-NULL @p buf is equivalent to detaching — the pointer
 *             is stored but never written through.
 *
 * @snippet examples/m2k_set_error_buffer.c set_error_buffer
 */
M2K_API void        m2k_set_error_buffer(m2k_t *ctx, char *buf, size_t size);

/**
 * @brief Feed a Hayes AT command string to the modem.
 *
 * Intended for one-shot configuration commands (S-register sets, mode
 * toggles, etc.). Action commands like ATD/ATO/ATA are recognised by
 * the lexer but do not drive a connection from this entry point; feed
 * them through the CMD-mode line buffer instead (see @return below).
 *
 * @param ctx Modem context.
 * @param cmd NUL-terminated AT command (e.g. @c "ATZ" or @c "ATS0=1").
 *            A string with no @c AT prefix is silently ignored.
 * @return M2K_OK on successful execution or no-op (missing @c AT prefix);
 *         M2K_ERR_AT if the lexer rejected the command as malformed, or
 *         if the command was an action verb (ATD, ATO, or ATA) — those
 *         drive a connection and so are not actionable from this one-shot
 *         configuration entry. To dial, answer, or resume online mode from
 *         code, feed the command string through the CMD-mode line buffer
 *         (m2k_write_from_app() in embed mode, or just write to the TTY
 *         in standalone mode) and let m2k_step() dispatch it.
 *         M2K_ERR_BUG only for unexpected lexer states.
 *
 * @code
 * m2k_atcmd(ctx, "ATZ");        // reset to defaults
 * m2k_atcmd(ctx, "ATS0=1");    // auto-answer on first ring
 * @endcode
 */
M2K_API m2k_err_t   m2k_atcmd(m2k_t *ctx, const char *cmd);

/**
 * @brief Open a TCP connection to @p host : @p port.
 *
 * @deprecated Slated for removal in 0.3.0. Drive the state machine via
 *             m2k_run() or the step API (m2k_get_pollfds + m2k_step)
 *             and let the AT lexer dispatch the dial.
 *
 * Transitions the modem from idle to connected state.  Call m2k_online() after
 * this to start relaying data.
 *
 * @param ctx  Modem context.
 * @param host Hostname or numeric IP address.
 * @param port Service name or decimal port number.
 * @return M2K_OK on success, M2K_ERR_SOCKET on failure.
 *
 * @snippet examples/m2k_dial.c dial
 */
M2K_API M2K_DEPRECATED("use m2k_run() or the step API instead")
m2k_err_t           m2k_dial(m2k_t *ctx, const char *host, const char *port);

/**
 * @brief Enter online mode and relay data between the PTY and the socket.
 *
 * @deprecated Slated for removal in 0.3.0. Use m2k_run() or the step API
 *             (m2k_get_pollfds + m2k_step) instead — they share one
 *             state-machine implementation with the rest of the library.
 *
 * Blocks until the connection closes or the @c +++ escape sequence is detected.
 * Returns M2K_ERR_CANCELED when the caller escapes back to command mode.
 *
 * @param ctx Modem context (must have an active connection from m2k_dial()).
 * @return M2K_OK when the remote end closes, M2K_ERR_CANCELED on +++ escape.
 */
M2K_API M2K_DEPRECATED("use m2k_run() or the step API instead")
m2k_err_t           m2k_online(m2k_t *ctx);

/**
 * @brief Hang up: abandon whatever connection activity is in progress.
 *
 * Covers all three connection phases: aborts a dial in progress
 * (M2K_STATE_DIAL), cancels an ATA/auto-answer wait (M2K_STATE_ANSWER),
 * or tears down a live TCP connection. In each case the modem emits
 * NO CARRIER and returns to command mode. A no-op when idle. The answer
 * listener from m2k_setup_answer() stays bound.
 *
 * @param ctx Modem context.
 * @return M2K_OK (always).
 */
M2K_API m2k_err_t   m2k_hangup(m2k_t *ctx);

/**
 * @brief Request an immediate return to command mode from online mode.
 *
 * Drives the same transition that the @c +++ escape sequence would —
 * but without the silence-guard timing or sending the literal @c +++
 * bytes through the I/O path. Useful from a host application that
 * embeds modemu2k and wants programmatic control of the mode.
 *
 * The transition takes effect on the next m2k_step() / m2k_run()
 * iteration. The underlying TCP connection is left intact; use
 * m2k_hangup() afterward if you also want to drop it.
 *
 * A no-op when the context is not currently in online mode.
 *
 * @param ctx Modem context.
 * @return M2K_OK.
 */
M2K_API m2k_err_t   m2k_escape(m2k_t *ctx);

/**
 * @brief Return a human-readable string for @p err.
 * @param err Error code.
 * @return Static string; never NULL. Codes outside the @ref m2k_err_t
 *         range return a generic "Unknown error".
 */
M2K_API const char *m2k_strerror(m2k_err_t err);

/**
 * @brief Use stdin/stdout as the TTY (standalone mode).
 *
 * Puts the terminal into raw mode.  Call before m2k_run().
 *
 * @param ctx Modem context.
 * @return M2K_OK.
 */
M2K_API m2k_err_t   m2k_setup_stdin(m2k_t *ctx);

/**
 * @brief Allocate a PTY master and return the slave device path.
 *
 * The returned pointer is owned by the context — do NOT free() it.
 * It remains valid until the next m2k_setup_*() call or m2k_free(ctx).
 *
 * Use this when you need the slave path itself (e.g. to print it with
 * --show). To fork a comm program on the slave, prefer
 * m2k_setup_comm_program().
 *
 * @param ctx       Modem context.
 * @param slave_out Out: pointer to a NUL-terminated slave path inside @p ctx.
 *                  Must be non-NULL.
 * @return M2K_OK on success, M2K_ERR_PTY on failure.
 */
M2K_API m2k_err_t   m2k_setup_pty(m2k_t *ctx, const char **slave_out);

/**
 * @brief Allocate a PTY and fork/exec a comm program on the slave.
 *
 * The slave device path is substituted for @c %s in @p cmd.
 * Call before m2k_run().
 *
 * @param ctx Modem context.
 * @param cmd Shell command; @c %s is replaced by the slave device path.
 * @return M2K_OK on success, M2K_ERR_PTY or M2K_ERR_NOMEM on failure.
 *
 * @snippet examples/m2k_setup_comm_program.c setup_comm_program
 */
M2K_API m2k_err_t   m2k_setup_comm_program(m2k_t *ctx, const char *cmd);

/**
 * @brief Open an existing PTY device as the TTY.
 *
 * @param ctx Modem context.
 * @param dev Path to the PTY master device (e.g. @c "/dev/ptyp0").
 * @return M2K_OK on success, M2K_ERR_PTY if the device cannot be opened.
 */
M2K_API m2k_err_t   m2k_setup_dev(m2k_t *ctx, const char *dev);

/**
 * @brief Bind a TCP listening socket on @p port.
 *
 * Binds and listens on all interfaces (dual-stack IPv4/IPv6); returns
 * immediately without waiting for a connection. Pair with
 * m2k_listen_accept() to accept one connection and use it as the TTY,
 * or integrate the listener fd with the caller's own event loop.
 *
 * Suitable for use as a virtual-modem backend for programs that connect
 * to modemu2k over TCP, such as dosemu2.
 *
 * Passing "0" binds any free port, so a host needs no port setting of
 * its own. m2k_get_listen_port() reports which port that was.
 *
 * @param ctx  Modem context.
 * @param port Service name or decimal port number to listen on, or "0"
 *             for any free port.
 * @return M2K_OK on success, M2K_ERR_SOCKET on failure. All bind /
 *         listen / getaddrinfo failures (port in use, address family
 *         unavailable, etc.) funnel through M2K_ERR_SOCKET; pair with
 *         m2k_set_error_buffer() to recover the specific cause.
 *
 * @snippet examples/m2k_setup_listen.c setup_listen
 */
M2K_API m2k_err_t   m2k_setup_listen(m2k_t *ctx, const char *port);

/**
 * @brief Embed mode: no real TTY fd; the host application supplies the
 *        bytes a TTY would normally produce, via m2k_write_from_app(),
 *        and consumes the bytes modemu2k would normally send to the TTY,
 *        via m2k_read_to_app().
 *
 * Intended for embedding modemu2k inside a host program that already
 * owns the terminal/serial interface (e.g. a comm program linking
 * libmodemu2k instead of forking the standalone binary). The socket
 * side still uses real fds and integrates with the host's event loop
 * via m2k_get_pollfds() as usual.
 *
 * @param ctx Modem context.
 * @return M2K_OK.
 */
M2K_API m2k_err_t   m2k_setup_app_io(m2k_t *ctx);

/**
 * @brief Push bytes into the modem as if they had been read from the TTY.
 *
 * Only valid after m2k_setup_app_io(). Accepts as many bytes from @p buf
 * as the internal TTY read buffer has room for (partial accept; the
 * actual count is returned via @p *consumed). The accepted bytes are
 * processed by the next m2k_step() call.
 *
 * If the buffer is completely full, *consumed is set to 0 and the
 * function returns M2K_ERR_WOULDBLOCK — call m2k_step() to drain, then
 * retry.
 *
 * @param ctx      Modem context.
 * @param buf      Bytes to inject. Must be non-NULL when @p len > 0.
 * @param len      Length of @p buf in bytes. May be 0.
 * @param consumed Out: bytes actually accepted (0 .. len). Must be non-NULL.
 * @return M2K_OK if any bytes were accepted (a call with @p len == 0 is a
 *         no-op returning M2K_OK), M2K_ERR_WOULDBLOCK if none
 *         were, M2K_ERR_PTY (overloaded as "wrong I/O mode") if the
 *         context is not in app-I/O mode — call m2k_setup_app_io() first.
 */
M2K_API m2k_err_t   m2k_write_from_app(m2k_t *ctx, const void *buf, size_t len,
                               size_t *consumed);

/**
 * @brief Drain bytes from the modem that would normally have been written
 *        to the TTY.
 *
 * Only valid after m2k_setup_app_io(). Copies up to @p max bytes from the
 * internal TTY write buffer into @p buf and stores the actual length in
 * @p *len_out (which may be zero if there is nothing pending).
 *
 * @par Back-pressure shape
 * After m2k_step() processes an incoming socket burst, the internal
 * TTY-bound buffer may hold more bytes than a single read_to_app call
 * can return. **The host must not block in poll() while bytes remain
 * pending** — none of modemu2k's fds will fire to wake it. Use one of:
 *
 * - Loop on read_to_app until m2k_has_pending_output() returns 0; or
 * - On a partial drain (got &lt; max OR you only wanted a small chunk),
 *   check m2k_has_pending_output() and use a zero timeout on the next
 *   poll() so the next read_to_app runs immediately.
 *
 * Skipping this collapses throughput to roughly "your buffer size
 * per poll timeout."
 *
 * @param ctx     Modem context.
 * @param buf     Destination buffer. Must be non-NULL when @p max > 0.
 * @param max     Maximum bytes to copy. May be 0.
 * @param len_out Out: number of bytes actually copied (0 means no data).
 *                Must be non-NULL.
 * @return M2K_OK on success, M2K_ERR_PTY (overloaded as "wrong I/O
 *         mode") if the context is not in app-I/O mode — call
 *         m2k_setup_app_io() first.
 */
M2K_API m2k_err_t   m2k_read_to_app(m2k_t *ctx, void *buf, size_t max, size_t *len_out);

/**
 * @brief Test whether the modem has TTY-bound bytes still buffered.
 *
 * Returns nonzero whenever a subsequent m2k_read_to_app() would deliver
 * at least one byte without first needing another m2k_step()/poll
 * cycle. See m2k_read_to_app() for the back-pressure pattern this
 * predicate exists to support.
 *
 * Always returns 0 when the context isn't in app-I/O mode.
 *
 * @param ctx Modem context.
 * @return Nonzero if buffered output is pending, zero otherwise.
 */
M2K_API int         m2k_has_pending_output(const m2k_t *ctx);

/**
 * @brief Count bytes queued for the DTE that it has not taken yet.
 *
 * The byte-count form of m2k_has_pending_output(), for a host that
 * emulates a UART and needs a number rather than a predicate. Unlike
 * that predicate this works in any I/O mode: in app-I/O mode it counts
 * what m2k_read_to_app() would deliver, otherwise what is still to be
 * written to the TTY.
 *
 * @warning Nothing drains this once the state machine reaches
 * M2K_STATE_DONE, so bound any drain loop rather than stepping until
 * it reports zero.
 *
 * @since 0.2.5
 * @param ctx Modem context.
 * @return Bytes queued toward the DTE.
 */
M2K_API size_t      m2k_pending_to_dte(const m2k_t *ctx);

/**
 * @brief Count bytes taken from the DTE that have not reached the line.
 *
 * Covers both stages a byte passes through: the DTE-side read
 * buffer it lands in, and the socket write buffer it moves to when
 * online. Works in any I/O mode, whether the bytes arrived through
 * m2k_write_from_app() or off a PTY.
 *
 * A host emulating a UART needs this for the transmit-empty bit, which
 * must stay clear until the data has actually gone out. It also tells
 * the host when it is safe to tear down: sending a byte takes a
 * further m2k_step() after the one that accepted it, so a context
 * freed immediately after a write loses those bytes.
 *
 * Both CMD and ONLINE drain the socket write buffer while the carrier
 * is up, so a `+++` escape does not strand what had reached it and ATO
 * resumes with it intact. A host can drain to zero from either state
 * and should still bound the loop.
 *
 * @warning Zero means "nothing left to send", which is not always the
 * same as "everything was delivered". Three paths reach zero by
 * discarding:
 * - losing the carrier, since a dead socket has nothing to carry the
 *   bytes on;
 * - a `+++` escape, for DTE input still in the read buffer because the
 *   socket was backed up -- command mode reads that buffer as AT
 *   commands, so it cannot be kept;
 * - going off-hook for a dial or an answer, which drops pending DTE
 *   input.
 *
 * @warning In app-I/O mode the DIAL and ANSWER states never consume
 * the DTE-side buffer: nothing reads it until ONLINE, which discards
 * it. Bytes accepted by m2k_write_from_app() during a dial or an
 * answer wait are counted here until the call connects, then dropped
 * unsent: the count reaches zero because the data was discarded, not
 * because it went out. A host that wants back-pressure in those
 * states must apply it itself; m2k_is_online() is the test.
 *
 * Two things are deliberately not counted. An unfinished line in
 * telnet line mode is held until the DTE sends CR and is owed to
 * nobody before that. Conversely, the socket-side figure is *wire*
 * bytes after telnet encoding, so it can exceed what the DTE wrote:
 * line mode appends LF to each CR, and binary mode doubles every 0xFF
 * as IAC IAC. Do not subtract it from a byte count the host kept
 * itself.
 *
 * @since 0.2.5
 * @param ctx Modem context.
 * @return Bytes taken from the DTE but not yet sent.
 */
M2K_API size_t      m2k_pending_to_line(const m2k_t *ctx);

/**
 * @brief Expose the listening socket's fd (after m2k_setup_listen,
 *        before m2k_listen_accept).
 *
 * Lets a host event loop poll the fd for POLLIN — i.e. detect an
 * incoming TCP connection (the "RING" event in modem terms) so it can
 * call m2k_listen_accept() at the right moment instead of blocking
 * unconditionally on it.
 *
 * @param ctx Modem context.
 * @return The fd of a bound-but-not-yet-accepted listener, or -1 when
 *         no listener is open (either never set up, or already accepted).
 */
M2K_API int         m2k_get_listen_fd(const m2k_t *ctx);

/**
 * @brief Report the port the TTY-side listener is bound to.
 *
 * A host that passed "0" to m2k_setup_listen() gets a free port of the
 * system's choosing. This is how it learns which one, so it can tell
 * the user where to connect.
 *
 * m2k_listen_accept() consumes the listener, so this reports -1 once a
 * connection has been accepted. The answer-side m2k_get_answer_port()
 * differs there: that listener persists across calls.
 *
 * @param ctx Modem context.
 * @return The bound port in host byte order, or -1 when no listener is
 *         bound or the socket cannot be queried.
 *
 * @since 0.2.5
 */
M2K_API int         m2k_get_listen_port(const m2k_t *ctx);

/**
 * @brief Accept a single incoming connection on the listening socket
 *        opened by m2k_setup_listen() and adopt it as the TTY.
 *
 * Blocks until a client connects. The listening socket is closed once
 * a connection is accepted (modemu2k handles one client per session).
 * Call before m2k_run().
 *
 * @param ctx Modem context (must have an active listener from
 *            m2k_setup_listen()).
 * @return M2K_OK on success, M2K_ERR_SOCKET on accept failure (including
 *         interruption by a signal) or if no listener has been set up.
 *         On failure the listener is closed regardless; a fresh
 *         m2k_setup_listen() is required to retry.
 */
M2K_API m2k_err_t   m2k_listen_accept(m2k_t *ctx);

/**
 * @brief Bind the line-side "answer" listener on @p port.
 *
 * Incoming TCP connections on this port are treated as modem calls:
 * while one is pending, command mode emits RING (S-register 1 counts
 * the rings); the ATA command — or S0 auto-answer when S0 > 0 —
 * accepts the call and goes online, exactly as if ATD had connected
 * outward. The listener persists across hangups (a real modem's
 * hangup does not remove the phone line) and is closed by m2k_free().
 *
 * Not to be confused with m2k_setup_listen(), which accepts a TCP
 * connection to use as the TTY (DTE side).
 *
 * Passing "0" binds any free port, so a host needs no port setting of
 * its own. m2k_get_answer_port() reports which port that was.
 *
 * @param ctx  Modem context.
 * @param port Service name or decimal port number to listen on, or "0"
 *             for any free port.
 * @return M2K_OK on success; M2K_ERR_SOCKET if a listener is already
 *         bound or on bind / listen / getaddrinfo failure.
 *
 * @snippet examples/m2k_setup_answer.c setup_answer
 *
 * @since 0.2.3
 */
M2K_API m2k_err_t   m2k_setup_answer(m2k_t *ctx, const char *port);

/**
 * @brief Expose the answer listener's fd.
 *
 * Lets an embedding host poll for the incoming-call event itself
 * (the RING indication also flows through the TTY output).
 *
 * With m2k_set_dte_listen() on, ATA can bind this listener and ATZ
 * closes it again, so the fd can appear or go away between steps.
 * Read it again before each poll rather than caching it, or poll only
 * what m2k_get_pollfds() returns.
 *
 * @param ctx Modem context.
 * @return The bound answer listener fd, or -1 when none is bound.
 *
 * @since 0.2.3
 */
M2K_API int         m2k_get_answer_fd(const m2k_t *ctx);

/**
 * @brief Report the port the answer listener is bound to.
 *
 * A host that passed "0" to m2k_setup_answer() gets a free port of the
 * system's choosing. This is how it learns which one, so it can tell
 * the user where to call in.
 *
 * The listener survives an answered call, so this keeps reporting the
 * same port for the life of the binding. A host-bound listener is
 * unaffected by ATZ; one bound by ATA (see m2k_set_dte_listen()) is
 * closed by it, and this then reports -1.
 *
 * @param ctx Modem context.
 * @return The bound port in host byte order, or -1 when no listener is
 *         bound or the socket cannot be queried.
 *
 * @since 0.2.5
 */
M2K_API int         m2k_get_answer_port(const m2k_t *ctx);

/**
 * @brief Let ATA bind the answer listener when none is bound.
 *
 * With this on, an ATA typed while no listener is bound binds one on
 * a free port, prints `LISTENING ON PORT <n>` to the DTE, then waits
 * S7 seconds for a caller like any other ATA. The listener stays bound
 * for later callers until ATZ closes it. A listener the host bound with
 * m2k_setup_answer() is used as before and never closed by ATZ.
 *
 * Off by default, so the DTE side cannot open a listening socket on
 * the host unless the host allows it. With it off, ATA without a
 * listener answers ERROR. Survives ATZ.
 *
 * The modemu2k CLI turns this on, except with -l, where the DTE is a
 * remote peer.
 *
 * @param ctx Modem context.
 * @param on  Nonzero to allow it, 0 to refuse.
 *
 * @since 0.2.5
 */
M2K_API void        m2k_set_dte_listen(m2k_t *ctx, int on);

/**
 * @brief Return the value set by m2k_set_dte_listen() (0 by default).
 *
 * @param ctx Modem context.
 *
 * @since 0.2.5
 */
M2K_API int         m2k_get_dte_listen(const m2k_t *ctx);

/**
 * @brief Run the modem command/online loop until the PTY closes.
 *
 * Handles the full state machine: reads Hayes AT commands in command mode,
 * dials on ATD, relays data in online mode, and returns to command mode on
 * +++ escape or disconnection.  Call one of the m2k_setup_*() functions
 * before calling m2k_run().
 *
 * Equivalent (modulo poll-error handling) to:
 * @code
 *   while (!m2k_run_done(ctx)) {
 *     struct pollfd fds[M2K_MAX_POLLFDS];
 *     size_t nfds = M2K_MAX_POLLFDS;
 *     int timeout_ms;
 *     m2k_get_pollfds(ctx, fds, &nfds, &timeout_ms);
 *     poll(fds, nfds, timeout_ms);
 *     m2k_step(ctx, fds, nfds);
 *   }
 * @endcode
 *
 * @param ctx Modem context.
 * @return M2K_OK when the session ends normally; otherwise the first
 *         non-OK code from m2k_get_pollfds()/m2k_step() (realistically
 *         only M2K_ERR_BUG).
 */
M2K_API m2k_err_t   m2k_run(m2k_t *ctx);

/* ── Steppable event-loop API ───────────────────────────────────────
 *
 * The functions below let a host application integrate modemu2k into
 * its own event loop (poll/epoll/select/etc.) instead of handing the
 * fds to the blocking m2k_run() above.
 *
 * Usage:
 *   while (!m2k_run_done(ctx)) {
 *       struct pollfd fds[M2K_MAX_POLLFDS];   // caller-provided buffer
 *       size_t nfds = M2K_MAX_POLLFDS;
 *       int timeout_ms;
 *       m2k_get_pollfds(ctx, fds, &nfds, &timeout_ms);
 *       // Splice fds into your own pollset, call poll()/epoll_wait().
 *       // On return, write back the .revents the OS reported into the
 *       // corresponding entries of `fds`.
 *       m2k_step(ctx, fds, nfds);
 *   }
 *
 * Dialing (ATD) is non-blocking: m2k_step() transitions the context
 * into an internal DIAL state on ATD, returns control immediately,
 * and resumes the connect() across subsequent m2k_step() calls. The
 * host event loop is not held up by connect(). m2k_get_pollfds()
 * publishes the in-progress socket fd while DIAL is active, so the
 * host pollset stays accurate without special-casing.
 *
 * Answering (ATA, or S0 auto-answer) works the same way: the context
 * parks in an internal ANSWER state while waiting for a caller within
 * the S7 window, and m2k_get_pollfds() publishes the answer listener
 * fd for the duration.
 */

/** Maximum number of pollfds modemu2k will ever ask the caller to watch. */
#define M2K_MAX_POLLFDS 3

/**
 * @brief Describe the fds and timeout the caller's event loop should watch.
 *
 * Fills @p fds with the fds modemu2k currently wants to monitor and stores
 * the longest acceptable wait in @p *timeout_ms (-1 = wait indefinitely,
 * 0 = poll immediately). Each pollfd's `.fd` and `.events` are set; the
 * caller is responsible for the `.revents` field after calling poll().
 *
 * @param ctx        Modem context.
 * @param fds        Caller-provided array of at least @ref M2K_MAX_POLLFDS entries.
 * @param nfds_inout In:  capacity of @p fds (must be >= @ref M2K_MAX_POLLFDS).
 *                   Out: number of entries actually populated. May be zero
 *                        while the session is still alive (app-IO command
 *                        mode with no listener: the host's own fds drive
 *                        progress) — use m2k_run_done() to decide when to
 *                        exit the loop.
 * @param timeout_ms Out: maximum wait in milliseconds before m2k_step() needs
 *                   to be called again. -1 means no deadline.
 * @return M2K_OK on success, M2K_ERR_BUG if @p *nfds_inout is too small.
 */
M2K_API m2k_err_t   m2k_get_pollfds(m2k_t *ctx, struct pollfd *fds,
                            size_t *nfds_inout, int *timeout_ms);

/**
 * @brief Run one non-blocking iteration of the state machine.
 *
 * Consumes the events the caller's poll() reported (via the `.revents`
 * fields of @p fds) and advances the cmd-mode / online-mode state once.
 * Does no poll() of its own. Safe to call with all `.revents == 0`
 * (the call is then a no-op).
 *
 * @param ctx  Modem context.
 * @param fds  The pollfd array previously filled by m2k_get_pollfds(),
 *             with the OS's `.revents` values populated by the caller.
 * @param nfds Number of entries in @p fds (the value m2k_get_pollfds
 *             returned in @p *nfds_inout).
 * @return M2K_OK on success, M2K_ERR_BUG on a corrupted state value.
 */
M2K_API m2k_err_t   m2k_step(m2k_t *ctx, struct pollfd *fds, size_t nfds);

/**
 * @brief Test whether the session has ended.
 * @param ctx Modem context.
 * @return Nonzero when the state machine has reached a terminal state
 *         (PTY closed, etc.) and the caller's loop should stop.
 */
M2K_API int         m2k_run_done(const m2k_t *ctx);

/**
 * @brief Test whether the modem is currently in online mode.
 *
 * Useful for embed-mode hosts that paint mode-specific UI (status bar,
 * local echo toggle, etc.) and need to know whether m2k is relaying
 * bytes to/from a connected socket vs. consuming AT commands.
 *
 * @param ctx Modem context.
 * @return Nonzero in online mode, zero in command mode or after the
 *         session has ended.
 */
M2K_API int         m2k_is_online(const m2k_t *ctx);

/**
 * @brief Write a human-readable snapshot of the modem's state into @p buf.
 *
 * Four newline-separated lines covering the step-machine state, carrier,
 * TTY fds and buffer fill, socket and buffer fill, listeners, ring count,
 * dial progress, control lines, and verbose mask. Intended for bug
 * reports and host-side debug dumps; the exact format may evolve between
 * versions and is not a parsing API.
 *
 * snprintf contract: returns the length the full description requires
 * (excluding the terminating NUL) regardless of @p cap; writes at most
 * @p cap - 1 bytes plus a NUL. @p cap == 0 (with @p buf NULL or not) is
 * a legal size probe.
 *
 * @param ctx Modem context.
 * @param buf Destination buffer (may be NULL when @p cap is 0).
 * @param cap Capacity of @p buf in bytes.
 * @return Length of the full description, excluding the NUL.
 *
 * @snippet examples/m2k_describe_state.c describe_state
 *
 * @since 0.2.3
 */
M2K_API int         m2k_describe_state(const m2k_t *ctx, char *buf, size_t cap);

/**
 * @brief Test whether the modem has an active carrier (live TCP socket).
 *
 * Maps to the DCD (Data Carrier Detect) signal real serial modems
 * expose. Stays true after a `+++` escape back to command mode as long
 * as the TCP connection is still up; goes false on hangup, NO CARRIER,
 * or before the first dial.
 *
 * @param ctx Modem context.
 * @return Nonzero when a connection is alive, zero otherwise.
 */
M2K_API int         m2k_has_carrier(const m2k_t *ctx);

/**
 * @brief Report how many RINGs the current inbound call has produced.
 *
 * Counts up while a caller waits on the answer listener, and returns
 * to zero once the call is answered, the caller gives up, or the modem
 * goes off-hook to dial out.
 *
 * This is not the S1 register. S1 is writable by the DTE (`ATS1=n`)
 * and also gates the RING cadence, so it reports neither what a host
 * wants nor only what the line did. This count is maintained
 * separately and moves only when modemu2k emits a RING.
 *
 * It is a ring *count*, not a Ring Indicator line. RI pulses once per
 * ring; this value stays nonzero for the whole ring cycle, including
 * the roughly six seconds of silence between one RING and the next, so
 * a host cannot derive RI edges from it — count RING result codes for
 * that.
 *
 * With `S0 == 1` the call is accepted in the same m2k_step() that
 * counts the first ring, so a poller may never observe a nonzero
 * value. Higher S0 values answer on the Nth ring, leaving the count
 * observable at 1 .. S0-1 for a ring interval each.
 *
 * A call left ringing forever stops the count at 255 rather than
 * wrapping, so a host may compare it against a threshold safely.
 *
 * @since 0.2.5
 * @param ctx Modem context.
 * @return RING count for the call now ringing; 0 when none is.
 */
M2K_API int         m2k_get_ring_count(const m2k_t *ctx);

/**
 * @brief Set the host's DTR (Data Terminal Ready) signal state.
 *
 * On the 1→0 transition while a connection is live, modemu2k hangs the
 * connection up — matching the typical real-modem `AT&D2` default of
 * "DTR drop terminates the call". Drop is otherwise a no-op (no carrier
 * to drop). The DTR `&D` register is not (yet) lexable from AT command
 * strings, so this function is the sole way to drive DTR-related
 * behavior. Default state is asserted (1).
 *
 * @param ctx Modem context.
 * @param on  Non-zero to assert DTR, zero to drop it.
 */
M2K_API void        m2k_set_dtr(m2k_t *ctx, int on);

/**
 * @brief Set the host's RTS (Request to Send) signal state.
 *
 * Tracked for symmetry with real Hayes modems; modemu2k does not act on
 * RTS state (hardware flow control is meaningless for a TCP-based
 * virtual modem — the kernel's socket buffers and TCP windowing do
 * that job). Default state is asserted (1).
 *
 * @param ctx Modem context.
 * @param on  Non-zero to assert RTS, zero to drop it.
 */
M2K_API void        m2k_set_rts(m2k_t *ctx, int on);

/** Return the most recent value passed to m2k_set_dtr() (1 by default). */
M2K_API int         m2k_get_dtr(const m2k_t *ctx);

/** Return the most recent value passed to m2k_set_rts() (1 by default). */
M2K_API int         m2k_get_rts(const m2k_t *ctx);

/**
 * @brief Bypass the AT%V verbose category mask.
 *
 * Narration sites are normally gated by the category mask the Hayes
 * `AT%V` command sets. ATZ resets that mask to its saved default of 0,
 * so a host that wanted log output for the whole run can be silenced by
 * any user-issued `ATZ`. This flag is OR'd into the gate, so narration
 * survives regardless of the AT%V mask. Default is off. Hosts should
 * prefer m2k_set_log_level(), which the standalone CLI's `-v` flag now
 * uses; this flag remains as a plain mask bypass.
 *
 * @param ctx Modem context.
 * @param on  Non-zero to force narration on, zero to defer to AT%V.
 *
 * @since 0.2.2
 */
M2K_API void        m2k_set_force_verbose(m2k_t *ctx, int on);

/** Return the most recent value passed to m2k_set_force_verbose() (0 by default).
 *  @since 0.2.2 */
M2K_API int         m2k_get_force_verbose(const m2k_t *ctx);

/**
 * @brief Set the severity threshold for log delivery.
 *
 * Messages less severe than @p level (numerically greater
 * m2k_log_level_t values) are dropped before they reach the log
 * callback (or stderr). The default is M2K_LOG_INFO, which matches
 * the library's historical always-on output: errors, warnings, and
 * lifecycle notices flow; DEBUG narration and TRACE byte traffic stay
 * quiet until asked for.
 *
 * The threshold lives outside the Hayes-visible S/`%` registers, so an
 * ATZ from the far side cannot reset it — this supersedes
 * m2k_set_force_verbose() as the host-side knob (that flag remains as a
 * plain AT%V-mask bypass). The `AT%V` mask itself keeps working: it can
 * open individual DEBUG/TRACE categories even when the level threshold
 * would hide them.
 *
 * The standalone CLI maps `-v` to M2K_LOG_DEBUG and `-vv` to
 * M2K_LOG_TRACE.
 *
 * @param ctx   Modem context.
 * @param level New threshold; one of @ref m2k_log_level_t.
 *
 * @since 0.2.3
 */
M2K_API void        m2k_set_log_level(m2k_t *ctx, m2k_log_level_t level);

/** Return the current log level threshold (M2K_LOG_INFO by default).
 *  @since 0.2.3 */
M2K_API m2k_log_level_t m2k_get_log_level(const m2k_t *ctx);

#ifdef __cplusplus
}
#endif
