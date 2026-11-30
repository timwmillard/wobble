/* webc.h — HTTP, WebSocket and Server-Sent Events client on the operating
 * system's TLS. A single-file library, maintained as this one file. See
 * README.md.
 *
 * In exactly one C file, before any other #include:
 *
 *    #define WEBC_IMPLEMENTATION
 *    #include "webc.h"
 *
 * Define NET_MALLOC, NET_REALLOC and NET_FREE there too for your own
 * allocator, NET_MAX_PER_HOST for the per-host request limit (6) and
 * NET_THREAD_STACK for the network threads' stack size (256 KiB).
 *
 * Link with -framework Network -framework Security on Apple, ws2_32 secur32
 * crypt32 bcrypt on Windows, -lwebsocket.js with Emscripten (the browser's
 * WebSocket and fetch), and -ldl -lpthread elsewhere. Define NET_BACKEND_UNIX
 * with WEBC_IMPLEMENTATION to use the POSIX backend on Apple systems too.
 *
 * Layout: the public API, then (under WEBC_IMPLEMENTATION) one section per
 * part, each opening with a "// ==== name ====" banner:
 *
 *    sys              mutexes, threads, clock, random bytes, errors
 *    url              URL parsing
 *    conn             the core: one TCP (+TLS) connection; a backend each
 *                     for Apple, Windows and Unix
 *    http_proto       HTTP/1.1 without I/O
 *    websocket_proto  RFC 6455 without I/O
 *    websocket        the WebSocket client (and its browser backend)
 *    http             the HTTP client (and its browser backend)
 *    event_source     the Server-Sent Events parser
 *
 * Everything outside the API is static. The browser build (__EMSCRIPTEN__)
 * skips conn and the two protocol sections: the browser speaks them itself.
 */

// The implementation's feature macros, ahead of every system header.
#if defined(WEBC_IMPLEMENTATION) && !defined(_WIN32)
#if !defined(__APPLE__)
#define _POSIX_C_SOURCE 200809L
#elif defined(NET_BACKEND_UNIX)
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE // SO_NOSIGPIPE
#endif
#endif

#ifndef WEBC_H
#define WEBC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The public API: an HTTP/1.1 client with streamed bodies, a WebSocket
 * client (RFC 6455) and a Server-Sent Events parser, on the operating
 * system's TLS.
 *
 * The clients are built on the core (the conn section): Network.framework on
 * Apple, POSIX sockets + the system libssl loaded at runtime on other Unix,
 * Winsock + SChannel on Windows; in the browser, on its WebSocket and fetch.
 *
 * Each object is configured sokol-style: fill a *_desc struct with
 * designated initialisers and pass it to the constructor. Zero fields take
 * their defaults, and the desc is copied, so a compound literal is fine.
 *
 * Naming: background handles (heap, run on a network thread) are X_start /
 * X_free; values the caller embeds are X_init / X_free. A struct describing
 * a message is named for it (http_request, http_response); one configuring
 * an object is a _desc.
 */

#define WEBC_VERSION "0.1.0" // also the default User-Agent: webc/0.1.0

/* Errors ---------------------------------------------------------------- */

// Why a request or connection failed, passed to the terminal callback (NULL
// there on success). code is for deciding what to do (show which message,
// whether to retry); message is the detail, for logs.
enum {
   NET_OK = 0,
   NET_ERR_DNS,       // the host name didn't resolve
   NET_ERR_CONNECT,   // no connection: refused, unreachable
   NET_ERR_TLS,       // the TLS handshake or a TLS record failed
   NET_ERR_CERT,      // the server's certificate was not accepted
   NET_ERR_TIMEOUT,   // a connect, idle or pong timeout passed
   NET_ERR_CLOSED,    // the connection was lost or closed early
   NET_ERR_PROTOCOL,  // the server broke HTTP or WebSocket rules
   NET_ERR_TOO_LARGE, // a message, line or body over its limit
   NET_ERR_NOMEM,     // out of memory
};

typedef struct {
   int code;          // NET_ERR_*
   int status;        // the HTTP status of a refused WebSocket upgrade, or 0
   char message[256]; // the detail, e.g. "connect to example.com:443: ..."
} net_error;

/* URLs ------------------------------------------------------------------ */

// URLs are http://, https://, ws:// or wss://, with a host and optional
// port, path and query. user:pass@ is refused (send an Authorization
// header instead) and the #fragment is dropped.

// Percent-encodes in[0..len) for a query value or path segment: letters,
// digits and - . _ ~ stay, every other byte becomes %XX (space is %20).
// Writes at most cap bytes, NUL-terminated when cap > 0, and returns the
// full length, like snprintf: encode into a buffer of the result + 1.
//
//    char q[256];
//    net_url_encode(term, strlen(term), q, sizeof(q));
//    snprintf(url, sizeof(url), "https://api.example.com/search?q=%s", q);
size_t net_url_encode(const char *in, size_t len, char *out, size_t cap);

/* TLS ------------------------------------------------------------------- */

// For https:// and wss://, in http_desc.tls and websocket_desc.tls. Zero
// is the default: the system's trusted certificates only. Ignored in the
// browser, which owns TLS.
typedef struct {
   // Accept any certificate: self-signed, expired, another host's. Only for
   // local development; it removes TLS's protection against impostors.
   bool insecure_skip_verify;
   // Certificates to trust as well as the system's (one or more in PEM,
   // NUL-terminated), e.g. a development or company CA. Copied. NULL: none.
   const char *ca_pem;
} net_tls;

/* HTTP ------------------------------------------------------------------ */

typedef struct http http;

// A response head (also a WebSocket handshake's, in on_open).

typedef struct {
   const char *url;     // the URL that answered, after any redirects
   int status;
   int version;         // 10 or 11: HTTP/1.0 or HTTP/1.1
   const char *reason;  // the reason phrase ("Not Found"), may be ""
   const char *headers; // the raw header lines, "Name: value\r\n" each
   size_t headers_len;
   // Buffered mode (no on_data), in on_done after success: the whole body,
   // NUL-terminated ("" when empty). NULL otherwise.
   const char *body;
   size_t body_len;
} http_response;

// What to send.
typedef struct {
   const char *url;            // http:// or https://
   const char *method;         // NULL: GET, or POST when there is a body
   const char *const *headers; // "Name: value", NULL-terminated
   const void *body;           // sent with Content-Length when not NULL
   size_t body_len;
} http_request;

// How to send it; one desc can serve many requests.
typedef struct {
   int connect_timeout_ms; // 0 = default (10 s)
   int idle_timeout_ms;    // 0 = default (120 s), -1 = none
   int timeout_ms;         // the whole request, redirects included; 0 = none
   size_t max_body_size;   // buffered mode: 0 = default (64 MiB)
   // Redirects (301, 302, 303, 307, 308) are followed like fetch does: 303,
   // and 301 / 302 after a POST, become a GET without the body;
   // Authorization and Cookie are not sent to another origin; https -> http
   // fails. Only the final response reaches the callbacks.
   int max_redirects; // 0 = default (5), -1 = don't follow
   net_tls tls;

   // Run on a network thread: on_response once the head arrives, on_data for
   // each piece of the body, and on_done exactly once, last. A non-2xx status
   // is not an error; err is NULL on success. All optional.
   //
   // Without on_data the body is buffered, like fetch's response.text():
   // on_done gets it in res->body. A body over max_body_size fails with
   // NET_ERR_TOO_LARGE; it is never truncated.
   //
   // on_done's res is NULL if no response head arrived; otherwise its status
   // and headers are valid during the call, also after an error.
   void (*on_response)(http *h, const http_response *res, void *user_data);
   void (*on_data)(http *h, const char *data, size_t len, void *user_data);
   void (*on_done)(http *h, const http_response *res, const net_error *err,
                   void *user_data);
   void *user_data;
} http_desc;

//    http *h = http_start(
//       &(http_desc){.on_done = on_done, .user_data = ctx}, // buffered
//       &(http_request){.url = "https://example.com/data.json"});
//
// Sends the request on a new network thread and returns at once. desc may be
// NULL for the defaults (and no callbacks); both are copied. NULL only for a
// missing or bad URL or out of memory.
http *http_start(const http_desc *desc, const http_request *req);

// Any thread, any time, including from a callback. Cancels the request if it
// is still running. Once it returns no callback is running and none will
// start.
void http_free(http *h);

// The value of a response header (case-insensitive name), or NULL. Not
// NUL-terminated: *len is its length. Valid during on_response and on_done.
const char *http_header(const http_response *res, const char *name,
                        size_t *len);

/* WebSocket ------------------------------------------------------------- */

typedef struct websocket websocket;

// What to connect to: the opening handshake.
typedef struct {
   const char *url;              // ws:// or wss://
   const char *const *headers;   // "Name: value", NULL-terminated
   const char *const *protocols; // Sec-WebSocket-Protocol, NULL-terminated
} websocket_request;

// How to run the connection; one desc can serve many connections.
typedef struct {
   int connect_timeout_ms;  // 0 = default (10 s)
   int ping_interval_ms;    // 0 = default (30 s), -1 = off
   size_t max_message_size; // 0 = default (16 MiB)
   // websocket_send_* fails while websocket_buffered_amount() would go over
   // this. 0 = no limit.
   size_t max_send_buffer;
   net_tls tls;

   // Run on a network thread. on_close runs exactly once, last, whether the
   // connection opened or not: err is NULL after a clean close handshake (or
   // websocket_close before it opened), and says why otherwise; code is then
   // usually WEBSOCKET_CLOSE_ABNORMAL. A refused upgrade sets err->status.
   // code and reason are the peer's close frame when one arrived (after
   // websocket_close, its answer); websocket_close's own when none did (it
   // never answered, or the connection hadn't opened).
   // All optional.
   //
   // on_open: protocol is the subprotocol the server chose from
   // websocket_request.protocols, "" for none; res is the handshake
   // response (101, headers for http_header), valid during the call.
   void (*on_open)(websocket *w, const char *protocol, const http_response *res,
                   void *user_data);
   void (*on_message)(websocket *w, const char *data, size_t len, bool binary,
                      void *user_data);
   void (*on_close)(websocket *w, int code, const char *reason,
                    const net_error *err, void *user_data);
   // Each pong received: the payload of the websocket_ping it answers
   // (empty for the library's keep-alive pings). Never in the browser.
   void (*on_pong)(websocket *w, const char *data, size_t len,
                   void *user_data);
   void *user_data;
} websocket_desc;

enum {
   WEBSOCKET_CLOSE_NORMAL = 1000,
   WEBSOCKET_CLOSE_GOING_AWAY = 1001,
   WEBSOCKET_CLOSE_PROTOCOL_ERROR = 1002,
   WEBSOCKET_CLOSE_UNSUPPORTED = 1003,
   WEBSOCKET_CLOSE_ABNORMAL = 1006, // never sent: the connection was lost
   WEBSOCKET_CLOSE_INVALID_DATA = 1007,
   WEBSOCKET_CLOSE_TOO_BIG = 1009,
};

//    websocket *w = websocket_start(
//       &(websocket_desc){.on_message = on_message, .on_close = on_close,
//                         .user_data = ctx},
//       &(websocket_request){.url = "wss://example.com/socket"});
//
// Starts connecting on a new network thread and returns at once. desc may be
// NULL for the defaults (and no callbacks); both are copied. NULL only for a
// missing or bad URL or out of memory; everything else is reported through
// the callbacks.
websocket *websocket_start(const websocket_desc *desc,
                           const websocket_request *req);

// Thread-safe. False before on_open, after websocket_close, or when the
// message would take websocket_buffered_amount() over max_send_buffer.
bool websocket_send_text(websocket *w, const char *data, size_t len);
bool websocket_send_binary(websocket *w, const void *data, size_t len);

// Thread-safe. Sends a ping with up to 125 bytes of payload (e.g. a send
// time, for the round trip); on_pong gets it back. False when not open, the
// payload is too long, or in the browser (which has no ping API).
bool websocket_ping(websocket *w, const void *data, size_t len);

// Thread-safe. Bytes queued by websocket_send_* (with frame headers) that
// have not been handed to the OS yet, like the browser's bufferedAmount.
size_t websocket_buffered_amount(websocket *w);

// Thread-safe. Starts the close handshake; on_close follows.
void websocket_close(websocket *w, int code, const char *reason);

// Any thread, any time, including from a callback. Closes the connection if
// it is still open. Once it returns no callback is running and none will
// start.
void websocket_free(websocket *w);

/* Server-Sent Events ---------------------------------------------------- */

// A text/event-stream parser without any I/O. Feed it the body bytes as they
// arrive (e.g. from http's on_data); it calls back once per event. It is not
// the browser's EventSource: http does the request (any method, headers and
// body, as LLM APIs need), and reconnecting is the caller's choice, with
// last_id (send it as Last-Event-ID) and retry_ms below.

typedef struct event_source_parser event_source_parser;

// All NUL-terminated and valid during the call only.
typedef struct {
   const char *type; // the event: field, "message" when there was none
   const char *id;   // the last event ID so far (it carries over), "" if none
   const char *data; // the data: lines joined with "\n"
   size_t len;       // of data
} event_source_event;

typedef void (*event_source_event_fn)(event_source_parser *p,
                                      const event_source_event *ev,
                                      void *user_data);

//    event_source_init(&p, &(event_source_desc){.on_event = on_event,
//                                               .user_data = ctx});
typedef struct {
   event_source_event_fn on_event; // once per event
   void *user_data;
   size_t max; // the largest line or event accepted, 0 = 1 MiB
} event_source_desc;

// Public so it can live on the stack or inside another struct. last_id and
// retry_ms may be read (between feeds, or in on_event); treat the rest as
// private.
struct event_source_parser {
   const char *last_id; // the last id: field, "" if none; for Last-Event-ID
   int retry_ms;        // the last valid retry: field, -1 if none
   char *id_buf;
   size_t id_cap;
   event_source_event_fn on_event;
   void *user_data;
   size_t max; // of one line and of one event's data
   char *line;
   size_t line_len, line_cap;
   char *data;
   size_t data_len, data_cap;
   char event[64];
   bool after_cr; // a following LF ends the same line
};

// desc may be NULL for the defaults (and no callback).
void event_source_init(event_source_parser *p, const event_source_desc *desc);
// Calls on_event for each complete event. False if a line or an event is
// larger than max, or out of memory; the parser must not be fed again then.
bool event_source_feed(event_source_parser *p, const char *in, size_t len);
void event_source_free(event_source_parser *p);

#endif // WEBC_H

#ifdef WEBC_IMPLEMENTATION

#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The allocator. Define all of NET_MALLOC, NET_REALLOC and NET_FREE (with
// WEBC_IMPLEMENTATION) to use your own; NET_FREE(NULL) must be a no-op.
// Memory the OS or a library hands out (getaddrinfo, libssl) keeps its own.
#ifndef NET_MALLOC
#define NET_MALLOC(n)     malloc(n)
#define NET_REALLOC(p, n) realloc(p, n)
#define NET_FREE(p)       free(p)
#define NET_CALLOC(n, s)  calloc(n, s)
#else
static inline void *net_calloc_(size_t n, size_t size) {
   if (size && n > (size_t)-1 / size)
      return NULL;
   void *p = NET_MALLOC(n * size);
   if (p)
      memset(p, 0, n * size);
   return p;
}
#define NET_CALLOC(n, s) net_calloc_(n, s)
#endif

// ==== sys ====================================================================

/* The little the library needs from the OS besides networking: mutexes,
 * detached threads, a monotonic clock, random bytes. The browser build needs
 * only net_error_set.
 */

// Fills in *e: code (NET_ERR_*; 0 becomes NET_ERR_CLOSED, so *e always
// reads as a failure) and a printf-style message.
#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 3, 4)))
#endif
static void net_error_set(net_error *e, int code, const char *fmt, ...) {
   e->code = code ? code : NET_ERR_CLOSED; // never "no error"
   e->status = 0;
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(e->message, sizeof(e->message), fmt, ap);
   va_end(ap);
}

#ifndef __EMSCRIPTEN__

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
typedef CRITICAL_SECTION net_mutex;
// A lock and condition that need no init call, for globals.
typedef SRWLOCK net_slock;
typedef CONDITION_VARIABLE net_scond;
#define NET_SLOCK_INIT SRWLOCK_INIT
#define NET_SCOND_INIT CONDITION_VARIABLE_INIT
#else
#include <pthread.h>
typedef pthread_mutex_t net_mutex;
typedef pthread_mutex_t net_slock;
typedef pthread_cond_t net_scond;
#define NET_SLOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define NET_SCOND_INIT PTHREAD_COND_INITIALIZER
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#define NET_THREAD_LOCAL __declspec(thread)
#else
#define NET_THREAD_LOCAL _Thread_local
#endif

static void net_mutex_init(net_mutex *m);
static void net_mutex_destroy(net_mutex *m);
static void net_mutex_lock(net_mutex *m);
static void net_mutex_unlock(net_mutex *m);

static void net_slock_lock(net_slock *l);
static void net_slock_unlock(net_slock *l);
// Waits with l held until a broadcast or deadline (net_now_ms; -1: none).
// May wake early: callers loop on their condition.
static void net_scond_wait(net_scond *c, net_slock *l, int64_t deadline);
static void net_scond_broadcast(net_scond *c);

// Runs fn(arg) on a new detached thread, with SIGPIPE blocked on POSIX.
static bool net_thread_start(void (*fn)(void *), void *arg);

static int64_t net_now_ms(void);
// From the OS's random source; good enough for masks and nonces.
static void net_random(void *out, size_t n);

// NULL-terminated string lists, copied for the network thread. *ok becomes
// false when out of memory.
static char **net_strv_copy(const char *const *list, bool *ok);
static void net_strv_free(char **list);

#ifdef _WIN32
#include <bcrypt.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#endif

typedef struct {
   void (*fn)(void *);
   void *arg;
} thread_start;

// One thread per request or connection: a modest stack rather than the
// platform's default (8 MiB on Linux and macOS, 1 MiB on Windows). The
// deepest users are getaddrinfo and the TLS handshake.
#ifndef NET_THREAD_STACK
#define NET_THREAD_STACK (256 * 1024)
#endif

#ifdef _WIN32

static void net_mutex_init(net_mutex *m) {
   InitializeCriticalSection(m);
}

static void net_mutex_destroy(net_mutex *m) {
   DeleteCriticalSection(m);
}

static void net_mutex_lock(net_mutex *m) {
   EnterCriticalSection(m);
}

static void net_mutex_unlock(net_mutex *m) {
   LeaveCriticalSection(m);
}

static void net_slock_lock(net_slock *l) {
   AcquireSRWLockExclusive(l);
}

static void net_slock_unlock(net_slock *l) {
   ReleaseSRWLockExclusive(l);
}

static void net_scond_wait(net_scond *c, net_slock *l, int64_t deadline) {
   DWORD ms = INFINITE;
   if (deadline >= 0) {
      int64_t left = deadline - net_now_ms();
      ms = left <= 0 ? 0 : left > 86400000 ? 86400000 : (DWORD)left;
   }
   SleepConditionVariableSRW(c, l, ms, 0);
}

static void net_scond_broadcast(net_scond *c) {
   WakeAllConditionVariable(c);
}

static DWORD WINAPI thread_main(LPVOID arg) {
   thread_start s = *(thread_start *)arg;
   NET_FREE(arg);
   s.fn(s.arg);
   return 0;
}

static bool net_thread_start(void (*fn)(void *), void *arg) {
   thread_start *s = NET_MALLOC(sizeof(*s));
   if (!s)
      return false;
   s->fn = fn;
   s->arg = arg;
   HANDLE t = CreateThread(NULL, NET_THREAD_STACK, thread_main, s,
                           STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
   if (!t) {
      NET_FREE(s);
      return false;
   }
   CloseHandle(t);
   return true;
}

static int64_t net_now_ms(void) {
   return (int64_t)GetTickCount64();
}

static void net_random(void *out, size_t n) {
   BCryptGenRandom(NULL, out, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
}

#else

static void net_mutex_init(net_mutex *m) {
   pthread_mutex_init(m, NULL);
}

static void net_mutex_destroy(net_mutex *m) {
   pthread_mutex_destroy(m);
}

static void net_mutex_lock(net_mutex *m) {
   pthread_mutex_lock(m);
}

static void net_mutex_unlock(net_mutex *m) {
   pthread_mutex_unlock(m);
}

static void net_slock_lock(net_slock *l) {
   pthread_mutex_lock(l);
}

static void net_slock_unlock(net_slock *l) {
   pthread_mutex_unlock(l);
}

static void net_scond_wait(net_scond *c, net_slock *l, int64_t deadline) {
   if (deadline < 0) {
      pthread_cond_wait(c, l);
      return;
   }
   int64_t left = deadline - net_now_ms();
   if (left <= 0)
      return;
   // The condition's clock is the wall clock; only the interval matters.
   struct timespec ts;
   clock_gettime(CLOCK_REALTIME, &ts);
   ts.tv_sec += (time_t)(left / 1000);
   ts.tv_nsec += (long)(left % 1000) * 1000000;
   if (ts.tv_nsec >= 1000000000) {
      ts.tv_sec++;
      ts.tv_nsec -= 1000000000;
   }
   pthread_cond_timedwait(c, l, &ts);
}

static void net_scond_broadcast(net_scond *c) {
   pthread_cond_broadcast(c);
}

static void *thread_main(void *arg) {
   thread_start s = *(thread_start *)arg;
   NET_FREE(arg);
   // Writes to a closed socket return EPIPE instead of killing the process.
   sigset_t sigpipe;
   sigemptyset(&sigpipe);
   sigaddset(&sigpipe, SIGPIPE);
   pthread_sigmask(SIG_BLOCK, &sigpipe, NULL);
   s.fn(s.arg);
   return NULL;
}

static bool net_thread_start(void (*fn)(void *), void *arg) {
   thread_start *s = NET_MALLOC(sizeof(*s));
   if (!s)
      return false;
   s->fn = fn;
   s->arg = arg;
   pthread_attr_t attr;
   pthread_attr_init(&attr);
   pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
   size_t stack = NET_THREAD_STACK;
#ifdef PTHREAD_STACK_MIN
   if (stack < (size_t)PTHREAD_STACK_MIN)
      stack = (size_t)PTHREAD_STACK_MIN;
#endif
   pthread_attr_setstacksize(&attr, stack); // keeps the default if refused
   pthread_t t;
   int r = pthread_create(&t, &attr, thread_main, s);
   pthread_attr_destroy(&attr);
   if (r != 0) {
      NET_FREE(s);
      return false;
   }
   return true;
}

static int64_t net_now_ms(void) {
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void net_random(void *out, size_t n) {
   uint8_t *p = out;
   size_t got = 0;
   int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
   if (fd >= 0) {
      while (got < n) {
         ssize_t r = read(fd, p + got, n - got);
         if (r <= 0)
            break;
         got += (size_t)r;
      }
      close(fd);
   }
   // No /dev/urandom (a chroot): the clock and an address beat zeros.
   uint64_t s = (uint64_t)net_now_ms() ^ (uint64_t)(uintptr_t)out ^
                0x9E3779B97F4A7C15ull;
   for (; got < n; got++) {
      s ^= s >> 12;
      s ^= s << 25;
      s ^= s >> 27;
      p[got] = (uint8_t)((s * 2685821657736338717ull) >> 56);
   }
}

#endif

static char **net_strv_copy(const char *const *list, bool *ok) {
   if (!list)
      return NULL;
   size_t n = 0;
   while (list[n])
      n++;
   char **copy = NET_CALLOC(n + 1, sizeof(*copy));
   if (!copy) {
      *ok = false;
      return NULL;
   }
   for (size_t i = 0; i < n; i++) {
      size_t len = strlen(list[i]) + 1;
      copy[i] = NET_MALLOC(len);
      if (!copy[i]) {
         *ok = false; // the list ends here, so net_strv_free frees it all
         break;
      }
      memcpy(copy[i], list[i], len);
   }
   return copy;
}

static void net_strv_free(char **list) {
   for (size_t i = 0; list && list[i]; i++)
      NET_FREE(list[i]);
   NET_FREE(list);
}

#endif // !__EMSCRIPTEN__
// ==== url ====================================================================

/* http://, https://, ws:// and wss:// URLs. */

typedef enum { NET_HTTP, NET_WS } net_scheme;

typedef struct {
   net_scheme scheme;
   bool secure; // https or wss
   bool ipv6;   // host was written as [literal]
   char host[256];
   int port;
   char *path; // path and query, at least "/"; allocated
} net_url;

// 0 on success, -1 for anything that isn't a usable URL of the four schemes
// (or out of memory). On success free it with net_url_free.
static int net_url_parse(const char *url, net_url *u);
static void net_url_free(net_url *u);
// The Host header value: brackets for IPv6, the port unless it's the default.
// Returns the length, or -1 if it doesn't fit.
static int net_url_host_header(const net_url *u, char *out, size_t cap);

// The URL back as a string ("https://host[:port]/path?query"), malloc'd;
// NULL when out of memory.
static char *net_url_string(const net_url *u);

static bool ascii_prefix(const char *s, const char *prefix) {
   for (; *prefix; s++, prefix++) {
      if (tolower((unsigned char)*s) != *prefix)
         return false;
   }
   return true;
}

static bool url_char_ok(char c) {
   return (unsigned char)c > 0x20 && (unsigned char)c != 0x7f;
}

static int net_url_parse(const char *url, net_url *u) {
   static const struct {
      const char *prefix;
      net_scheme scheme;
      bool secure;
   } schemes[] = {
       {"https://", NET_HTTP, true},
       {"http://", NET_HTTP, false},
       {"wss://", NET_WS, true},
       {"ws://", NET_WS, false},
   };
   memset(u, 0, sizeof(*u));
   const char *p = NULL;
   for (size_t i = 0; i < sizeof(schemes) / sizeof(schemes[0]); i++) {
      if (ascii_prefix(url, schemes[i].prefix)) {
         u->scheme = schemes[i].scheme;
         u->secure = schemes[i].secure;
         p = url + strlen(schemes[i].prefix);
         break;
      }
   }
   if (!p)
      return -1;

   const char *host = p, *host_end;
   if (*p == '[') {
      host = ++p;
      while (*p && *p != ']')
         p++;
      if (*p != ']')
         return -1;
      host_end = p++;
      u->ipv6 = true;
   } else {
      while (*p && *p != ':' && *p != '/' && *p != '?' && *p != '#')
         p++;
      host_end = p;
   }
   size_t host_len = (size_t)(host_end - host);
   if (host_len == 0 || host_len >= sizeof(u->host))
      return -1;
   for (const char *c = host; c < host_end; c++) {
      if (!url_char_ok(*c) || *c == '@' || *c == '/')
         return -1;
   }
   memcpy(u->host, host, host_len);

   u->port = u->secure ? 443 : 80;
   if (*p == ':') {
      long port = 0;
      int digits = 0;
      for (p++; *p >= '0' && *p <= '9'; p++, digits++) {
         port = port * 10 + (*p - '0');
         if (port > 65535)
            return -1;
      }
      if (digits == 0 || port == 0)
         return -1;
      u->port = (int)port;
   }
   if (*p && *p != '/' && *p != '?' && *p != '#')
      return -1;

   size_t len = strcspn(p, "#");
   u->path = NET_MALLOC(len + 2);
   if (!u->path)
      return -1;
   size_t n = 0;
   if (*p != '/')
      u->path[n++] = '/';
   for (size_t i = 0; i < len; i++) {
      if (!url_char_ok(p[i])) {
         net_url_free(u);
         return -1;
      }
      u->path[n++] = p[i];
   }
   u->path[n] = '\0';
   return 0;
}

static void net_url_free(net_url *u) {
   NET_FREE(u->path);
   u->path = NULL;
}

static int net_url_host_header(const net_url *u, char *out, size_t cap) {
   int n;
   const char *open = u->ipv6 ? "[" : "", *close = u->ipv6 ? "]" : "";
   if (u->port == (u->secure ? 443 : 80))
      n = snprintf(out, cap, "%s%s%s", open, u->host, close);
   else
      n = snprintf(out, cap, "%s%s%s:%d", open, u->host, close, u->port);
   return n < 0 || (size_t)n >= cap ? -1 : n;
}

static const char *scheme_name(const net_url *u) {
   return u->scheme == NET_HTTP ? (u->secure ? "https" : "http")
                                : (u->secure ? "wss" : "ws");
}

static char *net_url_string(const net_url *u) {
   char host[300];
   if (net_url_host_header(u, host, sizeof(host)) < 0)
      return NULL;
   size_t n = strlen(scheme_name(u)) + 3 + strlen(host) + strlen(u->path) + 1;
   char *out = NET_MALLOC(n);
   if (out)
      snprintf(out, n, "%s://%s%s", scheme_name(u), host, u->path);
   return out;
}

// Removes . and .. segments from the path in p[0..len) (RFC 3986 5.2.4),
// writing a path starting with '/' to out. Returns its length.
// Following redirects (the native HTTP client): the browser does its own.
#ifndef __EMSCRIPTEN__

static size_t remove_dots(const char *p, size_t len, char *out) {
   size_t n = 0;
   size_t i = 0;
   while (i < len) {
      // One segment: from the '/' at i to the next '/' or the end.
      size_t j = i + 1;
      while (j < len && p[j] != '/')
         j++;
      const char *seg = p + i + 1;
      size_t seg_len = j - i - 1;
      bool last = j >= len;
      if (seg_len == 1 && seg[0] == '.') {
         if (last)
            out[n++] = '/';
      } else if (seg_len == 2 && seg[0] == '.' && seg[1] == '.') {
         while (n > 0 && out[n - 1] != '/')
            n--;
         if (n > 0)
            n--; // the '/' before the removed segment
         if (last)
            out[n++] = '/';
      } else {
         out[n++] = '/';
         memcpy(out + n, seg, seg_len);
         n += seg_len;
      }
      i = j;
   }
   if (n == 0)
      out[n++] = '/';
   return n;
}

static bool path_chars_ok(const char *p, size_t n) {
   for (size_t i = 0; i < n; i++) {
      if (!url_char_ok(p[i]))
         return false;
   }
   return true;
}

// Replaces u->path ("path?query") with its dot segments removed.
static int normalise(net_url *u) {
   size_t len = strlen(u->path);
   const char *q = strchr(u->path, '?');
   size_t only = q ? (size_t)(q - u->path) : len;
   char *out = NET_MALLOC(len + 2);
   if (!out)
      return -1;
   size_t m = remove_dots(u->path, only, out);
   memcpy(out + m, u->path + only, len - only + 1);
   NET_FREE(u->path);
   u->path = out;
   return 0;
}

// Resolves ref (e.g. a Location header, not NUL-terminated) against base, as
// RFC 3986 section 5: absolute, //host, /path, ?query or a relative path,
// with . and .. segments removed; the fragment is dropped. 0 on success, -1
// if the result isn't a usable URL of base's kind (http or ws). On success
// free *out with net_url_free.
static int net_url_resolve(const net_url *base, const char *ref, size_t ref_len,
                           net_url *out) {
   // Drop the fragment and surrounding whitespace.
   const char *hash = memchr(ref, '#', ref_len);
   if (hash)
      ref_len = (size_t)(hash - ref);
   while (ref_len && (*ref == ' ' || *ref == '\t')) {
      ref++;
      ref_len--;
   }
   while (ref_len && (ref[ref_len - 1] == ' ' || ref[ref_len - 1] == '\t'))
      ref_len--;

   // scheme: or //, then the reference is (nearly) the whole URL.
   size_t k = 0;
   while (k < ref_len && (isalnum((unsigned char)ref[k]) || ref[k] == '+' ||
                          ref[k] == '-' || ref[k] == '.'))
      k++;
   bool has_scheme = k > 0 && k < ref_len && ref[k] == ':' &&
                     isalpha((unsigned char)ref[0]);
   if (has_scheme || (ref_len >= 2 && ref[0] == '/' && ref[1] == '/')) {
      const char *scheme = has_scheme ? "" : scheme_name(base);
      size_t sl = strlen(scheme);
      char *joined = NET_MALLOC(sl + 1 + ref_len + 1);
      if (!joined)
         return -1;
      snprintf(joined, sl + 2, "%s%s", scheme, has_scheme ? "" : ":");
      size_t n = strlen(joined);
      memcpy(joined + n, ref, ref_len);
      joined[n + ref_len] = '\0';
      int rc = net_url_parse(joined, out);
      NET_FREE(joined);
      if (rc != 0)
         return -1;
      if (out->scheme != base->scheme || normalise(out) != 0) {
         net_url_free(out);
         return -1;
      }
      return 0;
   }

   // Same origin: build "path?query", then normalise it.
   if (!path_chars_ok(ref, ref_len))
      return -1;
   const char *bq = strchr(base->path, '?');
   size_t base_len = strlen(base->path);
   size_t base_plen = bq ? (size_t)(bq - base->path) : base_len;
   char *path = NET_MALLOC(base_len + ref_len + 2);
   if (!path)
      return -1;
   size_t n;
   if (ref_len == 0) {
      memcpy(path, base->path, base_len);
      n = base_len;
   } else if (ref[0] == '?') {
      memcpy(path, base->path, base_plen);
      memcpy(path + base_plen, ref, ref_len);
      n = base_plen + ref_len;
   } else if (ref[0] == '/') {
      memcpy(path, ref, ref_len);
      n = ref_len;
   } else {
      size_t dir = base_plen;
      while (dir > 0 && base->path[dir - 1] != '/')
         dir--;
      memcpy(path, base->path, dir);
      memcpy(path + dir, ref, ref_len);
      n = dir + ref_len;
   }
   path[n] = '\0';
   *out = *base;
   out->path = path;
   if (normalise(out) != 0) {
      net_url_free(out);
      return -1;
   }
   return 0;
}

// Same scheme, host (case-insensitive) and port.
static bool net_url_same_origin(const net_url *a, const net_url *b) {
   if (a->scheme != b->scheme || a->secure != b->secure || a->port != b->port)
      return false;
   for (size_t i = 0;; i++) {
      if (tolower((unsigned char)a->host[i]) !=
          tolower((unsigned char)b->host[i]))
         return false;
      if (!a->host[i])
         return true;
   }
}

#endif // !__EMSCRIPTEN__

size_t net_url_encode(const char *in, size_t len, char *out, size_t cap) {
   static const char hex[] = "0123456789ABCDEF";
   size_t n = 0;
   for (size_t i = 0; i < len; i++) {
      unsigned char ch = (unsigned char)in[i];
      char enc[3] = {(char)ch, 0, 0};
      size_t k = 1;
      if (!isalnum(ch) || ch >= 0x80) {
         if (ch != '-' && ch != '.' && ch != '_' && ch != '~') {
            enc[0] = '%';
            enc[1] = hex[ch >> 4];
            enc[2] = hex[ch & 15];
            k = 3;
         }
      }
      for (size_t j = 0; j < k; j++, n++) {
         if (n + 1 < cap)
            out[n] = enc[j];
      }
   }
   if (cap)
      out[n < cap ? n : cap - 1] = '\0';
   return n;
}
// ==== conn ===================================================================

#ifndef __EMSCRIPTEN__

/* The core: one TCP connection, optionally TLS, with the OS's TLS and
 * certificate store. Not in the browser build, which has no sockets.
 *
 * A connection is driven by one network thread: dial, then read / write,
 * which never block, and wait, which blocks until the socket is ready, the
 * deadline passes or another thread calls net_conn_wake. net_conn_wake and
 * net_conn_cancel are the only functions other threads may call, and only
 * until net_conn_free.
 *
 * Deadlines are net_now_ms() values; -1 means none.
 */

typedef struct net_conn net_conn;

// Results of read and write besides a byte count.
enum { NET_CONN_AGAIN = 0, NET_CONN_ERR = -1, NET_CONN_EOF = -2 };

// net_conn_code after net_conn_cancel; never passed to a callback.
#define NET_ERR_CANCELLED (-1)

// Backends: records why the call failed, as a NET_ERR_* code (the API) and a
// message. Each backend's struct has `int code` and `char error[256]`.
#define NET_CONN_FAIL(c, err, ...)                                             \
   ((c)->code = (err),                                                        \
    (void)snprintf((c)->error, sizeof((c)->error), __VA_ARGS__))

// Events for wait.
enum { NET_READ = 1, NET_WRITE = 2, NET_WAKE = 4 };

static net_conn *net_conn_new(void);

// Resolves host and connects, then does the TLS handshake and verifies the
// certificate against host when tls is set, with opts (may be NULL; must
// outlive the connection). False with net_conn_error set.
static bool net_conn_dial(net_conn *c, const char *host, int port,
                          bool tls, const net_tls *opts,
                          int64_t deadline);

// The backends that take certificates as DER (libssl reads PEM itself).
#if (defined(__APPLE__) && !defined(NET_BACKEND_UNIX)) || defined(_WIN32)
#define NET_CONN_DER_CERTS
// The next certificate in a PEM text, as DER: *der (malloc'd, *len bytes)
// and *pem moves past it. False when there are no more, or out of memory.
static bool net_pem_next(const char **pem, unsigned char **der,
                         size_t *len);
#endif

// > 0: bytes read. NET_CONN_AGAIN: nothing yet, wait for NET_READ. NET_CONN_EOF: the
// peer closed the connection. NET_CONN_ERR: see net_conn_error.
static long net_conn_read(net_conn *c, void *buf, size_t n);
// > 0: bytes taken. NET_CONN_AGAIN: wait for NET_WRITE. NET_CONN_ERR.
static long net_conn_write(net_conn *c, const void *buf, size_t n);

// Waits for any of events (NET_READ, NET_WRITE). Returns the events that are
// ready, possibly with NET_WAKE, 0 at the deadline, or NET_CONN_ERR when the
// connection was cancelled or poll itself failed. A ready event means "try
// the call again", not that it will move bytes.
static int net_conn_wait(net_conn *c, int events, int64_t deadline);

// Any thread: makes the current or next wait return NET_WAKE.
static void net_conn_wake(net_conn *c);
// Any thread: makes dial and wait fail with "cancelled" from now on.
static void net_conn_cancel(net_conn *c);

// Blocking helpers for request / response phases, on top of the above;
// wake-ups are ignored. write_all: false on error or at the deadline
// ("timed out"). read_some: > 0, NET_CONN_EOF or NET_CONN_ERR (also at the deadline).
static bool net_conn_write_all(net_conn *c, const void *buf, size_t n,
                               int64_t deadline);
static long net_conn_read_some(net_conn *c, void *buf, size_t n,
                               int64_t deadline);

// Why the last call failed: a message and a NET_ERR_* code.
static const char *net_conn_error(const net_conn *c);
static int net_conn_code(const net_conn *c);

static void net_conn_free(net_conn *c);

/* Picks the core's backend for this platform. Define NET_BACKEND_UNIX to use
 * the POSIX backend on Apple systems too (the tests do, to cover it on
 * macOS). */

#if defined(__APPLE__) && !defined(NET_BACKEND_UNIX)
/* Apple core: Network.framework does TCP and TLS (with the system trust
 * store). nw_connection is asynchronous: its handlers run on a private serial
 * queue and leave results here under lock, and the network thread waits on
 * cond for them.
 *
 * Every handler holds a "pending" count, and net_conn_free waits for the
 * connection to be cancelled and that count to reach zero before freeing, so
 * no handler can touch freed memory.
 */

#include <Network/Network.h>
#include <Security/Security.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <pthread.h>

// Bytes handed to nw_connection_send and not yet confirmed. Above this,
// write returns NET_CONN_AGAIN.
#define SEND_LIMIT (1u << 20)
#define RECEIVE_MAX 65536

struct net_conn {
   pthread_mutex_t lock;
   pthread_cond_t cond;
   dispatch_queue_t queue;
   nw_connection_t conn;

   bool ready, failed, finished; // finished: the cancelled state arrived
   bool cancelled, woken;
   int pending; // handlers still to run: receives, sends

   bool receiving, eof;
   uint8_t *in;
   size_t in_len, in_pos, in_cap;
   size_t send_bytes;
   CFArrayRef anchors; // extra trusted certificates (net_tls.ca_pem)

   int code;
   char error[256];
};

static net_conn *net_conn_new(void) {
   net_conn *c = NET_CALLOC(1, sizeof(*c));
   if (!c)
      return NULL;
   pthread_mutex_init(&c->lock, NULL);
   pthread_cond_init(&c->cond, NULL);
   return c;
}

static const char *net_conn_error(const net_conn *c) {
   return c->error;
}

static int net_conn_code(const net_conn *c) {
   return c->code;
}

/* Errors */

static const char *tls_error_string(int code) {
   switch (code) {
   case -9807:
      return "invalid certificate chain";
   case -9808:
      return "bad certificate";
   case -9812:
      return "unknown root certificate";
   case -9813:
      return "no root certificate";
   case -9814:
      return "certificate expired";
   case -9815:
      return "certificate not yet valid";
   case -9843:
      return "certificate host name mismatch";
   default:
      return "handshake failed";
   }
}

static bool is_cert_error(int code) {
   switch (code) {
   case -9807: // errSSLXCertChainInvalid
   case -9808: // errSSLBadCert
   case -9812: // errSSLUnknownRootCert
   case -9813: // errSSLNoRootCert
   case -9814: // errSSLCertExpired
   case -9815: // errSSLCertNotYetValid
   case -9825: // errSSLPeerBadCert
   case -9843: // errSSLHostNameMismatch
      return true;
   default:
      return false;
   }
}

// Caller holds lock. Keeps the first error. kind is the NET_ERR_* code for
// message.
static void set_error(net_conn *c, nw_error_t error, int kind,
                      const char *message) {
   if (c->error[0])
      return;
   if (message || !error) {
      if (!message && c->ready)
         kind = NET_ERR_CLOSED;
      NET_CONN_FAIL(c, kind, "%s", message ? message : "connection failed");
      return;
   }
   int code = nw_error_get_error_code(error);
   switch (nw_error_get_error_domain(error)) {
   case nw_error_domain_posix:
      NET_CONN_FAIL(c,
                    code == ETIMEDOUT ? NET_ERR_TIMEOUT
                    : c->ready        ? NET_ERR_CLOSED
                                      : NET_ERR_CONNECT,
                    "%s", strerror(code));
      break;
   case nw_error_domain_dns:
      NET_CONN_FAIL(c, NET_ERR_DNS, "DNS lookup failed (%d)", code);
      break;
   case nw_error_domain_tls:
      NET_CONN_FAIL(c, is_cert_error(code) ? NET_ERR_CERT : NET_ERR_TLS,
                    "TLS: %s (%d)", tls_error_string(code), code);
      break;
   default:
      NET_CONN_FAIL(c, c->ready ? NET_ERR_CLOSED : NET_ERR_CONNECT,
                    "network error %d", code);
      break;
   }
}

// Caller holds lock. Waits on cond until the deadline; false once it passed.
static bool cond_wait(net_conn *c, int64_t deadline) {
   if (deadline < 0) {
      pthread_cond_wait(&c->cond, &c->lock);
      return true;
   }
   int64_t left = deadline - net_now_ms();
   if (left <= 0)
      return false;
   struct timespec rel = {(time_t)(left / 1000), (long)(left % 1000) * 1000000};
   pthread_cond_timedwait_relative_np(&c->cond, &c->lock, &rel);
   return true;
}

/* Connecting */

static void on_state(net_conn *c, nw_connection_state_t state,
                     nw_error_t error) {
   pthread_mutex_lock(&c->lock);
   switch (state) {
   case nw_connection_state_ready:
      c->ready = true;
      break;
   case nw_connection_state_waiting:
      // Network.framework would keep retrying (e.g. connection refused);
      // the caller decides when to try again.
   case nw_connection_state_failed:
      set_error(c, error, NET_ERR_CONNECT, NULL);
      if (!c->failed) {
         c->failed = true;
         nw_connection_cancel(c->conn);
      }
      break;
   case nw_connection_state_cancelled:
      c->finished = true;
      break;
   default:
      break;
   }
   pthread_cond_broadcast(&c->cond);
   pthread_mutex_unlock(&c->lock);
}

// The certificates in pem as a CFArray of SecCertificate, or NULL if none
// parse.
static CFArrayRef pem_certificates(const char *pem) {
   CFMutableArrayRef certs =
       CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
   unsigned char *der;
   size_t len;
   while (certs && net_pem_next(&pem, &der, &len)) {
      CFDataRef data = CFDataCreate(NULL, der, (CFIndex)len);
      NET_FREE(der);
      SecCertificateRef cert =
          data ? SecCertificateCreateWithData(NULL, data) : NULL;
      if (data)
         CFRelease(data);
      if (cert) {
         CFArrayAppendValue(certs, cert);
         CFRelease(cert);
      }
   }
   if (certs && CFArrayGetCount(certs) == 0) {
      CFRelease(certs);
      certs = NULL;
   }
   return certs;
}

static bool net_conn_dial(net_conn *c, const char *host, int port, bool tls,
                          const net_tls *opts, int64_t deadline) {
   char port_str[8];
   snprintf(port_str, sizeof(port_str), "%d", port);
   nw_endpoint_t endpoint = nw_endpoint_create_host(host, port_str);
   if (!endpoint) {
      NET_CONN_FAIL(c, NET_ERR_DNS, "bad host name");
      return false;
   }

   bool skip_verify = tls && opts && opts->insecure_skip_verify;
   if (tls && !skip_verify && opts && opts->ca_pem) {
      c->anchors = pem_certificates(opts->ca_pem);
      if (!c->anchors) {
         nw_release(endpoint);
         NET_CONN_FAIL(c, NET_ERR_CERT, "TLS: no certificate in ca_pem");
         return false;
      }
   }
   CFArrayRef anchors = c->anchors;
   c->queue = dispatch_queue_create("net", DISPATCH_QUEUE_SERIAL);
   dispatch_queue_t queue = c->queue;

   nw_parameters_configure_protocol_block_t configure_tls =
       NW_PARAMETERS_DISABLE_PROTOCOL;
   if (tls) {
      configure_tls = ^(nw_protocol_options_t options) {
        sec_protocol_options_t sec = nw_tls_copy_sec_protocol_options(options);
        sec_protocol_options_set_min_tls_protocol_version(
            sec, tls_protocol_version_TLSv12);
        if (skip_verify || anchors) {
           sec_protocol_options_set_verify_block(
               sec,
               ^(sec_protocol_metadata_t metadata, sec_trust_t trust,
                 sec_protocol_verify_complete_t complete) {
                 (void)metadata;
                 if (skip_verify) {
                    complete(true);
                    return;
                 }
                 // The system's roots and ours; the host name policy is
                 // already on the trust.
                 SecTrustRef t = sec_trust_copy_ref(trust);
                 SecTrustSetAnchorCertificates(t, anchors);
                 SecTrustSetAnchorCertificatesOnly(t, false);
                 bool ok = SecTrustEvaluateWithError(t, NULL);
                 CFRelease(t);
                 complete(ok);
               },
               queue);
        }
        sec_release(sec);
      };
   }
   nw_parameters_t params = nw_parameters_create_secure_tcp(
       configure_tls, ^(nw_protocol_options_t options) {
         nw_tcp_options_set_no_delay(options, true);
       });

   c->conn = nw_connection_create(endpoint, params);
   nw_release(endpoint);
   nw_release(params);
   nw_connection_set_queue(c->conn, c->queue);
   nw_connection_set_state_changed_handler(
       c->conn, ^(nw_connection_state_t state, nw_error_t error) {
         on_state(c, state, error);
       });
   nw_connection_start(c->conn);

   pthread_mutex_lock(&c->lock);
   bool ok = false;
   for (;;) {
      if (c->cancelled) {
         NET_CONN_FAIL(c, NET_ERR_CANCELLED, "cancelled");
         break;
      }
      if (c->failed)
         break;
      if (c->ready) {
         ok = true;
         break;
      }
      if (!cond_wait(c, deadline)) {
         NET_CONN_FAIL(c, NET_ERR_TIMEOUT, "connection timed out");
         break;
      }
   }
   c->woken = false; // a wake-up while dialing means nothing yet
   pthread_mutex_unlock(&c->lock);
   return ok;
}

/* Reading */

// Caller holds lock. Claims the one outstanding receive; the caller then
// calls issue_receive after unlocking, since the handler takes the lock.
static bool claim_receive(net_conn *c) {
   if (c->receiving || c->eof || c->failed || !c->conn)
      return false;
   c->receiving = true;
   c->pending++;
   return true;
}

static void issue_receive(net_conn *c) {
   nw_connection_receive(
       c->conn, 1, RECEIVE_MAX,
       ^(dispatch_data_t content, nw_content_context_t context,
         bool is_complete, nw_error_t error) {
         pthread_mutex_lock(&c->lock);
         size_t size = content ? dispatch_data_get_size(content) : 0;
         if (size) {
            if (c->in_pos == c->in_len)
               c->in_pos = c->in_len = 0;
            if (c->in_len + size > c->in_cap) {
               if (c->in_pos) {
                  memmove(c->in, c->in + c->in_pos, c->in_len - c->in_pos);
                  c->in_len -= c->in_pos;
                  c->in_pos = 0;
               }
               size_t cap = c->in_cap ? c->in_cap : RECEIVE_MAX;
               while (cap < c->in_len + size)
                  cap *= 2;
               uint8_t *p = cap > c->in_cap ? NET_REALLOC(c->in, cap) : c->in;
               if (!p) {
                  set_error(c, NULL, NET_ERR_NOMEM, "out of memory");
                  c->failed = true;
                  size = 0;
               } else {
                  c->in = p;
                  c->in_cap = cap;
               }
            }
            if (size) {
               dispatch_data_apply(content, ^bool(dispatch_data_t region,
                                                  size_t offset,
                                                  const void *buffer,
                                                  size_t n) {
                 (void)region;
                 (void)offset;
                 memcpy(c->in + c->in_len, buffer, n);
                 c->in_len += n;
                 return true;
               });
            }
         }
         if (error) {
            set_error(c, error, NET_ERR_CONNECT, NULL);
            c->failed = true;
         } else if (is_complete &&
                    (!size || !context ||
                     nw_content_context_get_is_final(context))) {
            c->eof = true; // the peer closed its side
         }
         c->receiving = false;
         c->pending--;
         pthread_cond_broadcast(&c->cond);
         pthread_mutex_unlock(&c->lock);
       });
}

static long net_conn_read(net_conn *c, void *buf, size_t n) {
   pthread_mutex_lock(&c->lock);
   long r;
   if (c->in_pos < c->in_len) {
      size_t k = c->in_len - c->in_pos;
      if (k > n)
         k = n;
      memcpy(buf, c->in + c->in_pos, k);
      c->in_pos += k;
      r = (long)k;
   } else if (c->failed) {
      r = NET_CONN_ERR;
   } else if (c->eof) {
      r = NET_CONN_EOF;
   } else {
      r = NET_CONN_AGAIN;
   }
   bool receive = claim_receive(c);
   pthread_mutex_unlock(&c->lock);
   if (receive)
      issue_receive(c);
   return r;
}

/* Writing */

static long net_conn_write(net_conn *c, const void *buf, size_t n) {
   pthread_mutex_lock(&c->lock);
   if (c->failed) {
      pthread_mutex_unlock(&c->lock);
      return NET_CONN_ERR;
   }
   if (c->send_bytes >= SEND_LIMIT) {
      pthread_mutex_unlock(&c->lock);
      return NET_CONN_AGAIN;
   }
   size_t k = n < SEND_LIMIT ? n : SEND_LIMIT;
   c->send_bytes += k;
   c->pending++;
   pthread_mutex_unlock(&c->lock);

   // DESTRUCTOR_DEFAULT copies the bytes now.
   dispatch_data_t data =
       dispatch_data_create(buf, k, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
   nw_connection_send(c->conn, data, NW_CONNECTION_DEFAULT_MESSAGE_CONTEXT,
                      false, ^(nw_error_t error) {
                        pthread_mutex_lock(&c->lock);
                        c->send_bytes -= k;
                        if (error) {
                           set_error(c, error, NET_ERR_CONNECT, NULL);
                           c->failed = true;
                        }
                        c->pending--;
                        pthread_cond_broadcast(&c->cond);
                        pthread_mutex_unlock(&c->lock);
                      });
   dispatch_release(data);
   return (long)k;
}

/* Waiting */

static int net_conn_wait(net_conn *c, int events, int64_t deadline) {
   pthread_mutex_lock(&c->lock);
   int ready = 0;
   for (;;) {
      if (c->cancelled) {
         NET_CONN_FAIL(c, NET_ERR_CANCELLED, "cancelled");
         ready = NET_CONN_ERR;
         break;
      }
      if (c->woken) {
         c->woken = false;
         ready |= NET_WAKE;
      }
      if ((events & NET_READ) &&
          (c->in_pos < c->in_len || c->eof || c->failed))
         ready |= NET_READ;
      if ((events & NET_WRITE) && (c->send_bytes < SEND_LIMIT || c->failed))
         ready |= NET_WRITE;
      if (ready)
         break;
      if ((events & NET_READ) && claim_receive(c)) {
         pthread_mutex_unlock(&c->lock);
         issue_receive(c);
         pthread_mutex_lock(&c->lock);
         continue; // it may have completed meanwhile
      }
      if (!cond_wait(c, deadline))
         break;
   }
   pthread_mutex_unlock(&c->lock);
   return ready;
}

static void net_conn_wake(net_conn *c) {
   pthread_mutex_lock(&c->lock);
   c->woken = true;
   pthread_cond_broadcast(&c->cond);
   pthread_mutex_unlock(&c->lock);
}

static void net_conn_cancel(net_conn *c) {
   pthread_mutex_lock(&c->lock);
   c->cancelled = true;
   pthread_cond_broadcast(&c->cond);
   pthread_mutex_unlock(&c->lock);
}

/* Freeing */

static void net_conn_free(net_conn *c) {
   if (!c)
      return;
   if (c->conn) {
      nw_connection_cancel(c->conn);
      pthread_mutex_lock(&c->lock);
      while (!c->finished || c->pending > 0)
         pthread_cond_wait(&c->cond, &c->lock);
      pthread_mutex_unlock(&c->lock);
      nw_release(c->conn);
      dispatch_release(c->queue);
   }
   if (c->anchors)
      CFRelease(c->anchors);
   pthread_mutex_destroy(&c->lock);
   pthread_cond_destroy(&c->cond);
   NET_FREE(c->in);
   NET_FREE(c);
}
#elif defined(_WIN32)
/* Windows core: Winsock with select, and for TLS SChannel through SSPI (the
 * Windows certificate store, automatic validation of the chain and the host
 * name). Windows 8 or later. A loopback UDP socket is the wake-up: other
 * threads send it a datagram, and select watches it with the connection.
 *
 * TLS buffers: in holds received bytes not yet decrypted; DecryptMessage
 * works in place, so plain points into in until it has been read, and then
 * the record is dropped. out holds an encrypted record not yet sent.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#define SECURITY_WIN32
#include <schannel.h>
#include <security.h>

struct net_conn {
   SOCKET sock;
   SOCKET wake; // UDP, bound to 127.0.0.1
   struct sockaddr_in wake_addr;
   volatile LONG cancelled;
   bool wsa;

   bool tls;
   CredHandle cred;
   CtxtHandle ctx;
   bool have_cred, have_ctx;
   SecPkgContext_StreamSizes sizes;
   char *in;
   size_t in_len, in_cap;
   char *plain;
   size_t plain_len, record_len; // record_len: bytes of in under plain
   bool incomplete; // in holds only part of a record
   char *out;
   size_t out_len, out_pos, out_cap;
   bool eof;

   int code;
   char error[256];
};

// kind: the NET_ERR_* code.
static void win_error(net_conn *c, int kind, const char *doing, DWORD e) {
   char buf[200] = "";
   DWORD n = FormatMessageA(
       FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, e, 0,
       buf, sizeof(buf), NULL);
   while (n && (buf[n - 1] == '\r' || buf[n - 1] == '\n' || buf[n - 1] == '.'))
      buf[--n] = '\0';
   NET_CONN_FAIL(c, kind, "%s%s%s (%lu)", doing, doing[0] ? ": " : "",
                 n ? buf : "error", (unsigned long)e);
}

static void tls_error(net_conn *c, SECURITY_STATUS st) {
   const char *what = NULL;
   int kind = NET_ERR_CERT;
   switch (st) {
   case SEC_E_UNTRUSTED_ROOT:
   case CERT_E_UNTRUSTEDROOT:
   case CERT_E_CHAINING:
      what = "untrusted certificate authority";
      break;
   case SEC_E_CERT_EXPIRED:
   case CERT_E_EXPIRED:
      what = "certificate expired or not yet valid";
      break;
   case SEC_E_WRONG_PRINCIPAL:
   case CERT_E_CN_NO_MATCH:
      what = "certificate host name mismatch";
      break;
   case CRYPT_E_REVOKED:
   case CERT_E_REVOKED:
      what = "certificate revoked";
      break;
   case SEC_E_CERT_UNKNOWN:
      what = "bad certificate";
      break;
   case SEC_E_ALGORITHM_MISMATCH:
      what = "no common protocol version or cipher";
      kind = NET_ERR_TLS;
      break;
   default:
      kind = NET_ERR_TLS;
      break;
   }
   if (what)
      NET_CONN_FAIL(c, kind, "TLS: %s", what);
   else
      win_error(c, kind, "TLS", (DWORD)st);
}

/* Lifetime */

static net_conn *net_conn_new(void) {
   net_conn *c = NET_CALLOC(1, sizeof(*c));
   if (!c)
      return NULL;
   c->sock = c->wake = INVALID_SOCKET;
   WSADATA wsa;
   if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
      NET_FREE(c);
      return NULL;
   }
   c->wsa = true;

   c->wake = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
   c->wake_addr.sin_family = AF_INET;
   c->wake_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
   int len = sizeof(c->wake_addr);
   u_long one = 1;
   if (c->wake == INVALID_SOCKET ||
       bind(c->wake, (struct sockaddr *)&c->wake_addr, len) != 0 ||
       getsockname(c->wake, (struct sockaddr *)&c->wake_addr, &len) != 0 ||
       ioctlsocket(c->wake, FIONBIO, &one) != 0) {
      net_conn_free(c);
      return NULL;
   }
   return c;
}

static void net_conn_free(net_conn *c) {
   if (!c)
      return;
   if (c->have_ctx)
      DeleteSecurityContext(&c->ctx);
   if (c->have_cred)
      FreeCredentialsHandle(&c->cred);
   if (c->sock != INVALID_SOCKET)
      closesocket(c->sock);
   if (c->wake != INVALID_SOCKET)
      closesocket(c->wake);
   if (c->wsa)
      WSACleanup();
   NET_FREE(c->in);
   NET_FREE(c->out);
   NET_FREE(c);
}

static const char *net_conn_error(const net_conn *c) {
   return c->error;
}

static int net_conn_code(const net_conn *c) {
   return c->code;
}

static void net_conn_wake(net_conn *c) {
   sendto(c->wake, "x", 1, 0, (struct sockaddr *)&c->wake_addr,
          sizeof(c->wake_addr));
}

static void net_conn_cancel(net_conn *c) {
   InterlockedExchange(&c->cancelled, 1);
   net_conn_wake(c);
}

static void drain_wake(net_conn *c) {
   char buf[64];
   while (recv(c->wake, buf, sizeof(buf), 0) > 0) {
   }
}

// A failed recv or send on the open connection.
static void io_error(net_conn *c) {
   DWORD e = (DWORD)WSAGetLastError();
   win_error(c, e == WSAETIMEDOUT ? NET_ERR_TIMEOUT : NET_ERR_CLOSED, "", e);
}

/* Sending encrypted records */

// Sends what is left of out. False on a socket error.
static bool flush_out(net_conn *c) {
   while (c->out_pos < c->out_len) {
      size_t n = c->out_len - c->out_pos;
      int r = send(c->sock, c->out + c->out_pos, n > INT_MAX ? INT_MAX : (int)n,
                   0);
      if (r == SOCKET_ERROR) {
         if (WSAGetLastError() == WSAEWOULDBLOCK)
            return true;
         io_error(c);
         return false;
      }
      c->out_pos += (size_t)r;
   }
   c->out_pos = c->out_len = 0;
   return true;
}

static bool conn_reserve(char **buf, size_t *cap, size_t need) {
   if (need <= *cap)
      return true;
   char *p = NET_REALLOC(*buf, need);
   if (!p)
      return false;
   *buf = p;
   *cap = need;
   return true;
}

// Queues a handshake token for sending.
static bool queue_out(net_conn *c, const void *data, size_t len) {
   if (!conn_reserve(&c->out, &c->out_cap, c->out_len + len)) {
      NET_CONN_FAIL(c, NET_ERR_NOMEM, "out of memory");
      return false;
   }
   memcpy(c->out + c->out_len, data, len);
   c->out_len += len;
   return true;
}

/* Waiting */

// select on the socket (read and / or write, and errors for connect) and the
// wake-up socket.
static int select_socket(net_conn *c, bool rd, bool wr, int64_t deadline) {
   for (;;) {
      if (InterlockedCompareExchange(&c->cancelled, 0, 0)) {
         NET_CONN_FAIL(c, NET_ERR_CANCELLED, "cancelled");
         return NET_CONN_ERR;
      }
      struct timeval tv, *ptv = NULL;
      if (deadline >= 0) {
         int64_t left = deadline - net_now_ms();
         if (left <= 0)
            return 0;
         if (left > 86400000)
            left = 86400000;
         tv.tv_sec = (long)(left / 1000);
         tv.tv_usec = (long)(left % 1000) * 1000;
         ptv = &tv;
      }
      fd_set rs, websocket, es;
      FD_ZERO(&rs);
      FD_ZERO(&websocket);
      FD_ZERO(&es);
      FD_SET(c->wake, &rs);
      if (rd)
         FD_SET(c->sock, &rs);
      if (wr)
         FD_SET(c->sock, &websocket);
      FD_SET(c->sock, &es);
      int r = select(0, &rs, &websocket, &es, ptv);
      if (r == SOCKET_ERROR) {
         win_error(c, NET_ERR_CLOSED, "select", (DWORD)WSAGetLastError());
         return NET_CONN_ERR;
      }
      int ready = 0;
      if (FD_ISSET(c->wake, &rs)) {
         drain_wake(c);
         if (InterlockedCompareExchange(&c->cancelled, 0, 0))
            continue;
         ready |= NET_WAKE;
      }
      if (FD_ISSET(c->sock, &rs) || FD_ISSET(c->sock, &websocket) ||
          FD_ISSET(c->sock, &es))
         ready |= NET_READ | NET_WRITE;
      if (ready)
         return ready;
   }
}

static int net_conn_wait(net_conn *c, int events, int64_t deadline) {
   // Decrypted or undecrypted bytes may already be here.
   if ((events & NET_READ) &&
       (c->plain_len || (c->tls && c->in_len && !c->incomplete)))
      return NET_READ;
   for (;;) {
      bool pending = c->out_pos < c->out_len;
      int r = select_socket(c, (events & NET_READ) != 0,
                            (events & NET_WRITE) || pending, deadline);
      if (r <= 0)
         return r;
      if (pending && (r & NET_WRITE)) {
         if (!flush_out(c))
            return events & (NET_READ | NET_WRITE); // the next call fails
         // A pending record alone isn't something the caller waits for.
         if (!(r & NET_WAKE) && !(events & NET_READ) &&
             c->out_pos < c->out_len)
            continue;
      }
      if (r & (NET_READ | NET_WRITE))
         r = (r & NET_WAKE) | (events & (NET_READ | NET_WRITE));
      return r;
   }
}

/* Plain I/O */

static long sock_read(net_conn *c, void *buf, size_t n) {
   int r = recv(c->sock, buf, n > INT_MAX ? INT_MAX : (int)n, 0);
   if (r > 0)
      return r;
   if (r == 0)
      return NET_CONN_EOF;
   if (WSAGetLastError() == WSAEWOULDBLOCK)
      return NET_CONN_AGAIN;
   io_error(c);
   return NET_CONN_ERR;
}

static long sock_write(net_conn *c, const void *buf, size_t n) {
   int r = send(c->sock, buf, n > INT_MAX ? INT_MAX : (int)n, 0);
   if (r >= 0)
      return r;
   if (WSAGetLastError() == WSAEWOULDBLOCK)
      return NET_CONN_AGAIN;
   io_error(c);
   return NET_CONN_ERR;
}

/* TLS */

#define TLS_FLAGS                                                              \
   (ISC_REQ_USE_SUPPLIED_CREDS | ISC_REQ_ALLOCATE_MEMORY |                     \
    ISC_REQ_CONFIDENTIALITY | ISC_REQ_REPLAY_DETECT |                          \
    ISC_REQ_SEQUENCE_DETECT | ISC_REQ_STREAM)

// Receives more ciphertext into in. NET_CONN_AGAIN, NET_CONN_EOF, NET_CONN_ERR or bytes.
static long receive_more(net_conn *c) {
   size_t need = c->sizes.cbMaximumMessage
                     ? c->sizes.cbHeader + c->sizes.cbMaximumMessage +
                           c->sizes.cbTrailer
                     : 16384 + 512;
   if (c->in_cap < need && !conn_reserve(&c->in, &c->in_cap, need)) {
      NET_CONN_FAIL(c, NET_ERR_NOMEM, "out of memory");
      return NET_CONN_ERR;
   }
   if (c->in_len == c->in_cap) {
      NET_CONN_FAIL(c, NET_ERR_TLS, "TLS: record too large");
      return NET_CONN_ERR;
   }
   long r = sock_read(c, c->in + c->in_len, c->in_cap - c->in_len);
   if (r > 0)
      c->in_len += (size_t)r;
   return r;
}

// Keeps the bytes the last SSPI call left unused (SECBUFFER_EXTRA), at the
// end of in.
static void keep_extra(net_conn *c, const SecBuffer *buffers, int n) {
   size_t extra = 0;
   for (int i = 0; i < n; i++) {
      if (buffers[i].BufferType == SECBUFFER_EXTRA)
         extra = buffers[i].cbBuffer;
   }
   if (extra)
      memmove(c->in, c->in + c->in_len - extra, extra);
   c->in_len = extra;
}

// One step of the handshake over what is in in. Returns SEC_E_OK when done,
// SEC_I_CONTINUE_NEEDED or SEC_E_INCOMPLETE_MESSAGE to go on, or an error.
static SECURITY_STATUS handshake_step(net_conn *c, const char *host,
                                      bool first) {
   SecBuffer in_bufs[2] = {{(ULONG)c->in_len, SECBUFFER_TOKEN, c->in},
                           {0, SECBUFFER_EMPTY, NULL}};
   SecBufferDesc in_desc = {SECBUFFER_VERSION, 2, in_bufs};
   SecBuffer out_bufs[1] = {{0, SECBUFFER_TOKEN, NULL}};
   SecBufferDesc out_desc = {SECBUFFER_VERSION, 1, out_bufs};
   DWORD flags = 0;
   SECURITY_STATUS st = InitializeSecurityContextA(
       &c->cred, first ? NULL : &c->ctx, (SEC_CHAR *)host, TLS_FLAGS, 0, 0,
       first ? NULL : &in_desc, 0, first ? &c->ctx : NULL, &out_desc, &flags,
       NULL);
   if (first && (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED))
      c->have_ctx = true;
   if (out_bufs[0].pvBuffer) {
      bool ok = queue_out(c, out_bufs[0].pvBuffer, out_bufs[0].cbBuffer);
      FreeContextBuffer(out_bufs[0].pvBuffer);
      if (!ok)
         return SEC_E_INSUFFICIENT_MEMORY;
   }
   if (st == SEC_E_INCOMPLETE_MESSAGE || first)
      return st;
   if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED)
      keep_extra(c, in_bufs, 2);
   return st;
}

// Writes out and waits until it is all sent.
static bool send_out(net_conn *c, int64_t deadline) {
   while (c->out_pos < c->out_len) {
      if (!flush_out(c))
         return false;
      if (c->out_pos < c->out_len) {
         int r = select_socket(c, false, true, deadline);
         if (r == 0)
            NET_CONN_FAIL(c, NET_ERR_TIMEOUT, "TLS handshake timed out");
         if (r <= 0)
            return false;
      }
   }
   return true;
}

#if defined(_MSC_VER)
#pragma comment(lib, "crypt32")
#endif

// Builds the chain for cert (with roots as the only trusted roots, or the
// system's when NULL) and checks it for host. 0 or the CERT_E_* error.
static DWORD chain_error(PCCERT_CONTEXT cert, HCERTSTORE roots,
                         wchar_t *host) {
   HCERTCHAINENGINE engine = NULL;
   if (roots) {
      CERT_CHAIN_ENGINE_CONFIG cfg = {0};
      cfg.cbSize = sizeof(cfg);
      cfg.hExclusiveRoot = roots; // Windows 8+
      if (!CertCreateCertificateChainEngine(&cfg, &engine))
         return GetLastError();
   }
   LPSTR usage[] = {(LPSTR)szOID_PKIX_KP_SERVER_AUTH};
   CERT_CHAIN_PARA para = {0};
   para.cbSize = sizeof(para);
   para.RequestedUsage.dwType = USAGE_MATCH_TYPE_AND;
   para.RequestedUsage.Usage.cUsageIdentifier = 1;
   para.RequestedUsage.Usage.rgpszUsageIdentifier = usage;
   PCCERT_CHAIN_CONTEXT chain = NULL;
   DWORD err = 0;
   if (!CertGetCertificateChain(engine, cert, NULL, cert->hCertStore, &para, 0,
                                NULL, &chain)) {
      err = GetLastError();
   } else {
      SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl = {0};
      ssl.cbSize = sizeof(ssl);
      ssl.dwAuthType = AUTHTYPE_SERVER;
      ssl.pwszServerName = host;
      CERT_CHAIN_POLICY_PARA policy = {0};
      policy.cbSize = sizeof(policy);
      policy.pvExtraPolicyPara = &ssl;
      CERT_CHAIN_POLICY_STATUS status = {0};
      status.cbSize = sizeof(status);
      if (!CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, chain,
                                            &policy, &status))
         err = GetLastError();
      else
         err = status.dwError;
      CertFreeCertificateChain(chain);
   }
   if (engine)
      CertFreeCertificateChainEngine(engine);
   return err;
}

// Manual validation (net_tls.ca_pem): the server's certificate against the
// system's roots, or else against the certificates in pem.
static bool verify_server(net_conn *c, const char *host, const char *pem) {
   PCCERT_CONTEXT server = NULL;
   SECURITY_STATUS st = QueryContextAttributesA(
       &c->ctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &server);
   if (st != SEC_E_OK || !server) {
      tls_error(c, st);
      return false;
   }
   wchar_t whost[256];
   if (!MultiByteToWideChar(CP_UTF8, 0, host, -1, whost, 256))
      whost[0] = 0;
   DWORD err = chain_error(server, NULL, whost);
   if (err) {
      HCERTSTORE roots =
          CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, NULL);
      int n = 0;
      unsigned char *der;
      size_t len;
      while (roots && net_pem_next(&pem, &der, &len)) {
         if (CertAddEncodedCertificateToStore(roots, X509_ASN_ENCODING, der,
                                              (DWORD)len,
                                              CERT_STORE_ADD_USE_EXISTING,
                                              NULL))
            n++;
         NET_FREE(der);
      }
      if (n)
         err = chain_error(server, roots, whost);
      if (roots)
         CertCloseStore(roots, 0);
   }
   CertFreeCertificateContext(server);
   if (err) {
      win_error(c, NET_ERR_CERT, "TLS: certificate not accepted", err);
      return false;
   }
   return true;
}

static bool tls_start(net_conn *c, const char *host, const net_tls *opts,
                      int64_t deadline) {
   c->tls = true;
   bool skip = opts && opts->insecure_skip_verify;
   bool own_ca = !skip && opts && opts->ca_pem;
   SCHANNEL_CRED cred = {0};
   cred.dwVersion = SCHANNEL_CRED_VERSION;
   // Protocol versions follow the system's policy; validation is automatic,
   // against the Windows certificate store and the host name, unless
   // net_tls asks for something else (then it is ours, or none).
   cred.dwFlags = SCH_USE_STRONG_CRYPTO | SCH_CRED_NO_DEFAULT_CREDS |
                  (skip || own_ca ? SCH_CRED_MANUAL_CRED_VALIDATION
                                  : SCH_CRED_AUTO_CRED_VALIDATION);
   SECURITY_STATUS st = AcquireCredentialsHandleA(
       NULL, (SEC_CHAR *)UNISP_NAME_A, SECPKG_CRED_OUTBOUND, NULL, &cred, NULL,
       NULL, &c->cred, NULL);
   if (st != SEC_E_OK) {
      tls_error(c, st);
      return false;
   }
   c->have_cred = true;

   for (bool first = true;; first = false) {
      st = handshake_step(c, host, first);
      if (!send_out(c, deadline))
         return false;
      if (st == SEC_E_OK)
         break;
      if (st == SEC_I_INCOMPLETE_CREDENTIALS) {
         NET_CONN_FAIL(c, NET_ERR_TLS,
                       "TLS: the server asks for a client certificate");
         return false;
      }
      if (st != SEC_I_CONTINUE_NEEDED && st != SEC_E_INCOMPLETE_MESSAGE) {
         tls_error(c, st);
         return false;
      }
      if (st == SEC_I_CONTINUE_NEEDED && c->in_len)
         continue; // the server's next message is already here
      for (;;) {
         long r = receive_more(c);
         if (r > 0)
            break;
         if (r == NET_CONN_EOF) {
            NET_CONN_FAIL(c, NET_ERR_TLS,
                          "TLS: connection closed during the handshake");
            return false;
         }
         if (r == NET_CONN_ERR)
            return false;
         int w = select_socket(c, true, false, deadline);
         if (w == 0)
            NET_CONN_FAIL(c, NET_ERR_TIMEOUT, "TLS handshake timed out");
         if (w <= 0)
            return false;
      }
   }

   if (own_ca && !verify_server(c, host, opts->ca_pem))
      return false;
   st = QueryContextAttributesA(&c->ctx, SECPKG_ATTR_STREAM_SIZES, &c->sizes);
   if (st != SEC_E_OK) {
      tls_error(c, st);
      return false;
   }
   size_t need =
       c->sizes.cbHeader + c->sizes.cbMaximumMessage + c->sizes.cbTrailer;
   if (!conn_reserve(&c->in, &c->in_cap, need) ||
       !conn_reserve(&c->out, &c->out_cap, need)) {
      NET_CONN_FAIL(c, NET_ERR_NOMEM, "out of memory");
      return false;
   }
   return true;
}

// SEC_I_RENEGOTIATE: the server sent a handshake message after the handshake
// (TLS 1.3 session tickets, key updates). It is in in; feed it back to
// InitializeSecurityContext.
static bool renegotiate(net_conn *c, const SecBuffer *bufs, int n) {
   keep_extra(c, bufs, n);
   SECURITY_STATUS st = handshake_step(c, NULL, false);
   if (st != SEC_E_OK && st != SEC_I_CONTINUE_NEEDED &&
       st != SEC_E_INCOMPLETE_MESSAGE) {
      tls_error(c, st);
      return false;
   }
   return flush_out(c);
}

static long tls_read(net_conn *c, void *buf, size_t n) {
   for (;;) {
      if (c->plain_len) {
         size_t k = c->plain_len < n ? c->plain_len : n;
         memcpy(buf, c->plain, k);
         c->plain += k;
         c->plain_len -= k;
         if (!c->plain_len) {
            // The record is used up: keep what came after it.
            memmove(c->in, c->in + c->record_len, c->in_len - c->record_len);
            c->in_len -= c->record_len;
            c->record_len = 0;
         }
         return (long)k;
      }
      if (c->eof)
         return NET_CONN_EOF;
      if (c->in_len) {
         SecBuffer b[4] = {{(ULONG)c->in_len, SECBUFFER_DATA, c->in},
                           {0, SECBUFFER_EMPTY, NULL},
                           {0, SECBUFFER_EMPTY, NULL},
                           {0, SECBUFFER_EMPTY, NULL}};
         SecBufferDesc desc = {SECBUFFER_VERSION, 4, b};
         SECURITY_STATUS st = DecryptMessage(&c->ctx, &desc, 0, NULL);
         if (st == SEC_E_OK) {
            const SecBuffer *data = NULL;
            size_t extra = 0;
            for (int i = 1; i < 4; i++) {
               if (b[i].BufferType == SECBUFFER_DATA)
                  data = &b[i];
               else if (b[i].BufferType == SECBUFFER_EXTRA)
                  extra = b[i].cbBuffer;
            }
            c->record_len = c->in_len - extra;
            if (data && data->cbBuffer) {
               c->plain = data->pvBuffer;
               c->plain_len = data->cbBuffer;
            } else {
               memmove(c->in, c->in + c->record_len, extra);
               c->in_len = extra;
               c->record_len = 0;
            }
            continue;
         }
         if (st == SEC_I_CONTEXT_EXPIRED) {
            c->eof = true; // close_notify
            return NET_CONN_EOF;
         }
         if (st == SEC_I_RENEGOTIATE) {
            if (!renegotiate(c, b, 4))
               return NET_CONN_ERR;
            continue;
         }
         if (st != SEC_E_INCOMPLETE_MESSAGE) {
            tls_error(c, st);
            return NET_CONN_ERR;
         }
         c->incomplete = true;
      }
      long r = receive_more(c);
      if (r <= 0)
         return r;
      c->incomplete = false;
   }
}

static long tls_write(net_conn *c, const void *buf, size_t n) {
   if (!flush_out(c))
      return NET_CONN_ERR;
   if (c->out_pos < c->out_len)
      return NET_CONN_AGAIN;
   size_t k = n < c->sizes.cbMaximumMessage ? n : c->sizes.cbMaximumMessage;
   char *p = c->out;
   memcpy(p + c->sizes.cbHeader, buf, k);
   SecBuffer b[4] = {
       {c->sizes.cbHeader, SECBUFFER_STREAM_HEADER, p},
       {(ULONG)k, SECBUFFER_DATA, p + c->sizes.cbHeader},
       {c->sizes.cbTrailer, SECBUFFER_STREAM_TRAILER,
        p + c->sizes.cbHeader + k},
       {0, SECBUFFER_EMPTY, NULL},
   };
   SecBufferDesc desc = {SECBUFFER_VERSION, 4, b};
   SECURITY_STATUS st = EncryptMessage(&c->ctx, 0, &desc, 0);
   if (st != SEC_E_OK) {
      tls_error(c, st);
      return NET_CONN_ERR;
   }
   c->out_pos = 0;
   c->out_len = b[0].cbBuffer + b[1].cbBuffer + b[2].cbBuffer;
   if (!flush_out(c))
      return NET_CONN_ERR;
   return (long)k; // taken; the rest of the record goes out from wait
}

static long net_conn_read(net_conn *c, void *buf, size_t n) {
   return c->tls ? tls_read(c, buf, n) : sock_read(c, buf, n);
}

static long net_conn_write(net_conn *c, const void *buf, size_t n) {
   return c->tls ? tls_write(c, buf, n) : sock_write(c, buf, n);
}

/* Connecting */

/* Resolving: getaddrinfo can't be cancelled and ignores deadlines, so it
 * runs on a helper thread, which sends a datagram to the job's loopback
 * socket when done; the network thread selects on it and the wake-up. The
 * last of the two to let go frees the job (with its own WSAStartup, so
 * Winsock outlives an abandoned lookup). */

typedef struct {
   net_mutex lock;
   int refs;
   SOCKET done; // UDP, bound to 127.0.0.1
   struct sockaddr_in done_addr;
   char host[256], port[8];
   struct addrinfo *list;
   int gai;
} dns_job;

static void dns_release(dns_job *j) {
   net_mutex_lock(&j->lock);
   bool last = --j->refs == 0;
   net_mutex_unlock(&j->lock);
   if (!last)
      return;
   if (j->list)
      freeaddrinfo(j->list);
   closesocket(j->done);
   net_mutex_destroy(&j->lock);
   NET_FREE(j);
   WSACleanup();
}

static void dns_run(void *arg) {
   dns_job *j = arg;
   struct addrinfo hints = {0}, *list = NULL;
   hints.ai_family = AF_UNSPEC;
   hints.ai_socktype = SOCK_STREAM;
   int gai = getaddrinfo(j->host, j->port, &hints, &list);
   net_mutex_lock(&j->lock);
   j->list = list;
   j->gai = gai;
   net_mutex_unlock(&j->lock);
   sendto(j->done, "x", 1, 0, (struct sockaddr *)&j->done_addr,
          sizeof(j->done_addr));
   dns_release(j);
}

static bool is_ip_literal(const char *host) {
   unsigned char buf[16];
   return inet_pton(AF_INET, host, buf) == 1 ||
          inet_pton(AF_INET6, host, buf) == 1;
}

static dns_job *dns_start(const char *host, const char *port) {
   WSADATA wsa;
   if (is_ip_literal(host) || WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
      return NULL;
   dns_job *j = NET_CALLOC(1, sizeof(*j));
   if (!j) {
      WSACleanup();
      return NULL;
   }
   net_mutex_init(&j->lock);
   j->refs = 2;
   snprintf(j->host, sizeof(j->host), "%s", host);
   snprintf(j->port, sizeof(j->port), "%s", port);
   j->done = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
   j->done_addr.sin_family = AF_INET;
   j->done_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
   int len = sizeof(j->done_addr);
   if (j->done == INVALID_SOCKET ||
       bind(j->done, (struct sockaddr *)&j->done_addr, len) != 0 ||
       getsockname(j->done, (struct sockaddr *)&j->done_addr, &len) != 0 ||
       !net_thread_start(dns_run, j)) {
      j->refs = 1;
      dns_release(j);
      return NULL;
   }
   return j;
}

// getaddrinfo with the connection's deadline and cancellation. False with
// the error set.
static bool resolve(net_conn *c, const char *host, const char *port,
                    int64_t deadline, struct addrinfo **out) {
   int gai;
   dns_job *j = dns_start(host, port);
   if (!j) {
      // An address (nothing to look up), or no thread: resolve here.
      struct addrinfo hints = {0};
      hints.ai_family = AF_UNSPEC;
      hints.ai_socktype = SOCK_STREAM;
      gai = getaddrinfo(host, port, &hints, out);
   } else {
      for (;;) {
         if (InterlockedCompareExchange(&c->cancelled, 0, 0)) {
            NET_CONN_FAIL(c, NET_ERR_CANCELLED, "cancelled");
            dns_release(j);
            return false;
         }
         struct timeval tv, *ptv = NULL;
         if (deadline >= 0) {
            int64_t left = deadline - net_now_ms();
            if (left <= 0) {
               NET_CONN_FAIL(c, NET_ERR_TIMEOUT, "%s: DNS lookup timed out",
                             host);
               dns_release(j);
               return false;
            }
            if (left > 86400000)
               left = 86400000;
            tv.tv_sec = (long)(left / 1000);
            tv.tv_usec = (long)(left % 1000) * 1000;
            ptv = &tv;
         }
         fd_set rs;
         FD_ZERO(&rs);
         FD_SET(j->done, &rs);
         FD_SET(c->wake, &rs);
         int r = select(0, &rs, NULL, NULL, ptv);
         if (r == SOCKET_ERROR) {
            win_error(c, NET_ERR_DNS, "select", (DWORD)WSAGetLastError());
            dns_release(j);
            return false;
         }
         if (r > 0 && FD_ISSET(c->wake, &rs))
            drain_wake(c); // a wake-up while dialing means nothing yet
         if (r > 0 && FD_ISSET(j->done, &rs))
            break;
      }
      net_mutex_lock(&j->lock);
      gai = j->gai;
      *out = j->list;
      j->list = NULL;
      net_mutex_unlock(&j->lock);
      dns_release(j);
   }
   if (gai != 0) {
      win_error(c, NET_ERR_DNS, host, (DWORD)gai);
      return false;
   }
   return true;
}

static bool dial_tcp(net_conn *c, const char *host, int port,
                     int64_t deadline) {
   char port_str[8];
   snprintf(port_str, sizeof(port_str), "%d", port);
   struct addrinfo *list = NULL;
   if (!resolve(c, host, port_str, deadline, &list))
      return false;

   DWORD last = 0;
   bool timed_out = false;
   for (struct addrinfo *a = list; a; a = a->ai_next) {
      SOCKET s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
      if (s == INVALID_SOCKET) {
         last = (DWORD)WSAGetLastError();
         continue;
      }
      u_long one = 1;
      ioctlsocket(s, FIONBIO, &one);
      BOOL nodelay = TRUE;
      setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay,
                 sizeof(nodelay));
      c->sock = s;
      if (connect(s, a->ai_addr, (int)a->ai_addrlen) == 0) {
         freeaddrinfo(list);
         return true;
      }
      if (WSAGetLastError() == WSAEWOULDBLOCK) {
         int r;
         do // a wake-up while dialing means nothing yet
            r = select_socket(c, false, true, deadline);
         while (r == NET_WAKE);
         int so_error = 0, len = sizeof(so_error);
         if (r > 0 &&
             getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&so_error, &len) ==
                 0 &&
             so_error == 0) {
            freeaddrinfo(list);
            return true;
         }
         if (r < 0) {
            closesocket(s);
            c->sock = INVALID_SOCKET;
            freeaddrinfo(list);
            return false; // cancelled; select_socket set the error
         }
         timed_out = r == 0;
         last = (DWORD)so_error;
      } else {
         last = (DWORD)WSAGetLastError();
      }
      closesocket(s);
      c->sock = INVALID_SOCKET;
      if (timed_out)
         break;
   }
   freeaddrinfo(list);
   if (timed_out) {
      NET_CONN_FAIL(c, NET_ERR_TIMEOUT, "connection timed out");
   } else {
      char doing[300];
      snprintf(doing, sizeof(doing), "connect to %s:%d", host, port);
      win_error(c, NET_ERR_CONNECT, doing, last ? last : WSAECONNREFUSED);
   }
   return false;
}

static bool net_conn_dial(net_conn *c, const char *host, int port, bool tls,
                          const net_tls *opts, int64_t deadline) {
   return dial_tcp(c, host, port, deadline) &&
          (!tls || tls_start(c, host, opts, deadline));
}
#else
/* Unix core: POSIX sockets and poll, and for TLS the system's libssl
 * (OpenSSL 1.1+, OpenSSL 3 or LibreSSL) loaded at runtime, so the build needs
 * no TLS headers or library. A pipe is the wake-up.
 */

#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE // SO_NOSIGPIPE
#endif

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <unistd.h>

/* libssl, resolved at runtime */

typedef struct ssl_st SSL;
typedef struct ssl_ctx_st SSL_CTX;
typedef struct ssl_method_st SSL_METHOD;
typedef struct x509_verify_param_st X509_VERIFY_PARAM;
typedef struct bio_st BIO;
typedef struct x509_st X509;
typedef struct x509_store_st X509_STORE;

enum {
   SSL_ERROR_SSL = 1,
   SSL_ERROR_WANT_READ = 2,
   SSL_ERROR_WANT_WRITE = 3,
   SSL_ERROR_SYSCALL = 5,
   SSL_ERROR_ZERO_RETURN = 6,
   SSL_VERIFY_PEER = 1,
   SSL_CTRL_MODE = 33,
   SSL_CTRL_SET_TLSEXT_HOSTNAME = 55,
   SSL_CTRL_SET_MIN_PROTO_VERSION = 123,
   TLSEXT_NAMETYPE_host_name = 0,
   TLS1_2_VERSION = 0x0303,
   SSL_MODE_ENABLE_PARTIAL_WRITE = 0x1,
   SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER = 0x2,
};

static struct {
   const SSL_METHOD *(*TLS_client_method)(void);
   SSL_CTX *(*SSL_CTX_new)(const SSL_METHOD *);
   void (*SSL_CTX_free)(SSL_CTX *);
   long (*SSL_CTX_ctrl)(SSL_CTX *, int, long, void *);
   int (*SSL_CTX_set_default_verify_paths)(SSL_CTX *);
   int (*SSL_CTX_load_verify_locations)(SSL_CTX *, const char *, const char *);
   void (*SSL_CTX_set_verify)(SSL_CTX *, int, void *);
   SSL *(*SSL_new)(SSL_CTX *);
   void (*SSL_free)(SSL *);
   int (*SSL_set_fd)(SSL *, int);
   long (*SSL_ctrl)(SSL *, int, long, void *);
   int (*SSL_set1_host)(SSL *, const char *);
   int (*SSL_connect)(SSL *);
   int (*SSL_read)(SSL *, void *, int);
   int (*SSL_write)(SSL *, const void *, int);
   int (*SSL_pending)(const SSL *);
   int (*SSL_get_error)(const SSL *, int);
   int (*SSL_shutdown)(SSL *);
   long (*SSL_get_verify_result)(const SSL *);
   // Optional: better errors, TLS 1.2 minimum on LibreSSL, IP literals.
   int (*SSL_CTX_set_min_proto_version)(SSL_CTX *, int);
   X509_VERIFY_PARAM *(*SSL_get0_param)(SSL *);
   int (*X509_VERIFY_PARAM_set1_ip_asc)(X509_VERIFY_PARAM *, const char *);
   const char *(*X509_verify_cert_error_string)(long);
   // For net_tls.ca_pem.
   BIO *(*BIO_new_mem_buf)(const void *, int);
   int (*BIO_free)(BIO *);
   X509 *(*PEM_read_bio_X509)(BIO *, X509 **, void *, void *);
   void (*X509_free)(X509 *);
   X509_STORE *(*SSL_CTX_get_cert_store)(const SSL_CTX *);
   int (*X509_STORE_add_cert)(X509_STORE *, X509 *);
   unsigned long (*ERR_get_error)(void);
   void (*ERR_error_string_n)(unsigned long, char *, size_t);
   void (*ERR_clear_error)(void);
   bool loaded;
   char error[256];
} ssl;

static pthread_once_t ssl_once = PTHREAD_ONCE_INIT;

static void load_libssl(void) {
   static const char *const names[] = {
       "libssl.so.3",   // Linux, OpenSSL 3
       "libssl.so.30",  // FreeBSD 14
       "libssl.so.1.1", // Linux, OpenSSL 1.1
       "libssl.so.111", // FreeBSD 13
       "libssl.so",     // OpenBSD, NetBSD, DragonFly, illumos
       NULL,
   };
   void *lib = NULL;
   const char *env = getenv("NET_LIBSSL");
   if (env && env[0]) {
      lib = dlopen(env, RTLD_NOW | RTLD_LOCAL);
   } else {
      for (int i = 0; !lib && names[i]; i++)
         lib = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
   }
   if (!lib) {
      snprintf(ssl.error, sizeof(ssl.error),
               "no usable libssl found (set NET_LIBSSL to its path)");
      return;
   }

   // POSIX guarantees dlsym's result converts to a function pointer.
#define REQUIRED(name)                                                         \
   do {                                                                        \
      *(void **)&ssl.name = dlsym(lib, #name);                                 \
      if (!ssl.name) {                                                         \
         snprintf(ssl.error, sizeof(ssl.error),                                \
                  "libssl is too old (no %s); need OpenSSL 1.1 or newer",      \
                  #name);                                                      \
         return;                                                               \
      }                                                                        \
   } while (0)
#define OPTIONAL(name) *(void **)&ssl.name = dlsym(lib, #name)

   REQUIRED(TLS_client_method);
   REQUIRED(SSL_CTX_new);
   REQUIRED(SSL_CTX_free);
   REQUIRED(SSL_CTX_ctrl);
   REQUIRED(SSL_CTX_set_default_verify_paths);
   REQUIRED(SSL_CTX_load_verify_locations);
   REQUIRED(SSL_CTX_set_verify);
   REQUIRED(SSL_new);
   REQUIRED(SSL_free);
   REQUIRED(SSL_set_fd);
   REQUIRED(SSL_ctrl);
   REQUIRED(SSL_set1_host);
   REQUIRED(SSL_connect);
   REQUIRED(SSL_read);
   REQUIRED(SSL_write);
   REQUIRED(SSL_pending);
   REQUIRED(SSL_get_error);
   REQUIRED(SSL_shutdown);
   REQUIRED(SSL_get_verify_result);
   OPTIONAL(SSL_CTX_set_min_proto_version);
   OPTIONAL(SSL_get0_param);
   OPTIONAL(X509_VERIFY_PARAM_set1_ip_asc);
   OPTIONAL(X509_verify_cert_error_string);
   OPTIONAL(BIO_new_mem_buf);
   OPTIONAL(BIO_free);
   OPTIONAL(PEM_read_bio_X509);
   OPTIONAL(X509_free);
   OPTIONAL(SSL_CTX_get_cert_store);
   OPTIONAL(X509_STORE_add_cert);
   OPTIONAL(ERR_get_error);
   OPTIONAL(ERR_error_string_n);
   OPTIONAL(ERR_clear_error);
#undef REQUIRED
#undef OPTIONAL
   ssl.loaded = true;
}

/* Connection */

struct net_conn {
   int fd;
   int wake[2];
   atomic_bool cancelled;
   SSL_CTX *ctx;
   SSL *ssl;
   // What TLS needs before a read or write can go on (POLLIN or POLLOUT).
   short read_wants, write_wants;
   int code;
   char error[256];
};

static net_conn *net_conn_new(void) {
   net_conn *c = NET_CALLOC(1, sizeof(*c));
   if (!c)
      return NULL;
   c->fd = -1;
   c->read_wants = POLLIN;
   c->write_wants = POLLOUT;
   if (pipe(c->wake) != 0) {
      NET_FREE(c);
      return NULL;
   }
   for (int i = 0; i < 2; i++) {
      fcntl(c->wake[i], F_SETFD, FD_CLOEXEC);
      fcntl(c->wake[i], F_SETFL, fcntl(c->wake[i], F_GETFL) | O_NONBLOCK);
   }
   return c;
}

static void net_conn_free(net_conn *c) {
   if (!c)
      return;
   if (c->ssl) {
      ssl.SSL_shutdown(c->ssl);
      ssl.SSL_free(c->ssl);
   }
   if (c->ctx)
      ssl.SSL_CTX_free(c->ctx);
   if (c->fd >= 0)
      close(c->fd);
   close(c->wake[0]);
   close(c->wake[1]);
   NET_FREE(c);
}

static const char *net_conn_error(const net_conn *c) {
   return c->error;
}

static int net_conn_code(const net_conn *c) {
   return c->code;
}

static void net_conn_wake(net_conn *c) {
   ssize_t r = write(c->wake[1], "x", 1);
   (void)r; // a full pipe already means "wake up"
}

static void net_conn_cancel(net_conn *c) {
   atomic_store(&c->cancelled, true);
   net_conn_wake(c);
}

static void drain_wake(net_conn *c) {
   char buf[64];
   while (read(c->wake[0], buf, sizeof(buf)) > 0) {
   }
}

// poll on the socket for events (POLLIN / POLLOUT) and on the wake-up pipe.
static int poll_socket(net_conn *c, short events, int64_t deadline) {
   for (;;) {
      if (atomic_load(&c->cancelled)) {
         NET_CONN_FAIL(c, NET_ERR_CANCELLED, "cancelled");
         return NET_CONN_ERR;
      }
      int timeout = -1;
      if (deadline >= 0) {
         int64_t left = deadline - net_now_ms();
         if (left <= 0)
            return 0;
         timeout = left > INT_MAX ? INT_MAX : (int)left;
      }
      struct pollfd p[2] = {{c->fd, events, 0}, {c->wake[0], POLLIN, 0}};
      int r = poll(p, 2, timeout);
      if (r < 0) {
         if (errno == EINTR)
            continue;
         NET_CONN_FAIL(c, NET_ERR_CLOSED, "poll: %s", strerror(errno));
         return NET_CONN_ERR;
      }
      int ready = 0;
      if (r > 0 && p[1].revents) {
         drain_wake(c);
         if (atomic_load(&c->cancelled))
            continue;
         ready |= NET_WAKE;
      }
      if (r > 0 && p[0].revents)
         ready |= NET_READ | NET_WRITE; // the caller retries what it wanted
      if (ready)
         return ready;
   }
}

static int net_conn_wait(net_conn *c, int events, int64_t deadline) {
   // Decrypted bytes waiting in libssl don't show up in poll.
   if ((events & NET_READ) && c->ssl && ssl.SSL_pending(c->ssl) > 0)
      return NET_READ;
   short ev = 0;
   if (events & NET_READ)
      ev |= c->read_wants;
   if (events & NET_WRITE)
      ev |= c->write_wants;
   int r = poll_socket(c, ev, deadline);
   if (r > 0 && (r & (NET_READ | NET_WRITE)))
      r = (r & ~(NET_READ | NET_WRITE)) | (events & (NET_READ | NET_WRITE));
   return r;
}

/* I/O */

static const char *ssl_error_string(char *buf, size_t cap) {
   unsigned long e = ssl.ERR_get_error ? ssl.ERR_get_error() : 0;
   if (e && ssl.ERR_error_string_n) {
      ssl.ERR_error_string_n(e, buf, cap);
      return buf;
   }
   return errno ? strerror(errno) : "TLS error";
}

static long tls_result(net_conn *c, int r, short *want) {
   if (r > 0)
      return r;
   switch (ssl.SSL_get_error(c->ssl, r)) {
   case SSL_ERROR_WANT_READ:
      *want = POLLIN;
      return NET_CONN_AGAIN;
   case SSL_ERROR_WANT_WRITE:
      *want = POLLOUT;
      return NET_CONN_AGAIN;
   case SSL_ERROR_ZERO_RETURN:
      return NET_CONN_EOF;
   case SSL_ERROR_SYSCALL:
      if (r == 0 && errno == 0)
         return NET_CONN_EOF; // closed without close_notify (OpenSSL 1.1)
      // fall through
   default: {
      char buf[200];
      NET_CONN_FAIL(c, NET_ERR_TLS, "TLS: %s",
                    ssl_error_string(buf, sizeof(buf)));
      return NET_CONN_ERR;
   }
   }
}

static void tls_prepare(void) {
   if (ssl.ERR_clear_error)
      ssl.ERR_clear_error();
   errno = 0;
}

// A failed recv or send on the open connection.
static void io_error(net_conn *c) {
   NET_CONN_FAIL(c, errno == ETIMEDOUT ? NET_ERR_TIMEOUT : NET_ERR_CLOSED, "%s",
                 strerror(errno));
}

static long net_conn_read(net_conn *c, void *buf, size_t n) {
   if (c->ssl) {
      tls_prepare();
      int r = ssl.SSL_read(c->ssl, buf, n > INT_MAX ? INT_MAX : (int)n);
      c->read_wants = POLLIN;
      return tls_result(c, r, &c->read_wants);
   }
   for (;;) {
      ssize_t r = recv(c->fd, buf, n, 0);
      if (r > 0)
         return (long)r;
      if (r == 0)
         return NET_CONN_EOF;
      if (errno == EINTR)
         continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
         return NET_CONN_AGAIN;
      io_error(c);
      return NET_CONN_ERR;
   }
}

static long net_conn_write(net_conn *c, const void *buf, size_t n) {
   if (c->ssl) {
      tls_prepare();
      int r = ssl.SSL_write(c->ssl, buf, n > INT_MAX ? INT_MAX : (int)n);
      c->write_wants = POLLOUT;
      long res = tls_result(c, r, &c->write_wants);
      if (res == NET_CONN_EOF) {
         NET_CONN_FAIL(c, NET_ERR_CLOSED, "connection closed by peer");
         return NET_CONN_ERR;
      }
      return res;
   }
   for (;;) {
      ssize_t r = send(c->fd, buf, n, 0);
      if (r >= 0)
         return (long)r;
      if (errno == EINTR)
         continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
         return NET_CONN_AGAIN;
      io_error(c);
      return NET_CONN_ERR;
   }
}

/* Resolving: getaddrinfo can't be cancelled and ignores deadlines, so it
 * runs on a helper thread, and the network thread waits for its pipe or
 * the wake-up. If the request gives up, the helper finishes on its own and
 * the last of the two to let go frees the job. */

typedef struct {
   pthread_mutex_t lock;
   int refs;
   int done[2]; // the helper writes a byte when it has an answer
   char host[256], port[8];
   struct addrinfo *list;
   int gai;
} dns_job;

static void dns_release(dns_job *j) {
   pthread_mutex_lock(&j->lock);
   bool last = --j->refs == 0;
   pthread_mutex_unlock(&j->lock);
   if (!last)
      return;
   if (j->list)
      freeaddrinfo(j->list);
   close(j->done[0]);
   close(j->done[1]);
   pthread_mutex_destroy(&j->lock);
   NET_FREE(j);
}

static const struct addrinfo dns_hints = {.ai_family = AF_UNSPEC,
                                          .ai_socktype = SOCK_STREAM};

static void dns_run(void *arg) {
   dns_job *j = arg;
#ifdef NET_TEST_HOOKS
   // A lookup that hangs, for the tests: *.hang.test takes 2 s.
   size_t n = strlen(j->host);
   if (n > 10 && strcmp(j->host + n - 10, ".hang.test") == 0) {
      struct timespec ts = {2, 0};
      nanosleep(&ts, NULL);
   }
#endif
   struct addrinfo *list = NULL;
   int gai = getaddrinfo(j->host, j->port, &dns_hints, &list);
   pthread_mutex_lock(&j->lock);
   j->list = list;
   j->gai = gai;
   pthread_mutex_unlock(&j->lock);
   ssize_t r = write(j->done[1], "x", 1);
   (void)r;
   dns_release(j);
}

static bool is_ip_literal(const char *host);

// getaddrinfo with the connection's deadline and cancellation. False with
// the error set.
static bool resolve(net_conn *c, const char *host, const char *port,
                    int64_t deadline, struct addrinfo **out) {
   int gai;
   dns_job *j = is_ip_literal(host) ? NULL : NET_CALLOC(1, sizeof(*j));
   if (j && pipe(j->done) != 0) {
      NET_FREE(j);
      j = NULL;
   }
   if (j) {
      pthread_mutex_init(&j->lock, NULL);
      j->refs = 2;
      snprintf(j->host, sizeof(j->host), "%s", host);
      snprintf(j->port, sizeof(j->port), "%s", port);
      fcntl(j->done[0], F_SETFD, FD_CLOEXEC);
      fcntl(j->done[1], F_SETFD, FD_CLOEXEC);
      if (!net_thread_start(dns_run, j)) {
         j->refs = 1;
         dns_release(j);
         j = NULL;
      }
   }
   if (!j) {
      // An address (nothing to look up), or no thread: resolve here.
      gai = getaddrinfo(host, port, &dns_hints, out);
   } else {
      for (;;) {
         if (atomic_load(&c->cancelled)) {
            NET_CONN_FAIL(c, NET_ERR_CANCELLED, "cancelled");
            dns_release(j);
            return false;
         }
         int timeout = -1;
         if (deadline >= 0) {
            int64_t left = deadline - net_now_ms();
            if (left <= 0) {
               NET_CONN_FAIL(c, NET_ERR_TIMEOUT, "%s: DNS lookup timed out",
                             host);
               dns_release(j);
               return false;
            }
            timeout = left > INT_MAX ? INT_MAX : (int)left;
         }
         struct pollfd p[2] = {{j->done[0], POLLIN, 0},
                               {c->wake[0], POLLIN, 0}};
         int r = poll(p, 2, timeout);
         if (r < 0 && errno != EINTR) {
            NET_CONN_FAIL(c, NET_ERR_DNS, "poll: %s", strerror(errno));
            dns_release(j);
            return false;
         }
         if (r > 0 && p[1].revents)
            drain_wake(c); // a wake-up while dialing means nothing yet
         if (r > 0 && p[0].revents)
            break;
      }
      pthread_mutex_lock(&j->lock);
      gai = j->gai;
      *out = j->list;
      j->list = NULL;
      pthread_mutex_unlock(&j->lock);
      dns_release(j);
   }
   if (gai != 0) {
      NET_CONN_FAIL(c, NET_ERR_DNS, "%s: %s", host, gai_strerror(gai));
      return false;
   }
   return true;
}

/* Connecting */

static bool dial_tcp(net_conn *c, const char *host, int port,
                     int64_t deadline) {
   char port_str[8];
   snprintf(port_str, sizeof(port_str), "%d", port);
   struct addrinfo *list = NULL;
   if (!resolve(c, host, port_str, deadline, &list))
      return false;

   int last_errno = 0;
   bool timed_out = false;
   for (struct addrinfo *a = list; a; a = a->ai_next) {
      int fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
      if (fd < 0) {
         last_errno = errno;
         continue;
      }
      fcntl(fd, F_SETFD, FD_CLOEXEC);
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
      int one = 1;
      setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
      setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
      c->fd = fd;
      if (connect(fd, a->ai_addr, a->ai_addrlen) == 0) {
         freeaddrinfo(list);
         return true;
      }
      if (errno == EINPROGRESS) {
         int r;
         do // a wake-up while dialing means nothing yet
            r = poll_socket(c, POLLOUT, deadline);
         while (r == NET_WAKE);
         int so_error = 0;
         socklen_t len = sizeof(so_error);
         if (r > 0 &&
             getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len) == 0 &&
             so_error == 0) {
            freeaddrinfo(list);
            return true;
         }
         if (r < 0) {
            close(fd);
            c->fd = -1;
            freeaddrinfo(list);
            return false; // cancelled; poll_socket set the error
         }
         timed_out = r == 0;
         last_errno = so_error;
      } else {
         last_errno = errno;
      }
      close(fd);
      c->fd = -1;
      if (timed_out)
         break;
   }
   freeaddrinfo(list);
   if (timed_out)
      NET_CONN_FAIL(c, NET_ERR_TIMEOUT, "connection timed out");
   else
      NET_CONN_FAIL(c, NET_ERR_CONNECT, "connect to %s:%d: %s", host, port,
                    strerror(last_errno ? last_errno : ECONNREFUSED));
   return false;
}

static bool is_ip_literal(const char *host) {
   unsigned char buf[16];
   return inet_pton(AF_INET, host, buf) == 1 ||
          inet_pton(AF_INET6, host, buf) == 1;
}

// Adds the certificates in pem to ctx's trusted store. Returns how many.
static int add_ca_pem(SSL_CTX *ctx, const char *pem) {
   if (!ssl.BIO_new_mem_buf || !ssl.BIO_free || !ssl.PEM_read_bio_X509 ||
       !ssl.X509_free || !ssl.SSL_CTX_get_cert_store || !ssl.X509_STORE_add_cert)
      return 0;
   size_t len = strlen(pem);
   BIO *bio = ssl.BIO_new_mem_buf(pem, len > INT_MAX ? INT_MAX : (int)len);
   if (!bio)
      return 0;
   X509_STORE *store = ssl.SSL_CTX_get_cert_store(ctx);
   int n = 0;
   X509 *x;
   while ((x = ssl.PEM_read_bio_X509(bio, NULL, NULL, NULL))) {
      ssl.X509_STORE_add_cert(store, x); // 0 for a duplicate: fine
      ssl.X509_free(x);
      n++;
   }
   ssl.BIO_free(bio);
   if (ssl.ERR_clear_error)
      ssl.ERR_clear_error(); // the end of the PEM text reads as an error
   return n;
}

static bool tls_start(net_conn *c, const char *host, const net_tls *opts,
                      int64_t deadline) {
   bool verify = !(opts && opts->insecure_skip_verify);
   pthread_once(&ssl_once, load_libssl);
   if (!ssl.loaded) {
      NET_CONN_FAIL(c, NET_ERR_TLS, "%s", ssl.error);
      return false;
   }

   c->ctx = ssl.SSL_CTX_new(ssl.TLS_client_method());
   if (!c->ctx) {
      NET_CONN_FAIL(c, NET_ERR_TLS, "TLS: cannot create context");
      return false;
   }
   if (ssl.SSL_CTX_set_min_proto_version)
      ssl.SSL_CTX_set_min_proto_version(c->ctx, TLS1_2_VERSION);
   else
      ssl.SSL_CTX_ctrl(c->ctx, SSL_CTRL_SET_MIN_PROTO_VERSION, TLS1_2_VERSION,
                       NULL);
   ssl.SSL_CTX_ctrl(c->ctx, SSL_CTRL_MODE,
                    SSL_MODE_ENABLE_PARTIAL_WRITE |
                        SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER,
                    NULL);
   ssl.SSL_CTX_set_verify(c->ctx, verify ? SSL_VERIFY_PEER : 0, NULL);
   ssl.SSL_CTX_set_default_verify_paths(c->ctx);
   // For systems whose libssl was built with another default directory.
   static const char *const bundles[] = {
       "/etc/ssl/cert.pem",                      // BSDs, Alpine, macOS
       "/etc/ssl/certs/ca-certificates.crt",     // Debian, Ubuntu, Arch
       "/etc/pki/tls/certs/ca-bundle.crt",       // Fedora, RHEL
       "/etc/ssl/ca-bundle.pem",                 // openSUSE
       "/usr/local/share/certs/ca-root-nss.crt", // FreeBSD ca_root_nss
       NULL,
   };
   for (int i = 0; bundles[i]; i++) {
      if (access(bundles[i], R_OK) == 0)
         ssl.SSL_CTX_load_verify_locations(c->ctx, bundles[i], NULL);
   }
   if (ssl.ERR_clear_error)
      ssl.ERR_clear_error();

   c->ssl = ssl.SSL_new(c->ctx);
   if (!c->ssl || !ssl.SSL_set_fd(c->ssl, c->fd)) {
      NET_CONN_FAIL(c, NET_ERR_TLS, "TLS: cannot create connection");
      return false;
   }
   if (verify && opts && opts->ca_pem && add_ca_pem(c->ctx, opts->ca_pem) == 0) {
      NET_CONN_FAIL(c, NET_ERR_CERT,
                    "TLS: no certificate in ca_pem (or libssl can't read it)");
      return false;
   }

   if (is_ip_literal(host)) {
      // No SNI for addresses; the certificate must name the address.
      if (!verify) {
         // nothing to check
      } else if (!ssl.SSL_get0_param || !ssl.X509_VERIFY_PARAM_set1_ip_asc ||
          !ssl.X509_VERIFY_PARAM_set1_ip_asc(ssl.SSL_get0_param(c->ssl),
                                             host)) {
         NET_CONN_FAIL(c, NET_ERR_TLS,
                       "TLS: cannot verify an IP address with this libssl");
         return false;
      }
   } else {
      ssl.SSL_ctrl(c->ssl, SSL_CTRL_SET_TLSEXT_HOSTNAME,
                   TLSEXT_NAMETYPE_host_name, (void *)host);
      if (verify && !ssl.SSL_set1_host(c->ssl, host)) {
         NET_CONN_FAIL(c, NET_ERR_TLS, "TLS: bad host name");
         return false;
      }
   }

   for (;;) {
      tls_prepare();
      int r = ssl.SSL_connect(c->ssl);
      if (r == 1)
         return true;
      short want = 0;
      long res = tls_result(c, r, &want);
      if (res != NET_CONN_AGAIN) {
         long verify = ssl.SSL_get_verify_result(c->ssl);
         if (verify != 0)
            NET_CONN_FAIL(c, NET_ERR_CERT, "TLS: certificate verify failed: %s",
                     ssl.X509_verify_cert_error_string
                         ? ssl.X509_verify_cert_error_string(verify)
                         : "see X509_V_ERR codes");
         else if (res == NET_CONN_EOF)
            NET_CONN_FAIL(c, NET_ERR_TLS,
                          "TLS: connection closed during the handshake");
         return false;
      }
      int ready;
      do
         ready = poll_socket(c, want, deadline);
      while (ready == NET_WAKE);
      if (ready == 0)
         NET_CONN_FAIL(c, NET_ERR_TIMEOUT, "TLS handshake timed out");
      if (ready <= 0)
         return false;
   }
}

static bool net_conn_dial(net_conn *c, const char *host, int port, bool tls,
                          const net_tls *opts, int64_t deadline) {
   return dial_tcp(c, host, port, deadline) &&
          (!tls || tls_start(c, host, opts, deadline));
}
#endif

/* Shared by every backend */

// Waits for events, ignoring wake-ups. False at the deadline or on error.
static bool wait_for(net_conn *c, int events, int64_t deadline) {
   for (;;) {
      int r = net_conn_wait(c, events, deadline);
      if (r == 0)
         NET_CONN_FAIL(c, NET_ERR_TIMEOUT, "timed out");
      if (r <= 0)
         return false;
      if (r & events)
         return true;
   }
}

static bool net_conn_write_all(net_conn *c, const void *buf, size_t n,
                               int64_t deadline) {
   const char *p = buf;
   while (n) {
      long r = net_conn_write(c, p, n);
      if (r == NET_CONN_ERR)
         return false;
      if (r == NET_CONN_AGAIN) {
         if (!wait_for(c, NET_WRITE, deadline))
            return false;
         continue;
      }
      p += r;
      n -= (size_t)r;
   }
   return true;
}

static long net_conn_read_some(net_conn *c, void *buf, size_t n,
                               int64_t deadline) {
   for (;;) {
      long r = net_conn_read(c, buf, n);
      if (r != NET_CONN_AGAIN)
         return r;
      if (!wait_for(c, NET_READ, deadline))
         return NET_CONN_ERR;
   }
}

#ifdef NET_CONN_DER_CERTS

static int base64_value(char ch) {
   if (ch >= 'A' && ch <= 'Z')
      return ch - 'A';
   if (ch >= 'a' && ch <= 'z')
      return ch - 'a' + 26;
   if (ch >= '0' && ch <= '9')
      return ch - '0' + 52;
   if (ch == '+')
      return 62;
   if (ch == '/')
      return 63;
   return -1;
}

static bool net_pem_next(const char **pem, unsigned char **der, size_t *len) {
   static const char begin[] = "-----BEGIN CERTIFICATE-----";
   static const char end[] = "-----END CERTIFICATE-----";
   const char *b = *pem ? strstr(*pem, begin) : NULL;
   const char *e = b ? strstr(b, end) : NULL;
   if (!e)
      return false;
   b += sizeof(begin) - 1;
   *pem = e + sizeof(end) - 1;
   unsigned char *out = NET_MALLOC((size_t)(e - b) / 4 * 3 + 3);
   if (!out)
      return false;
   size_t n = 0;
   uint32_t acc = 0;
   int bits = 0;
   for (const char *p = b; p < e && *p != '='; p++) {
      int v = base64_value(*p);
      if (v < 0)
         continue; // line breaks
      acc = (acc << 6) | (uint32_t)v;
      bits += 6;
      if (bits >= 8) {
         bits -= 8;
         out[n++] = (unsigned char)(acc >> bits);
      }
   }
   *der = out;
   *len = n;
   return true;
}

#endif

#endif // !__EMSCRIPTEN__

// ==== http_proto =============================================================

/* HTTP/1.1 without any I/O: the request head, the response head and an
 * incremental body decoder (Content-Length, chunked, until close). Used by
 * the native HTTP and WebSocket clients and by the tests' servers. Only the
 * header lookup is in the browser build too (http_header).
 */

static bool name_is(const char *s, size_t len, const char *name) {
   size_t n = strlen(name);
   if (len != n)
      return false;
   for (size_t i = 0; i < n; i++) {
      if (tolower((unsigned char)s[i]) != tolower((unsigned char)name[i]))
         return false;
   }
   return true;
}

// The value of header name (case-insensitive) in a block of header lines,
// trimmed, or NULL. Not NUL-terminated: *len is its length.
static const char *http_header_find(const char *headers, size_t headers_len,
                                    const char *name, size_t *len) {
   const char *end = headers + headers_len;
   for (const char *line = headers; line < end;) {
      const char *eol = memchr(line, '\n', (size_t)(end - line));
      if (!eol)
         eol = end;
      const char *colon = memchr(line, ':', (size_t)(eol - line));
      if (colon && name_is(line, (size_t)(colon - line), name)) {
         const char *v = colon + 1, *v_end = eol;
         while (v < v_end && (*v == ' ' || *v == '\t'))
            v++;
         while (v_end > v && (v_end[-1] == '\r' || v_end[-1] == ' ' ||
                              v_end[-1] == '\t'))
            v_end--;
         *len = (size_t)(v_end - v);
         return v;
      }
      line = eol + 1;
   }
   return NULL;
}

const char *http_header(const http_response *res, const char *name,
                        size_t *len) {
   return http_header_find(res->headers, res->headers_len, name, len);
}

#ifndef __EMSCRIPTEN__

#define HTTP_HEAD_MAX 65536

// Whether a "Name: value" line is called name (case-insensitive).
static bool http_header_is(const char *line, const char *name);

// The request head: request line, Host, the caller's headers ("Name: value",
// NULL-terminated, may be NULL), a User-Agent unless one was given,
// and Content-Length when has_body; no Connection header, so HTTP/1.1
// keep-alive applies. The caller's Host and
// User-Agent replace the library's; its Content-Length, Transfer-Encoding
// and Connection are dropped, since the library frames the body. Returns the
// length, or -1 if it doesn't fit or a header contains a line break.
static int http_build_request(char *out, size_t cap, const char *method,
                              const net_url *u, const char *const *headers,
                              bool has_body, size_t body_len);

typedef enum {
   HTTP_BODY_NONE,
   HTTP_BODY_LENGTH,
   HTTP_BODY_CHUNKED,
   HTTP_BODY_CLOSE, // until the server closes the connection
} http_body_kind;

typedef struct {
   int status;
   int version;           // 10 or 11
   const char *reason;    // the reason phrase, not NUL-terminated
   size_t reason_len;
   const char *headers; // the header lines, each ending in CRLF
   size_t headers_len;
   http_body_kind body;
   uint64_t length; // for HTTP_BODY_LENGTH
} http_head;

// Parses a response head at the start of buf. 1: complete, *consumed is its
// length (the body follows). 0: not complete yet. -1: malformed, with the
// reason in err. head_request: the request was HEAD, so there is no body.
static int http_parse_head(const char *buf, size_t len, bool head_request,
                           http_head *h, size_t *consumed, char *err,
                           size_t err_cap);

typedef struct {
   http_body_kind kind;
   uint64_t left; // of the body, or of the current chunk
   int state;     // chunked only
   char line[32];
   size_t line_len;
   bool done;
} http_body;

static void http_body_init(http_body *b, const http_head *h);
// Decodes the start of in. Returns how much of in it used, or -1 for a
// malformed body; *data / *data_len are body bytes inside in (possibly
// none). Call again with the rest until all of in is used or b->done.
static long http_body_decode(http_body *b, const char *in, size_t len,
                             const char **data, size_t *data_len);

static bool http_header_is(const char *line, const char *name) {
   const char *colon = strchr(line, ':');
   size_t n = colon ? (size_t)(colon - line) : 0;
   while (n && (line[n - 1] == ' ' || line[n - 1] == '\t'))
      n--;
   return colon && name_is(line, n, name);
}

static bool header_given(const char *const *headers, const char *name) {
   for (int i = 0; headers && headers[i]; i++) {
      if (http_header_is(headers[i], name))
         return true;
   }
   return false;
}

// Headers the library writes itself, from the body it sends.
static bool framing_header(const char *line) {
   return http_header_is(line, "content-length") ||
          http_header_is(line, "transfer-encoding") ||
          http_header_is(line, "connection");
}

static int http_build_request(char *out, size_t cap, const char *method,
                              const net_url *u, const char *const *headers,
                              bool has_body, size_t body_len) {
   char host[300];
   if (net_url_host_header(u, host, sizeof(host)) < 0 ||
       strpbrk(method, " \r\n"))
      return -1;

   size_t n = 0;
#define APPEND(...)                                                            \
   do {                                                                        \
      int m_ = snprintf(out + n, cap - n, __VA_ARGS__);                        \
      if (m_ < 0 || (size_t)m_ >= cap - n)                                     \
         return -1;                                                            \
      n += (size_t)m_;                                                         \
   } while (0)

   APPEND("%s %s HTTP/1.1\r\n", method, u->path);
   if (!header_given(headers, "host"))
      APPEND("Host: %s\r\n", host);
   for (int i = 0; headers && headers[i]; i++) {
      if (strpbrk(headers[i], "\r\n"))
         return -1;
      if (!framing_header(headers[i]))
         APPEND("%s\r\n", headers[i]);
   }
   if (!header_given(headers, "user-agent"))
      APPEND("User-Agent: webc/" WEBC_VERSION "\r\n");
   if (has_body)
      APPEND("Content-Length: %zu\r\n", body_len);
   APPEND("\r\n"); // HTTP/1.1: the connection stays open (keep-alive)
#undef APPEND
   return (int)n;
}

// Case-insensitive search for a token in a header value.
static bool http_value_has(const char *v, size_t len, const char *token) {
   size_t t = strlen(token);
   for (size_t i = 0; i + t <= len; i++) {
      size_t j = 0;
      while (j < t && tolower((unsigned char)v[i + j]) == token[j])
         j++;
      if (j == t)
         return true;
   }
   return false;
}

static int http_parse_head(const char *buf, size_t len, bool head_request,
                           http_head *h, size_t *consumed, char *err,
                           size_t err_cap) {
   memset(h, 0, sizeof(*h));
   const char *end = NULL;
   for (size_t i = 0; i + 4 <= len; i++) {
      if (memcmp(buf + i, "\r\n\r\n", 4) == 0) {
         end = buf + i + 2; // keep the last header's CRLF
         break;
      }
   }
   if (!end) {
      if (len >= HTTP_HEAD_MAX) {
         snprintf(err, err_cap, "response headers too large");
         return -1;
      }
      return 0;
   }
   *consumed = (size_t)(end - buf) + 2;

   const char *line_end = memchr(buf, '\r', (size_t)(end - buf));
   if (line_end - buf < 12 || memcmp(buf, "HTTP/1.", 7) != 0 ||
       buf[8] != ' ' || !isdigit((unsigned char)buf[9]) ||
       !isdigit((unsigned char)buf[10]) || !isdigit((unsigned char)buf[11])) {
      snprintf(err, err_cap, "not an HTTP response");
      return -1;
   }
   h->status = (buf[9] - '0') * 100 + (buf[10] - '0') * 10 + (buf[11] - '0');
   h->version = buf[7] == '0' ? 10 : 11;
   if (line_end - buf > 13 && buf[12] == ' ') {
      h->reason = buf + 13;
      h->reason_len = (size_t)(line_end - h->reason);
   } else {
      h->reason = line_end;
   }
   h->headers = line_end + 2;
   h->headers_len = (size_t)(end - h->headers);

   size_t te_len, vlen;
   const char *te = http_header_find(h->headers, h->headers_len,
                                     "transfer-encoding", &te_len);
   const char *cl =
       http_header_find(h->headers, h->headers_len, "content-length", &vlen);
   if (head_request || h->status < 200 || h->status == 204 ||
       h->status == 304) {
      h->body = HTTP_BODY_NONE;
   } else if (te) {
      if (!http_value_has(te, te_len, "chunked")) {
         snprintf(err, err_cap, "unsupported transfer encoding");
         return -1;
      }
      h->body = HTTP_BODY_CHUNKED;
   } else if (cl) {
      uint64_t n = 0;
      if (vlen == 0)
         goto bad_length;
      for (size_t i = 0; i < vlen; i++) {
         if (!isdigit((unsigned char)cl[i]) || n > (UINT64_MAX - 9) / 10)
            goto bad_length;
         n = n * 10 + (uint64_t)(cl[i] - '0');
      }
      h->body = n ? HTTP_BODY_LENGTH : HTTP_BODY_NONE;
      h->length = n;
   } else {
      h->body = HTTP_BODY_CLOSE;
   }
   return 1;

bad_length:
   snprintf(err, err_cap, "bad Content-Length");
   return -1;
}

/* Body */

enum { CHUNK_SIZE, CHUNK_DATA, CHUNK_DATA_END, CHUNK_TRAILER };

static void http_body_init(http_body *b, const http_head *h) {
   memset(b, 0, sizeof(*b));
   b->kind = h->body;
   b->left = h->length;
   b->done = h->body == HTTP_BODY_NONE;
}

static int hex_value(char c) {
   if (c >= '0' && c <= '9')
      return c - '0';
   c = (char)tolower((unsigned char)c);
   return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// The size at the start of a chunk-size line; extensions after it are
// ignored. -1 if there is none or it is absurd.
static int64_t chunk_size(const char *line, size_t len) {
   int64_t n = 0;
   size_t i = 0;
   for (; i < len && hex_value(line[i]) >= 0; i++) {
      if (n > (INT64_MAX >> 4))
         return -1;
      n = n * 16 + hex_value(line[i]);
   }
   return i ? n : -1;
}

static long http_body_decode(http_body *b, const char *in, size_t len,
                             const char **data, size_t *data_len) {
   *data = in;
   *data_len = 0;
   switch (b->kind) {
   case HTTP_BODY_NONE:
      b->done = true;
      return 0;
   case HTTP_BODY_CLOSE:
      *data_len = len;
      return (long)len;
   case HTTP_BODY_LENGTH: {
      size_t k = b->left < len ? (size_t)b->left : len;
      *data_len = k;
      b->left -= k;
      b->done = b->left == 0;
      return (long)k;
   }
   case HTTP_BODY_CHUNKED:
      break;
   }

   size_t i = 0;
   while (i < len && !b->done) {
      char c = in[i];
      switch (b->state) {
      case CHUNK_SIZE:
         i++;
         if (c == '\n') {
            int64_t n = chunk_size(b->line, b->line_len);
            if (n < 0)
               return -1;
            b->line_len = 0;
            b->left = (uint64_t)n;
            b->state = n ? CHUNK_DATA : CHUNK_TRAILER;
         } else if (b->line_len < sizeof(b->line)) {
            b->line[b->line_len++] = c;
         }
         break;
      case CHUNK_DATA: {
         size_t k = b->left < len - i ? (size_t)b->left : len - i;
         *data = in + i;
         *data_len = k;
         b->left -= k;
         if (b->left == 0)
            b->state = CHUNK_DATA_END;
         return (long)(i + k);
      }
      case CHUNK_DATA_END:
         i++;
         if (c == '\n')
            b->state = CHUNK_SIZE;
         else if (c != '\r')
            return -1;
         break;
      case CHUNK_TRAILER:
         // Trailer fields are skipped; an empty line ends the body.
         i++;
         if (c == '\n') {
            b->done = b->line_len == 0;
            b->line_len = 0;
         } else if (c != '\r') {
            b->line_len = 1;
         }
         break;
      }
   }
   return (long)i;
}

#endif // !__EMSCRIPTEN__

// ==== websocket_proto ========================================================

/* The WebSocket protocol (RFC 6455) without any I/O: the HTTP upgrade, frame
 * encoding and an incremental frame reader. Used by the native WebSocket
 * client and by the tests' echo server.
 */

#ifndef __EMSCRIPTEN__

static void websocket_sha1(const void *data, size_t len, uint8_t out[20]);
// out needs 4 * ((len + 2) / 3) + 1 bytes; it is NUL-terminated. Returns the
// length without the NUL.
static size_t websocket_base64_encode(const uint8_t *in, size_t len,
                                      char *out);

// Sec-WebSocket-Key from 16 random bytes.
static void websocket_make_key(const uint8_t random[16], char key[25]);
// The Sec-WebSocket-Accept a server must answer for key.
static void websocket_accept_key(const char *key, char accept[29]);

// The client's upgrade request. headers ("Name: value") and protocols are
// NULL-terminated and may be NULL. Returns the length, or -1 if it doesn't
// fit or a header contains a line break.
static int websocket_build_request(char *out, size_t cap,
                                   const net_url *u, const char *key,
                                   const char *const *headers,
                                   const char *const *protocols);

// The server's answer to the upgrade request; pointers are into buf.
typedef struct {
   size_t consumed; // the HTTP response's length (frames may follow it)
   int status;      // also set when refused, 0 if not an HTTP response
   const char *reason;
   size_t reason_len;
   const char *headers; // the header lines, each ending in CRLF
   size_t headers_len;
   const char *protocol; // Sec-WebSocket-Protocol, NULL if none
   size_t protocol_len;
} websocket_answer;

// Checks the server's answer to the upgrade request. protocols are the ones
// offered (NULL-terminated, may be NULL); the server may pick one of them or
// none. 1: accepted. 0: not complete yet. -1: refused, with the reason in
// err.
static int websocket_parse_response(const char *buf, size_t len,
                                    const char *key,
                                    const char *const *protocols,
                                    websocket_answer *a, char *err,
                                    size_t err_cap);

enum {
   WEBSOCKET_OP_CONT = 0x0,
   WEBSOCKET_OP_TEXT = 0x1,
   WEBSOCKET_OP_BINARY = 0x2,
   WEBSOCKET_OP_CLOSE = 0x8,
   WEBSOCKET_OP_PING = 0x9,
   WEBSOCKET_OP_PONG = 0xA,
};

#define WEBSOCKET_FRAME_HEADER_MAX 14

// Writes one final frame to out, which needs len + WEBSOCKET_FRAME_HEADER_MAX
// bytes. Clients pass a mask; servers pass NULL. Returns the frame's length.
static size_t websocket_frame_encode(uint8_t *out, int opcode,
                                     const void *payload, size_t len,
                                     const uint8_t mask[4]);
// The payload of a close frame: code then reason, truncated to fit 125 bytes.
static size_t websocket_close_payload(uint8_t out[125], int code,
                                      const char *reason);

static bool websocket_utf8_valid(const uint8_t *s, size_t len);

typedef enum {
   WEBSOCKET_EV_NONE, // need more bytes
   WEBSOCKET_EV_TEXT,
   WEBSOCKET_EV_BINARY,
   WEBSOCKET_EV_PING,
   WEBSOCKET_EV_PONG,
   WEBSOCKET_EV_CLOSE, // code (1005 if none) and reason
   WEBSOCKET_EV_ERROR, // the peer broke the protocol: close with code, reason
                       // says why
} websocket_event_type;

typedef struct {
   websocket_event_type type;
   const uint8_t *data;
   size_t len;
   int code;
   const char *reason;
} websocket_event;

typedef struct {
   bool server; // expects masked frames (a server reading a client)
   size_t max_message;
   uint8_t *in;
   size_t in_len, in_pos, in_cap;
   uint8_t *msg; // a fragmented message being put together
   size_t msg_len, msg_cap;
   int msg_op; // its opcode, 0 when none is in progress
   bool msg_done;
   char reason[124];
} websocket_reader;

static void websocket_reader_init(websocket_reader *r, bool server,
                                  size_t max_message);
static void websocket_reader_free(websocket_reader *r);
// False when out of memory.
static bool websocket_reader_feed(websocket_reader *r, const void *data,
                                  size_t len);
// The next event. Its data stays valid until the next call to next or feed.
// After WEBSOCKET_EV_ERROR the reader must not be used again.
static websocket_event websocket_reader_next(websocket_reader *r);

/* SHA-1 and base64, for the handshake keys */

static uint32_t rol32(uint32_t x, int n) {
   return (x << n) | (x >> (32 - n));
}

static void sha1_block(uint32_t h[5], const uint8_t *b) {
   uint32_t w[80];
   for (int i = 0; i < 16; i++) {
      w[i] = (uint32_t)b[i * 4] << 24 | (uint32_t)b[i * 4 + 1] << 16 |
             (uint32_t)b[i * 4 + 2] << 8 | (uint32_t)b[i * 4 + 3];
   }
   for (int i = 16; i < 80; i++)
      w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

   uint32_t a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4];
   for (int i = 0; i < 80; i++) {
      uint32_t f, k;
      if (i < 20) {
         f = (bb & c) | (~bb & d);
         k = 0x5A827999;
      } else if (i < 40) {
         f = bb ^ c ^ d;
         k = 0x6ED9EBA1;
      } else if (i < 60) {
         f = (bb & c) | (bb & d) | (c & d);
         k = 0x8F1BBCDC;
      } else {
         f = bb ^ c ^ d;
         k = 0xCA62C1D6;
      }
      uint32_t t = rol32(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rol32(bb, 30);
      bb = a;
      a = t;
   }
   h[0] += a;
   h[1] += bb;
   h[2] += c;
   h[3] += d;
   h[4] += e;
}

static void websocket_sha1(const void *data, size_t len, uint8_t out[20]) {
   uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
   const uint8_t *p = data;
   size_t left = len;
   for (; left >= 64; left -= 64, p += 64)
      sha1_block(h, p);

   uint8_t tail[128] = {0};
   memcpy(tail, p, left);
   tail[left] = 0x80;
   size_t tail_len = left < 56 ? 64 : 128;
   uint64_t bits = (uint64_t)len * 8;
   for (int i = 0; i < 8; i++)
      tail[tail_len - 1 - i] = (uint8_t)(bits >> (i * 8));
   sha1_block(h, tail);
   if (tail_len == 128)
      sha1_block(h, tail + 64);

   for (int i = 0; i < 5; i++) {
      out[i * 4] = (uint8_t)(h[i] >> 24);
      out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
      out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
      out[i * 4 + 3] = (uint8_t)h[i];
   }
}

static size_t websocket_base64_encode(const uint8_t *in, size_t len,
                                      char *out) {
   static const char alphabet[] =
       "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
   size_t n = 0;
   for (size_t i = 0; i < len; i += 3) {
      uint32_t v = (uint32_t)in[i] << 16;
      if (i + 1 < len)
         v |= (uint32_t)in[i + 1] << 8;
      if (i + 2 < len)
         v |= in[i + 2];
      out[n++] = alphabet[(v >> 18) & 63];
      out[n++] = alphabet[(v >> 12) & 63];
      out[n++] = i + 1 < len ? alphabet[(v >> 6) & 63] : '=';
      out[n++] = i + 2 < len ? alphabet[v & 63] : '=';
   }
   out[n] = '\0';
   return n;
}

static void websocket_make_key(const uint8_t random[16], char key[25]) {
   websocket_base64_encode(random, 16, key);
}

static void websocket_accept_key(const char *key, char accept[29]) {
   static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
   char buf[128];
   int n = snprintf(buf, sizeof(buf), "%s%s", key, guid);
   uint8_t digest[20];
   websocket_sha1(buf, n > 0 ? (size_t)n : 0, digest);
   websocket_base64_encode(digest, sizeof(digest), accept);
}

/* Handshake */

static bool has_line_break(const char *s) {
   return strpbrk(s, "\r\n") != NULL;
}

static int websocket_build_request(char *out, size_t cap, const net_url *u,
                                   const char *key, const char *const *headers,
                                   const char *const *protocols) {
   char host[300];
   if (net_url_host_header(u, host, sizeof(host)) < 0)
      return -1;

   size_t n = 0;
#define APPEND(...)                                                            \
   do {                                                                        \
      int m_ = snprintf(out + n, cap - n, __VA_ARGS__);                        \
      if (m_ < 0 || (size_t)m_ >= cap - n)                                     \
         return -1;                                                            \
      n += (size_t)m_;                                                         \
   } while (0)

   bool own_host = false;
   for (int i = 0; headers && headers[i]; i++)
      own_host = own_host || http_header_is(headers[i], "host");
   APPEND("GET %s HTTP/1.1\r\n", u->path);
   if (!own_host)
      APPEND("Host: %s\r\n", host);
   APPEND("Upgrade: websocket\r\n"
          "Connection: Upgrade\r\n"
          "Sec-WebSocket-Key: %s\r\n"
          "Sec-WebSocket-Version: 13\r\n",
          key);
   if (protocols && protocols[0]) {
      APPEND("Sec-WebSocket-Protocol: ");
      for (int i = 0; protocols[i]; i++) {
         if (has_line_break(protocols[i]))
            return -1;
         APPEND("%s%s", i ? ", " : "", protocols[i]);
      }
      APPEND("\r\n");
   }
   for (int i = 0; headers && headers[i]; i++) {
      if (has_line_break(headers[i]))
         return -1;
      // The handshake's own headers can't be overridden.
      if (http_header_is(headers[i], "upgrade") ||
          http_header_is(headers[i], "connection") ||
          http_header_is(headers[i], "sec-websocket-key") ||
          http_header_is(headers[i], "sec-websocket-version") ||
          http_header_is(headers[i], "sec-websocket-protocol"))
         continue;
      APPEND("%s\r\n", headers[i]);
   }
   APPEND("\r\n");
#undef APPEND
   return (int)n;
}

// Case-insensitive search for a token in a header value.
static bool websocket_value_has(const char *v, size_t len, const char *token) {
   size_t t = strlen(token);
   for (size_t i = 0; i + t <= len; i++) {
      size_t j = 0;
      while (j < t && tolower((unsigned char)v[i + j]) == token[j])
         j++;
      if (j == t)
         return true;
   }
   return false;
}

static int websocket_parse_response(const char *buf, size_t len,
                                    const char *key,
                                    const char *const *protocols,
                                    websocket_answer *a, char *err,
                                    size_t err_cap) {
   memset(a, 0, sizeof(*a));
   const char *end = NULL;
   for (size_t i = 0; i + 4 <= len; i++) {
      if (memcmp(buf + i, "\r\n\r\n", 4) == 0) {
         end = buf + i;
         break;
      }
   }
   if (!end) {
      if (len > 16384) {
         snprintf(err, err_cap, "handshake response too large");
         return -1;
      }
      return 0;
   }
   a->consumed = (size_t)(end - buf) + 4;

   const char *line_end = memchr(buf, '\r', (size_t)(end - buf) + 1);
   int status = 0;
   if (line_end - buf < 12 || memcmp(buf, "HTTP/1.", 7) != 0 ||
       sscanf(buf + 9, "%3d", &status) != 1) {
      snprintf(err, err_cap, "not an HTTP response");
      return -1;
   }
   a->status = status;
   a->reason = buf + 12;
   while (a->reason < line_end && *a->reason == ' ')
      a->reason++;
   a->reason_len = (size_t)(line_end - a->reason);
   a->headers = line_end + 2;
   a->headers_len = (size_t)(end + 2 - a->headers);
   if (a->headers_len < 2)
      a->headers_len = 0; // no header lines
   if (status != 101) {
      snprintf(err, err_cap, "server refused the upgrade: %.*s",
               (int)(line_end - buf > 80 ? 80 : line_end - buf), buf);
      return -1;
   }

   char expected[29];
   websocket_accept_key(key, expected);
   bool upgrade = false, connection = false, accept = false;
   for (const char *line = line_end + 2; line < end;) {
      const char *eol = memchr(line, '\r', (size_t)(end - line) + 1);
      const char *colon = memchr(line, ':', (size_t)(eol - line));
      if (colon) {
         size_t name_len = (size_t)(colon - line);
         const char *v = colon + 1;
         while (v < eol && (*v == ' ' || *v == '\t'))
            v++;
         size_t v_len = (size_t)(eol - v);
         while (v_len && (v[v_len - 1] == ' ' || v[v_len - 1] == '\t'))
            v_len--;
         if (name_len == 7 && websocket_value_has(line, 7, "upgrade"))
            upgrade = websocket_value_has(v, v_len, "websocket");
         else if (name_len == 10 && websocket_value_has(line, 10, "connection"))
            connection = websocket_value_has(v, v_len, "upgrade");
         else if (name_len == 20 &&
                  websocket_value_has(line, 20, "sec-websocket-accept"))
            accept = v_len == 28 && memcmp(v, expected, 28) == 0;
         else if (name_len == 22 &&
                  websocket_value_has(line, 22, "sec-websocket-protocol")) {
            a->protocol = v;
            a->protocol_len = v_len;
         }
      }
      line = eol + 2;
   }
   if (!upgrade || !connection) {
      snprintf(err, err_cap, "server did not upgrade to websocket");
      return -1;
   }
   if (!accept) {
      snprintf(err, err_cap, "bad Sec-WebSocket-Accept");
      return -1;
   }
   if (a->protocol) {
      bool offered = false;
      for (int i = 0; protocols && protocols[i] && !offered; i++)
         offered = strlen(protocols[i]) == a->protocol_len &&
                   memcmp(protocols[i], a->protocol, a->protocol_len) == 0;
      if (!offered) {
         snprintf(err, err_cap, "server chose a subprotocol not offered: %.*s",
                  (int)(a->protocol_len > 64 ? 64 : a->protocol_len),
                  a->protocol);
         return -1;
      }
   }
   return 1;
}

/* Frames */

static size_t websocket_frame_encode(uint8_t *out, int opcode,
                                     const void *payload, size_t len,
                                     const uint8_t mask[4]) {
   size_t n = 0;
   out[n++] = (uint8_t)(0x80 | opcode);
   uint8_t mask_bit = mask ? 0x80 : 0;
   if (len < 126) {
      out[n++] = (uint8_t)(mask_bit | len);
   } else if (len <= 0xFFFF) {
      out[n++] = mask_bit | 126;
      out[n++] = (uint8_t)(len >> 8);
      out[n++] = (uint8_t)len;
   } else {
      out[n++] = mask_bit | 127;
      for (int i = 7; i >= 0; i--)
         out[n++] = (uint8_t)((uint64_t)len >> (i * 8));
   }
   if (mask) {
      memcpy(out + n, mask, 4);
      n += 4;
   }
   const uint8_t *src = payload;
   for (size_t i = 0; i < len; i++)
      out[n + i] = mask ? (uint8_t)(src[i] ^ mask[i & 3]) : src[i];
   return n + len;
}

static size_t websocket_close_payload(uint8_t out[125], int code,
                                      const char *reason) {
   out[0] = (uint8_t)(code >> 8);
   out[1] = (uint8_t)code;
   size_t n = reason ? strlen(reason) : 0;
   if (n > 123) {
      // Cut on a character boundary so the reason stays valid UTF-8.
      n = 123;
      while (n > 0 && ((uint8_t)reason[n] & 0xC0) == 0x80)
         n--;
   }
   if (n)
      memcpy(out + 2, reason, n);
   return 2 + n;
}

static bool websocket_utf8_valid(const uint8_t *s, size_t len) {
   size_t i = 0;
   while (i < len) {
      uint8_t c = s[i];
      size_t need;
      uint32_t cp;
      if (c < 0x80) {
         i++;
         continue;
      } else if ((c & 0xE0) == 0xC0) {
         need = 1;
         cp = c & 0x1F;
      } else if ((c & 0xF0) == 0xE0) {
         need = 2;
         cp = c & 0x0F;
      } else if ((c & 0xF8) == 0xF0) {
         need = 3;
         cp = c & 0x07;
      } else {
         return false;
      }
      if (len - i <= need)
         return false;
      for (size_t k = 1; k <= need; k++) {
         if ((s[i + k] & 0xC0) != 0x80)
            return false;
         cp = cp << 6 | (s[i + k] & 0x3F);
      }
      static const uint32_t min[4] = {0, 0x80, 0x800, 0x10000};
      if (cp < min[need] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
         return false;
      i += need + 1;
   }
   return true;
}

static void websocket_reader_init(websocket_reader *r, bool server,
                                  size_t max_message) {
   memset(r, 0, sizeof(*r));
   r->server = server;
   r->max_message = max_message;
}

static void websocket_reader_free(websocket_reader *r) {
   NET_FREE(r->in);
   NET_FREE(r->msg);
   memset(r, 0, sizeof(*r));
}

static bool grow(uint8_t **buf, size_t *cap, size_t need) {
   if (need <= *cap)
      return true;
   size_t n = *cap ? *cap : 4096;
   while (n < need)
      n *= 2;
   uint8_t *p = NET_REALLOC(*buf, n);
   if (!p)
      return false;
   *buf = p;
   *cap = n;
   return true;
}

static bool websocket_reader_feed(websocket_reader *r, const void *data,
                                  size_t len) {
   if (r->in_pos) {
      memmove(r->in, r->in + r->in_pos, r->in_len - r->in_pos);
      r->in_len -= r->in_pos;
      r->in_pos = 0;
   }
   if (!grow(&r->in, &r->in_cap, r->in_len + len))
      return false;
   memcpy(r->in + r->in_len, data, len);
   r->in_len += len;
   return true;
}

static websocket_event reader_error(int code, const char *reason) {
   return (websocket_event){
       .type = WEBSOCKET_EV_ERROR, .code = code, .reason = reason};
}

static bool close_code_valid(int code) {
   if (code >= 3000 && code <= 4999)
      return true;
   return code >= 1000 && code <= 1014 && code != 1004 && code != 1005 &&
          code != 1006;
}

static websocket_event websocket_reader_next(websocket_reader *r) {
   if (r->msg_done) {
      r->msg_len = 0;
      r->msg_done = false;
   }
   for (;;) {
      const uint8_t *p = r->in + r->in_pos;
      size_t avail = r->in_len - r->in_pos;
      if (avail < 2)
         return (websocket_event){0};

      bool fin = p[0] & 0x80;
      int op = p[0] & 0x0F;
      bool masked = p[1] & 0x80;
      uint64_t len = p[1] & 0x7F;
      size_t hdr = 2;
      if (p[0] & 0x70)
         return reader_error(1002, "reserved bits set");
      if (masked != r->server)
         return reader_error(1002, masked ? "masked frame from server"
                                          : "unmasked frame from client");
      if (op != WEBSOCKET_OP_CONT && op != WEBSOCKET_OP_TEXT &&
          op != WEBSOCKET_OP_BINARY && op != WEBSOCKET_OP_CLOSE &&
          op != WEBSOCKET_OP_PING && op != WEBSOCKET_OP_PONG)
         return reader_error(1002, "unknown opcode");
      bool control = op & 0x8;
      if (control && (!fin || len > 125))
         return reader_error(1002, "bad control frame");
      if (op == WEBSOCKET_OP_CONT && !r->msg_op)
         return reader_error(1002, "continuation without a message");
      if ((op == WEBSOCKET_OP_TEXT || op == WEBSOCKET_OP_BINARY) && r->msg_op)
         return reader_error(1002, "new message inside a fragmented one");

      if (len == 126) {
         if (avail < 4)
            return (websocket_event){0};
         len = (uint64_t)p[2] << 8 | p[3];
         hdr = 4;
      } else if (len == 127) {
         if (avail < 10)
            return (websocket_event){0};
         len = 0;
         for (int i = 0; i < 8; i++)
            len = len << 8 | p[2 + i];
         if (len >> 63)
            return reader_error(1002, "bad frame length");
         hdr = 10;
      }
      if (!control && len + r->msg_len > r->max_message)
         return reader_error(1009, "message too big");
      uint8_t mask[4] = {0};
      if (masked) {
         if (avail < hdr + 4)
            return (websocket_event){0};
         memcpy(mask, p + hdr, 4);
         hdr += 4;
      }
      if (avail < hdr + len)
         return (websocket_event){0};

      uint8_t *payload = r->in + r->in_pos + hdr;
      if (masked) {
         for (size_t i = 0; i < len; i++)
            payload[i] ^= mask[i & 3];
      }
      r->in_pos += hdr + (size_t)len;

      websocket_event ev = {.data = payload, .len = (size_t)len};
      switch (op) {
      case WEBSOCKET_OP_PING:
         ev.type = WEBSOCKET_EV_PING;
         return ev;
      case WEBSOCKET_OP_PONG:
         ev.type = WEBSOCKET_EV_PONG;
         return ev;
      case WEBSOCKET_OP_CLOSE:
         ev.type = WEBSOCKET_EV_CLOSE;
         ev.code = 1005;
         r->reason[0] = '\0';
         if (len == 1)
            return reader_error(1002, "bad close frame");
         if (len >= 2) {
            ev.code = payload[0] << 8 | payload[1];
            if (!close_code_valid(ev.code))
               return reader_error(1002, "bad close code");
            if (!websocket_utf8_valid(payload + 2, (size_t)len - 2))
               return reader_error(1007, "close reason is not UTF-8");
            memcpy(r->reason, payload + 2, (size_t)len - 2);
            r->reason[len - 2] = '\0';
         }
         ev.reason = r->reason;
         return ev;
      }

      if (fin && op != WEBSOCKET_OP_CONT) {
         // Not fragmented: hand out the payload where it lies.
         ev.type =
             op == WEBSOCKET_OP_TEXT ? WEBSOCKET_EV_TEXT : WEBSOCKET_EV_BINARY;
      } else {
         if (op != WEBSOCKET_OP_CONT)
            r->msg_op = op;
         if (!grow(&r->msg, &r->msg_cap, r->msg_len + (size_t)len + 1))
            return reader_error(1011, "out of memory");
         memcpy(r->msg + r->msg_len, payload, (size_t)len);
         r->msg_len += (size_t)len;
         if (!fin)
            continue;
         ev.type = r->msg_op == WEBSOCKET_OP_TEXT ? WEBSOCKET_EV_TEXT
                                                  : WEBSOCKET_EV_BINARY;
         ev.data = r->msg;
         ev.len = r->msg_len;
         r->msg_op = 0;
         r->msg_done = true;
      }
      if (ev.type == WEBSOCKET_EV_TEXT &&
          !websocket_utf8_valid(ev.data, ev.len))
         return reader_error(1007, "text is not UTF-8");
      return ev;
   }
}

#endif // !__EMSCRIPTEN__

// ==== websocket ==============================================================

/* WebSocket client over the core: one thread per connection runs the
 * handshake and then the frame loop from the websocket_proto section.
 *
 * Locks: cb_lock is held while a callback runs (so websocket_free can wait for
 * it); lock guards the outgoing queue, the flags and conn. Order: cb_lock,
 * lock.
 */

// The browser build has its own backend, after the #else.
#ifndef __EMSCRIPTEN__

#define DEFAULT_CONNECT_TIMEOUT_MS 10000
#define DEFAULT_PING_INTERVAL_MS   30000
#define DEFAULT_MAX_MESSAGE        (16u << 20)
#define CLOSE_TIMEOUT_MS           5000

struct websocket {
   void (*on_open)(websocket *w, const char *protocol, const http_response *res,
                   void *user_data);
   void (*on_message)(websocket *w, const char *data, size_t len, bool binary,
                      void *user_data);
   void (*on_close)(websocket *w, int code, const char *reason,
                    const net_error *err, void *user_data);
   void (*on_pong)(websocket *w, const char *data, size_t len,
                   void *user_data);
   void *user_data;
   net_url url;
   char **headers, **protocols;
   int connect_timeout_ms, ping_interval_ms;
   size_t max_send; // 0: no limit
   net_tls tls;     // ca_pem is our copy

   net_mutex cb_lock;
   bool freed; // under cb_lock: no more callbacks

   net_mutex lock;
   net_conn *conn; // NULL once the network thread has closed it
   uint8_t *out;   // encoded frames waiting for the network thread
   size_t out_len, out_cap;
   size_t buffered; // queued bytes not yet written: out and the batch
   bool open, closing, aborted, done;
   int close_code;
   char close_reason[124];
   uint64_t rng;

   // Network thread only.
   websocket_reader reader;
   char protocol[128];  // negotiated
   char *answer;        // the handshake response, until on_open
   http_response res;
   char *url_str;
};

static NET_THREAD_LOCAL websocket *websocket_current;

// Not for cryptography: masks only need to be unpredictable to
// intermediaries. Seeded from net_random.
static uint64_t next_random(uint64_t *s) {
   *s ^= *s >> 12;
   *s ^= *s << 25;
   *s ^= *s >> 27;
   return *s * 2685821657736338717ull;
}

static void random_mask(websocket *w, uint8_t mask[4]) {
   uint64_t r = next_random(&w->rng);
   for (int k = 0; k < 4; k++)
      mask[k] = (uint8_t)(r >> (k * 8 + 32));
}

// Caller holds lock.
static void wake(websocket *w) {
   if (w->conn)
      net_conn_wake(w->conn);
}

/* Callbacks, held under cb_lock */

static void emit_open(websocket *w) {
   net_mutex_lock(&w->cb_lock);
   if (!w->freed && w->on_open)
      w->on_open(w, w->protocol, &w->res, w->user_data);
   net_mutex_unlock(&w->cb_lock);
}

static void emit_message(websocket *w, const uint8_t *data, size_t len,
                         bool binary) {
   net_mutex_lock(&w->cb_lock);
   if (!w->freed && w->on_message)
      w->on_message(w, len ? (const char *)data : "", len, binary,
                    w->user_data);
   net_mutex_unlock(&w->cb_lock);
}

static void emit_pong(websocket *w, const uint8_t *data, size_t len) {
   net_mutex_lock(&w->cb_lock);
   if (!w->freed && w->on_pong)
      w->on_pong(w, len ? (const char *)data : "", len, w->user_data);
   net_mutex_unlock(&w->cb_lock);
}

static void emit_close(websocket *w, int code, const char *reason,
                       const net_error *err) {
   net_mutex_lock(&w->cb_lock);
   if (!w->freed && w->on_close)
      w->on_close(w, code, reason, err, w->user_data);
   net_mutex_unlock(&w->cb_lock);
}

/* Outgoing frames */

// Caller holds lock.
static bool queue_frame(websocket *w, int op, const void *data, size_t len) {
   size_t need = w->out_len + len + WEBSOCKET_FRAME_HEADER_MAX;
   if (need > w->out_cap) {
      size_t cap = w->out_cap ? w->out_cap : 4096;
      while (cap < need)
         cap *= 2;
      uint8_t *p = NET_REALLOC(w->out, cap);
      if (!p)
         return false;
      w->out = p;
      w->out_cap = cap;
   }
   uint8_t mask[4];
   random_mask(w, mask);
   size_t n = websocket_frame_encode(w->out + w->out_len, op, data, len, mask);
   w->out_len += n;
   w->buffered += n;
   return true;
}

static void queue_control(websocket *w, int op, const void *data, size_t len) {
   net_mutex_lock(&w->lock);
   queue_frame(w, op, data, len);
   net_mutex_unlock(&w->lock);
}

/* The handshake */

static void ws_conn_error(websocket *w, const char *doing, net_error *err) {
   net_error_set(err, net_conn_code(w->conn), "%s%s%s", doing,
                 doing[0] ? ": " : "", net_conn_error(w->conn));
}

// Keeps the handshake response for on_open, with the reason phrase
// NUL-terminated in the copy.
static bool keep_answer(websocket *w, const char *resp,
                        const websocket_answer *an) {
   w->answer = NET_MALLOC(an->consumed + 1);
   if (!w->answer)
      return false;
   memcpy(w->answer, resp, an->consumed);
   w->answer[an->consumed] = '\0';
   size_t reason = (size_t)(an->reason - resp);
   w->answer[reason + an->reason_len] = '\0';
   snprintf(w->protocol, sizeof(w->protocol), "%.*s", (int)an->protocol_len,
            an->protocol ? an->protocol : "");
   w->url_str = net_url_string(&w->url);
   if (!w->url_str)
      return false;
   w->res = (http_response){
       .url = w->url_str,
       .status = an->status,
       .version = resp[7] == '0' ? 10 : 11,
       .reason = w->answer + reason,
       .headers = w->answer + (an->headers - resp),
       .headers_len = an->headers_len,
   };
   return true;
}

static bool handshake(websocket *w, int64_t deadline, net_error *err) {
   uint8_t nonce[16];
   char key[25];
   net_random(nonce, sizeof(nonce));
   websocket_make_key(nonce, key);

   // Room for everything websocket_build_request writes.
   size_t cap = strlen(w->url.path) + 1024;
   for (size_t i = 0; w->headers && w->headers[i]; i++)
      cap += strlen(w->headers[i]) + 2;
   for (size_t i = 0; w->protocols && w->protocols[i]; i++)
      cap += strlen(w->protocols[i]) + 2;
   char *req = NET_MALLOC(cap);
   if (!req) {
      net_error_set(err, NET_ERR_NOMEM, "out of memory");
      return false;
   }
   int n = websocket_build_request(req, cap, &w->url, key,
                                   (const char *const *)w->headers,
                                   (const char *const *)w->protocols);
   if (n < 0) {
      NET_FREE(req);
      net_error_set(err, NET_ERR_PROTOCOL, "invalid request header");
      return false;
   }
   bool sent = net_conn_write_all(w->conn, req, (size_t)n, deadline);
   NET_FREE(req);
   if (!sent) {
      ws_conn_error(w, "handshake", err);
      return false;
   }

   char resp[16400];
   size_t len = 0;
   for (;;) {
      long r =
          net_conn_read_some(w->conn, resp + len, sizeof(resp) - len, deadline);
      if (r == NET_CONN_EOF) {
         net_error_set(err, NET_ERR_CLOSED,
                       "connection closed during the handshake");
         return false;
      }
      if (r < 0) {
         ws_conn_error(w, "handshake", err);
         return false;
      }
      len += (size_t)r;
      websocket_answer an;
      int ok = websocket_parse_response(resp, len, key,
                                        (const char *const *)w->protocols, &an,
                                        err->message, sizeof(err->message));
      if (ok < 0) {
         err->code = len > 16384 ? NET_ERR_TOO_LARGE : NET_ERR_PROTOCOL;
         err->status = an.status == 101 ? 0 : an.status;
         return false;
      }
      size_t used = an.consumed;
      if (ok > 0) {
         if (!keep_answer(w, resp, &an)) {
            net_error_set(err, NET_ERR_NOMEM, "out of memory");
            return false;
         }
         // Frames the server sent right after its answer.
         if (len > used &&
             !websocket_reader_feed(&w->reader, resp + used, len - used)) {
            net_error_set(err, NET_ERR_NOMEM, "out of memory");
            return false;
         }
         return true;
      }
   }
}

/* The open connection */

typedef struct {
   uint8_t *buf;
   size_t len, pos, cap;
} out_buf;

// Takes the frames queued by other threads. Returns whether the user has
// asked to close (the close frame is then in the batch).
static bool take_queue(websocket *w, out_buf *o, bool *aborted) {
   net_mutex_lock(&w->lock);
   if (o->pos == o->len) {
      uint8_t *buf = o->buf;
      size_t cap = o->cap;
      o->buf = w->out;
      o->cap = w->out_cap;
      o->len = w->out_len;
      o->pos = 0;
      w->out = buf;
      w->out_cap = cap;
      w->out_len = 0;
   }
   bool closing = w->closing && w->out_len == 0;
   *aborted = w->aborted;
   net_mutex_unlock(&w->lock);
   return closing;
}

static void run_open(websocket *w, int *code, char *reason, net_error *err) {
   out_buf o = {0};
   int64_t now = net_now_ms();
   int64_t ping_every = w->ping_interval_ms;
   int64_t next_ping = now + ping_every, last_recv = now;
   int64_t close_deadline = 0;
   bool sent_close = false, got_close = false;

   for (;;) {
      bool aborted;
      bool user_closing = take_queue(w, &o, &aborted);
      if (aborted)
         break;
      if (user_closing && !sent_close) {
         sent_close = true;
         close_deadline = net_now_ms() + CLOSE_TIMEOUT_MS;
         net_mutex_lock(&w->lock);
         *code = w->close_code;
         snprintf(reason, 124, "%s", w->close_reason);
         net_mutex_unlock(&w->lock);
      }

      while (o.pos < o.len) {
         long n = net_conn_write(w->conn, o.buf + o.pos, o.len - o.pos);
         if (n == NET_CONN_ERR) {
            ws_conn_error(w, "", err);
            goto out;
         }
         if (n == NET_CONN_AGAIN)
            break;
         o.pos += (size_t)n;
         net_mutex_lock(&w->lock);
         w->buffered -= (size_t)n;
         net_mutex_unlock(&w->lock);
      }
      if (got_close && o.pos == o.len) {
         *err = (net_error){0};
         break; // close handshake complete
      }
      if (o.pos == o.len) {
         // Frames queued while this batch was going out: their wake-up may
         // already have been used, so don't wait for another.
         net_mutex_lock(&w->lock);
         bool more = w->out_len > 0;
         net_mutex_unlock(&w->lock);
         if (more)
            continue;
      }

      int64_t deadline = ping_every > 0 ? next_ping : -1;
      if (sent_close && (deadline < 0 || close_deadline < deadline))
         deadline = close_deadline;
      int events = NET_READ | (o.pos < o.len ? NET_WRITE : 0);
      if (net_conn_wait(w->conn, events, deadline) == NET_CONN_ERR) {
         ws_conn_error(w, "", err);
         break;
      }

      // Read whatever is there.
      for (;;) {
         uint8_t buf[16384];
         long n = net_conn_read(w->conn, buf, sizeof(buf));
         if (n == NET_CONN_AGAIN)
            break;
         if (n < 0) {
            if (sent_close)
               *err = (net_error){0}; // the server closed after our close
            else if (n == NET_CONN_EOF)
               net_error_set(err, NET_ERR_CLOSED, "connection closed by server");
            else
               ws_conn_error(w, "", err);
            goto out;
         }
         last_recv = net_now_ms();
         if (!websocket_reader_feed(&w->reader, buf, (size_t)n)) {
            net_error_set(err, NET_ERR_NOMEM, "out of memory");
            goto out;
         }
         for (;;) {
            websocket_event ev = websocket_reader_next(&w->reader);
            if (ev.type == WEBSOCKET_EV_NONE)
               break;
            switch (ev.type) {
            case WEBSOCKET_EV_TEXT:
            case WEBSOCKET_EV_BINARY:
               if (!sent_close)
                  emit_message(w, ev.data, ev.len,
                               ev.type == WEBSOCKET_EV_BINARY);
               break;
            case WEBSOCKET_EV_PING:
               queue_control(w, WEBSOCKET_OP_PONG, ev.data, ev.len);
               break;
            case WEBSOCKET_EV_PONG:
               if (!sent_close)
                  emit_pong(w, ev.data, ev.len);
               break;
            case WEBSOCKET_EV_CLOSE:
               got_close = true;
               *code = ev.code;
               snprintf(reason, 124, "%s", ev.reason);
               if (!sent_close) {
                  uint8_t payload[125];
                  size_t len =
                      ev.code == 1005
                          ? 0
                          : websocket_close_payload(payload, ev.code, NULL);
                  queue_control(w, WEBSOCKET_OP_CLOSE, payload, len);
                  sent_close = true;
                  net_mutex_lock(&w->lock);
                  w->closing = true;
                  net_mutex_unlock(&w->lock);
               }
               break;
            case WEBSOCKET_EV_ERROR: {
               uint8_t payload[125];
               size_t len =
                   websocket_close_payload(payload, ev.code, ev.reason);
               queue_control(w, WEBSOCKET_OP_CLOSE, payload, len);
               *code = ev.code;
               net_error_set(err,
                             ev.code == WEBSOCKET_CLOSE_TOO_BIG
                                 ? NET_ERR_TOO_LARGE
                                 : NET_ERR_PROTOCOL,
                             "protocol error: %s", ev.reason);
               // Best effort: flush the close frame, then drop the line.
               take_queue(w, &o, &aborted);
               while (o.pos < o.len) {
                  long m =
                      net_conn_write(w->conn, o.buf + o.pos, o.len - o.pos);
                  if (m <= 0)
                     break;
                  o.pos += (size_t)m;
               }
               goto out;
            }
            case WEBSOCKET_EV_NONE:
               break;
            }
            if (got_close)
               break;
         }
         if (got_close)
            break;
      }

      now = net_now_ms();
      if (sent_close && now >= close_deadline && !got_close)
         break; // the server never answered our close
      if (ping_every > 0 && now >= next_ping && !sent_close) {
         if (now - last_recv > 2 * ping_every) {
            net_error_set(err, NET_ERR_TIMEOUT,
                          "connection timed out (no pong)");
            *code = WEBSOCKET_CLOSE_ABNORMAL;
            break;
         }
         queue_control(w, WEBSOCKET_OP_PING, NULL, 0);
         next_ping = now + ping_every;
      }
   }
out:
   NET_FREE(o.buf);
}

/* Lifetime */

static void websocket_destroy(websocket *w) {
   net_url_free(&w->url);
   NET_FREE(w->url_str);
   NET_FREE((char *)w->tls.ca_pem);
   net_strv_free(w->headers);
   net_strv_free(w->protocols);
   NET_FREE(w->out);
   NET_FREE(w->answer);
   websocket_reader_free(&w->reader);
   net_conn_free(w->conn);
   net_mutex_destroy(&w->lock);
   net_mutex_destroy(&w->cb_lock);
   NET_FREE(w);
}

static void websocket_run(void *arg) {
   websocket *w = arg;
   websocket_current = w;
   net_error err = {0};
   char reason[124] = "";
   int code = WEBSOCKET_CLOSE_ABNORMAL;
   int64_t deadline = net_now_ms() + w->connect_timeout_ms;
   if (!net_conn_dial(w->conn, w->url.host, w->url.port, w->url.secure, &w->tls,
                      deadline)) {
      ws_conn_error(w, "", &err);
   } else if (handshake(w, deadline, &err)) {
      net_mutex_lock(&w->lock);
      bool go = !w->closing && !w->aborted;
      w->open = go;
      net_mutex_unlock(&w->lock);
      if (go) {
         emit_open(w);
         NET_FREE(w->answer);
         w->answer = NULL;
         run_open(w, &code, reason, &err);
      }
   }

   net_mutex_lock(&w->lock);
   w->open = false;
   w->closing = true;
   net_conn *conn = w->conn;
   w->conn = NULL;
   bool cancelled = err.code == NET_ERR_CANCELLED;
   if (code == WEBSOCKET_CLOSE_ABNORMAL && w->close_code &&
       (!err.code || cancelled)) {
      code = w->close_code; // closed before it opened, or close timed out
      snprintf(reason, sizeof(reason), "%s", w->close_reason);
   }
   net_mutex_unlock(&w->lock);
   net_conn_free(conn);

   emit_close(w, code, reason, err.code && !cancelled ? &err : NULL);

   net_mutex_lock(&w->lock);
   w->done = true;
   bool free_now = w->aborted;
   net_mutex_unlock(&w->lock);
   if (free_now)
      websocket_destroy(w);
}

websocket *websocket_start(const websocket_desc *desc,
                           const websocket_request *req) {
   if (!req)
      return NULL;
   websocket_desc o = desc ? *desc : (websocket_desc){0};
   websocket_request r = *req;
   websocket *w = NET_CALLOC(1, sizeof(*w));
   if (!w)
      return NULL;
   if (!r.url || net_url_parse(r.url, &w->url) != 0) {
      NET_FREE(w);
      return NULL;
   }
   if (w->url.scheme != NET_WS) {
      net_url_free(&w->url);
      NET_FREE(w);
      return NULL;
   }
   w->on_open = o.on_open;
   w->on_message = o.on_message;
   w->on_pong = o.on_pong;
   w->on_close = o.on_close;
   w->user_data = o.user_data;
   w->max_send = o.max_send_buffer;
   w->connect_timeout_ms = o.connect_timeout_ms > 0
                               ? o.connect_timeout_ms
                               : DEFAULT_CONNECT_TIMEOUT_MS;
   w->ping_interval_ms = o.ping_interval_ms == 0  ? DEFAULT_PING_INTERVAL_MS
                         : o.ping_interval_ms < 0 ? 0
                                                  : o.ping_interval_ms;
   websocket_reader_init(&w->reader, false,
                         o.max_message_size ? o.max_message_size
                                            : DEFAULT_MAX_MESSAGE);
   net_random(&w->rng, sizeof(w->rng));
   w->rng |= 1; // xorshift must not start at zero
   net_mutex_init(&w->lock);
   net_mutex_init(&w->cb_lock);

   bool ok = true;
   w->tls.insecure_skip_verify = o.tls.insecure_skip_verify;
   if (o.tls.ca_pem) {
      size_t n = strlen(o.tls.ca_pem) + 1;
      char *ca = NET_MALLOC(n);
      if (ca)
         memcpy(ca, o.tls.ca_pem, n);
      w->tls.ca_pem = ca;
      ok = ca != NULL;
   }
   w->headers = net_strv_copy(r.headers, &ok);
   w->protocols = net_strv_copy(r.protocols, &ok);
   w->conn = ok ? net_conn_new() : NULL;
   if (!w->conn || !net_thread_start(websocket_run, w)) {
      websocket_destroy(w);
      return NULL;
   }
   return w;
}

static bool send_message(websocket *w, int op, const void *data, size_t len) {
   net_mutex_lock(&w->lock);
   bool room = !w->max_send || (len <= w->max_send &&
                                w->buffered <= w->max_send - len);
   bool ok = w->open && !w->closing && room && queue_frame(w, op, data, len);
   if (ok)
      wake(w);
   net_mutex_unlock(&w->lock);
   return ok;
}

bool websocket_ping(websocket *w, const void *data, size_t len) {
   if (len > 125)
      return false; // a control frame's limit
   net_mutex_lock(&w->lock);
   bool ok = w->open && !w->closing &&
             queue_frame(w, WEBSOCKET_OP_PING, data, len);
   if (ok)
      wake(w);
   net_mutex_unlock(&w->lock);
   return ok;
}

size_t websocket_buffered_amount(websocket *w) {
   net_mutex_lock(&w->lock);
   size_t n = w->buffered;
   net_mutex_unlock(&w->lock);
   return n;
}

bool websocket_send_text(websocket *w, const char *data, size_t len) {
   return send_message(w, WEBSOCKET_OP_TEXT, data, len);
}

bool websocket_send_binary(websocket *w, const void *data, size_t len) {
   return send_message(w, WEBSOCKET_OP_BINARY, data, len);
}

void websocket_close(websocket *w, int code, const char *reason) {
   net_mutex_lock(&w->lock);
   if (!w->closing) {
      w->closing = true;
      w->close_code = code;
      snprintf(w->close_reason, sizeof(w->close_reason), "%s",
               reason ? reason : "");
      if (w->open) {
         uint8_t payload[125];
         size_t n = websocket_close_payload(payload, code, reason);
         queue_frame(w, WEBSOCKET_OP_CLOSE, payload, n);
         wake(w);
      } else if (w->conn) {
         net_conn_cancel(w->conn); // still connecting: give up
      }
   }
   net_mutex_unlock(&w->lock);
}

void websocket_free(websocket *w) {
   if (!w)
      return;
   bool self = websocket_current == w;
   if (!self)
      net_mutex_lock(&w->cb_lock);
   w->freed = true;
   if (!self)
      net_mutex_unlock(&w->cb_lock);

   net_mutex_lock(&w->lock);
   w->aborted = true;
   bool free_now = w->done;
   if (!free_now && w->conn)
      net_conn_cancel(w->conn);
   net_mutex_unlock(&w->lock);
   if (free_now)
      websocket_destroy(w);
}

#else // __EMSCRIPTEN__

/* WebSocket client for the browser (Emscripten): the websocket_* API on the
 * browser's own WebSocket, through emscripten/websocket.h.
 *
 * Callbacks run on the browser's main thread, between frames, instead of on
 * a network thread; code that hands them off (README, "Threads and render
 * loops") works on both. The browser owns the handshake, pings and limits,
 * so websocket_request.headers, connect_timeout_ms, ping_interval_ms and
 * max_message_size are ignored here.
 */

#include <emscripten/websocket.h>

struct websocket {
   EMSCRIPTEN_WEBSOCKET_T ws;
   void (*on_open)(websocket *w, const char *protocol, const http_response *res,
                   void *user_data);
   void (*on_message)(websocket *w, const char *data, size_t len, bool binary,
                      void *user_data);
   void (*on_close)(websocket *w, int code, const char *reason,
                    const net_error *err, void *user_data);
   void *user_data;
   size_t max_send;
   char *url;
   bool open, closing, closed, failed;
   int close_code; // what websocket_close asked for
   char close_reason[124];
};

// Main thread only, like every callback here.
static void report_close(websocket *w, int code, const char *reason,
                         const net_error *err) {
   w->open = false;
   w->closing = true;
   if (w->closed)
      return;
   w->closed = true;
   if (w->on_close)
      w->on_close(w, code, reason, err, w->user_data);
}

static bool on_open(int type, const EmscriptenWebSocketOpenEvent *e,
                    void *ud) {
   (void)type;
   (void)e;
   websocket *w = ud;
   if (w->closing)
      return true; // websocket_close came first; onclose follows
   w->open = true;
   char protocol[128] = "";
   int len = 0;
   if (emscripten_websocket_get_protocol_length(w->ws, &len) ==
           EMSCRIPTEN_RESULT_SUCCESS &&
       len > 0 && len <= (int)sizeof(protocol))
      emscripten_websocket_get_protocol(w->ws, protocol, (int)sizeof(protocol));
   // The browser shows no handshake headers.
   http_response res = {
       .url = w->url,
       .status = 101,
       .version = 11,
       .reason = "Switching Protocols",
       .headers = "",
   };
   if (w->on_open)
      w->on_open(w, protocol, &res, w->user_data);
   return true;
}

static bool on_message(int type, const EmscriptenWebSocketMessageEvent *e,
                       void *ud) {
   (void)type;
   websocket *w = ud;
   if (!w->open || !w->on_message)
      return true;
   size_t len = e->numBytes;
   if (e->isText && len > 0)
      len--; // text arrives NUL-terminated, and numBytes counts the NUL
   w->on_message(w, len ? (const char *)e->data : "", len, !e->isText,
                 w->user_data);
   return true;
}

// onerror says nothing (the browser hides the cause) and onclose follows.
static bool on_error(int type, const EmscriptenWebSocketErrorEvent *e,
                     void *ud) {
   (void)type;
   (void)e;
   ((websocket *)ud)->failed = true;
   return true;
}

static bool on_close(int type, const EmscriptenWebSocketCloseEvent *e,
                     void *ud) {
   (void)type;
   websocket *w = ud;
   bool was_open = w->open;
   int code = e->code ? e->code : WEBSOCKET_CLOSE_ABNORMAL;
   if (!was_open && w->closing) {
      // Closed before it opened, as native: the code we asked for, no error.
      report_close(w, w->close_code, w->close_reason, NULL);
      return true;
   }
   if (e->wasClean && !w->failed) {
      report_close(w, code, e->reason, NULL);
      return true;
   }
   net_error err;
   if (!was_open)
      net_error_set(&err, NET_ERR_CONNECT, "couldn't reach the server");
   else
      net_error_set(&err, NET_ERR_CLOSED, "connection lost (%d)", code);
   report_close(w, code, e->reason, &err);
   return true;
}

// "a", "b" -> "a,b" in out; false if it doesn't fit.
static bool join_protocols(const char *const *list, char *out, size_t cap) {
   size_t n = 0;
   out[0] = '\0';
   for (int i = 0; list && list[i]; i++) {
      int m = snprintf(out + n, cap - n, "%s%s", i ? "," : "", list[i]);
      if (m < 0 || (size_t)m >= cap - n)
         return false;
      n += (size_t)m;
   }
   return true;
}

websocket *websocket_start(const websocket_desc *desc,
                           const websocket_request *req) {
   if (!req || !req->url || !emscripten_websocket_is_supported())
      return NULL;
   net_url u;
   if (net_url_parse(req->url, &u) != 0)
      return NULL;
   bool ws = u.scheme == NET_WS;
   char *url = ws ? net_url_string(&u) : NULL;
   net_url_free(&u);
   websocket_desc o = desc ? *desc : (websocket_desc){0};
   websocket *w = NET_CALLOC(1, sizeof(*w));
   char *protocols = NET_MALLOC(4096);
   if (!url || !w || !protocols ||
       !join_protocols(req->protocols, protocols, 4096)) {
      NET_FREE(url);
      NET_FREE(w);
      NET_FREE(protocols);
      return NULL;
   }
   w->url = url;
   w->on_open = o.on_open;
   w->on_message = o.on_message;
   w->on_close = o.on_close;
   w->user_data = o.user_data;
   w->max_send = o.max_send_buffer;

   EmscriptenWebSocketCreateAttributes attrs;
   emscripten_websocket_init_create_attributes(&attrs);
   attrs.url = w->url;
   attrs.protocols = protocols[0] ? protocols : NULL;
   attrs.createOnMainThread = true;
   w->ws = emscripten_websocket_new(&attrs);
   NET_FREE(protocols);
   if (w->ws <= 0) {
      NET_FREE(w->url);
      NET_FREE(w);
      return NULL;
   }
   emscripten_websocket_set_onopen_callback(w->ws, w, on_open);
   emscripten_websocket_set_onmessage_callback(w->ws, w, on_message);
   emscripten_websocket_set_onerror_callback(w->ws, w, on_error);
   emscripten_websocket_set_onclose_callback(w->ws, w, on_close);
   return w;
}

bool websocket_ping(websocket *w, const void *data, size_t len) {
   (void)w, (void)data, (void)len;
   return false; // the browser's WebSocket has no ping
}

size_t websocket_buffered_amount(websocket *w) {
   size_t n = 0;
   emscripten_websocket_get_buffered_amount(w->ws, &n);
   return n;
}

static bool can_send(websocket *w, size_t len) {
   if (!w->open || w->closing)
      return false;
   if (!w->max_send)
      return true;
   size_t queued = websocket_buffered_amount(w);
   return len <= w->max_send && queued <= w->max_send - len;
}

bool websocket_send_text(websocket *w, const char *data, size_t len) {
   if (!can_send(w, len))
      return false;
   // send_utf8_text wants a C string; messages are not NUL-terminated.
   char *text = NET_MALLOC(len + 1);
   if (!text)
      return false;
   memcpy(text, data, len);
   text[len] = '\0';
   EMSCRIPTEN_RESULT r = emscripten_websocket_send_utf8_text(w->ws, text);
   NET_FREE(text);
   return r == EMSCRIPTEN_RESULT_SUCCESS;
}

bool websocket_send_binary(websocket *w, const void *data, size_t len) {
   if (!can_send(w, len) || len > UINT32_MAX)
      return false;
   return emscripten_websocket_send_binary(w->ws, (void *)data,
                                           (uint32_t)len) ==
          EMSCRIPTEN_RESULT_SUCCESS;
}

void websocket_close(websocket *w, int code, const char *reason) {
   if (w->closing)
      return;
   w->closing = true;
   w->close_code = code;
   snprintf(w->close_reason, sizeof(w->close_reason), "%s",
            reason ? reason : "");
   // Browsers only let scripts send 1000 and 3000-4999.
   unsigned short c =
       code == 1000 || (code >= 3000 && code <= 4999) ? (unsigned short)code
                                                      : 1000;
   emscripten_websocket_close(w->ws, c, w->close_reason);
}

void websocket_free(websocket *w) {
   if (!w)
      return;
   // delete drops the handlers, so no callback runs after this.
   if (!w->closed)
      emscripten_websocket_close(w->ws, 1000, "");
   emscripten_websocket_delete(w->ws);
   NET_FREE(w->url);
   NET_FREE(w);
}

#endif // __EMSCRIPTEN__

// ==== http ===================================================================

/* HTTP client over the core: one thread per request sends it,
 * reads the head and streams the body to the callbacks.
 *
 * Requests share a small pool: at most NET_MAX_PER_HOST run at once per
 * (host, port, tls), like a browser, and a connection whose response ended
 * cleanly is kept for the next request there (keep-alive) for up to
 * POOL_IDLE_MS.
 *
 * Locks: cb_lock is held while a callback runs (so http_free can wait for
 * it); lock guards conn and the flags; pool.lock guards the pool. Order:
 * cb_lock, pool.lock, lock.
 */

// The browser build has its own backend, after the #else.
#ifndef __EMSCRIPTEN__

#define DEFAULT_CONNECT_TIMEOUT_MS 10000
#define DEFAULT_IDLE_TIMEOUT_MS    120000
#define DEFAULT_MAX_BODY_SIZE      ((size_t)64 << 20)
#define DEFAULT_MAX_REDIRECTS      5
#define READ_SIZE                  16384
#define POOL_IDLE_MS               30000

#ifndef NET_MAX_PER_HOST
#define NET_MAX_PER_HOST 6 // requests at once to one (host, port, tls)
#endif

struct http {
   void (*on_response)(http *h, const http_response *res, void *user_data);
   void (*on_data)(http *h, const char *data, size_t len, void *user_data);
   void (*on_done)(http *h, const http_response *res, const net_error *err,
                   void *user_data);
   void *user_data;
   net_url url;
   char method[16];
   char **headers;
   uint8_t *req_body;
   size_t req_body_len;
   bool has_body;
   int connect_timeout_ms, idle_timeout_ms, timeout_ms;
   int64_t end; // timeout_ms after http_start, -1 for none
   size_t max_body;   // buffered mode (no on_data)
   int max_redirects; // -1: don't follow
   net_tls tls;       // ca_pem is our copy

   // Network thread only.
   char *url_str;      // h->url when the head arrived, for res.url
   char *head;         // a copy of the response head, once it arrived
   http_response res;
   char *body; // buffered mode
   size_t body_len, body_cap;

   net_mutex cb_lock;
   bool freed; // under cb_lock: no more callbacks

   // Network thread only: the pool slot this request holds.
   bool slot, dialed, reused; // reused: conn came from the pool
   char slot_host[256];
   int slot_port;
   bool slot_tls;

   net_mutex lock;
   net_conn *conn; // NULL once the network thread has closed it
   bool aborted, done;
};

static NET_THREAD_LOCAL http *http_current;

/* Callbacks, held under cb_lock */

static void emit_response(http *h) {
   net_mutex_lock(&h->cb_lock);
   if (!h->freed && h->on_response)
      h->on_response(h, &h->res, h->user_data);
   net_mutex_unlock(&h->cb_lock);
}

static void emit_data(http *h, const char *data, size_t len) {
   net_mutex_lock(&h->cb_lock);
   if (!h->freed)
      h->on_data(h, data, len, h->user_data);
   net_mutex_unlock(&h->cb_lock);
}

static void emit_done(http *h, const http_response *res, const net_error *err) {
   net_mutex_lock(&h->cb_lock);
   if (!h->freed && h->on_done)
      h->on_done(h, res, err, h->user_data);
   net_mutex_unlock(&h->cb_lock);
}

static void too_large(http *h, net_error *err) {
   // No %zu: older Windows C runtimes lack it.
   net_error_set(err, NET_ERR_TOO_LARGE, "response body over %llu bytes",
                 (unsigned long long)h->max_body);
}

// Streams body bytes to on_data, or collects them without one. False with
// err set when the buffered body grows past max_body.
static bool deliver(http *h, const char *data, size_t len, net_error *err) {
   if (!len)
      return true;
   if (h->on_data) {
      emit_data(h, data, len);
      return true;
   }
   if (len > h->max_body - h->body_len) {
      too_large(h, err);
      return false;
   }
   if (h->body_len + len + 1 > h->body_cap) {
      size_t cap = h->body_cap ? h->body_cap : 4096;
      while (cap < h->body_len + len + 1)
         cap *= 2;
      char *p = NET_REALLOC(h->body, cap);
      if (!p) {
         net_error_set(err, NET_ERR_NOMEM, "out of memory");
         return false;
      }
      h->body = p;
      h->body_cap = cap;
   }
   memcpy(h->body + h->body_len, data, len);
   h->body_len += len;
   return true;
}

// Copies the head out of the read buffer so the response stays valid until
// on_done, and NUL-terminates the reason phrase in the copy.
static bool keep_head(http *h, const char *buf, size_t used,
                      const http_head *hd, net_error *err) {
   h->head = NET_MALLOC(used + 1);
   if (!h->head) {
      net_error_set(err, NET_ERR_NOMEM, "out of memory");
      return false;
   }
   memcpy(h->head, buf, used);
   h->head[used] = '\0';
   size_t reason = (size_t)(hd->reason - buf);
   h->head[reason + hd->reason_len] = '\0'; // the CR ending the status line
   h->url_str = net_url_string(&h->url);
   if (!h->url_str) {
      net_error_set(err, NET_ERR_NOMEM, "out of memory");
      return false;
   }
   h->res = (http_response){
       .url = h->url_str,
       .status = hd->status,
       .version = hd->version,
       .reason = h->head + reason,
       .headers = h->head + (hd->headers - buf),
       .headers_len = hd->headers_len,
   };
   return true;
}

/* The request */

// The earlier of deadline and the total timeout (-1 is "none" for both).
static int64_t capped(http *h, int64_t deadline) {
   if (h->end < 0)
      return deadline;
   return deadline < 0 || h->end < deadline ? h->end : deadline;
}

static int64_t idle_deadline(http *h) {
   return capped(h, h->idle_timeout_ms > 0 ? net_now_ms() + h->idle_timeout_ms
                                           : -1);
}

static bool past_end(http *h) {
   return h->end >= 0 && net_now_ms() >= h->end;
}

static void total_timeout(http *h, net_error *err) {
   net_error_set(err, NET_ERR_TIMEOUT, "request timed out after %d ms",
                 h->timeout_ms);
}

static void conn_error(http *h, const char *doing, net_error *err) {
   const char *e = net_conn_error(h->conn);
   int code = net_conn_code(h->conn);
   if (code == NET_ERR_TIMEOUT && past_end(h))
      total_timeout(h, err);
   else if (strcmp(e, "timed out") == 0)
      net_error_set(err, code, "%s: no answer from the server for %d s", doing,
                    h->idle_timeout_ms / 1000);
   else
      net_error_set(err, code, "%s: %s", doing, e);
}

// Delivers the body bytes in buf. False with err set if the body is
// malformed.
static bool decode(http *h, http_body *b, const char *buf, size_t len,
                   net_error *err) {
   while (len && !b->done) {
      const char *data;
      size_t data_len;
      long used = http_body_decode(b, buf, len, &data, &data_len);
      if (used < 0) {
         net_error_set(err, NET_ERR_PROTOCOL, "malformed chunked body");
         return false;
      }
      if (!deliver(h, data, data_len, err))
         return false;
      buf += used;
      len -= (size_t)used;
   }
   return true;
}

/* The pool */

// Connections are shared only between requests with the same TLS options.
typedef struct {
   char host[256];
   int port;
   bool tls;
   bool skip_verify;
   char *ca_pem; // NULL: the system's roots only
   int active;   // requests holding a slot
   int n_idle;
   net_conn *idle[NET_MAX_PER_HOST];
   int64_t idle_since[NET_MAX_PER_HOST];
} pool_host;

static struct {
   net_slock lock;
   net_scond cond; // a slot came free, or a request was freed
   pool_host *hosts;
   size_t n, cap;
} pool = {NET_SLOCK_INIT, NET_SCOND_INIT, NULL, 0, 0};

static bool same_ca(const char *a, const char *b) {
   return a == b || (a && b && strcmp(a, b) == 0);
}

// pool.lock held. NULL when out of memory (create) or absent.
static pool_host *pool_find(const char *host, int port, bool tls,
                            const net_tls *o, bool create) {
   bool skip = tls && o->insecure_skip_verify;
   const char *ca = tls && !skip ? o->ca_pem : NULL;
   for (size_t i = 0; i < pool.n; i++) {
      pool_host *p = &pool.hosts[i];
      if (p->port == port && p->tls == tls && strcmp(p->host, host) == 0 &&
          p->skip_verify == skip && same_ca(p->ca_pem, ca))
         return p;
   }
   if (!create)
      return NULL;
   char *ca_copy = NULL;
   if (ca) {
      size_t n = strlen(ca) + 1;
      if (!(ca_copy = NET_MALLOC(n)))
         return NULL;
      memcpy(ca_copy, ca, n);
   }
   if (pool.n == pool.cap) {
      size_t cap = pool.cap ? pool.cap * 2 : 8;
      pool_host *hs = NET_REALLOC(pool.hosts, cap * sizeof(*hs));
      if (!hs) {
         NET_FREE(ca_copy);
         return NULL;
      }
      pool.hosts = hs;
      pool.cap = cap;
   }
   pool_host *p = &pool.hosts[pool.n++];
   memset(p, 0, sizeof(*p));
   snprintf(p->host, sizeof(p->host), "%s", host);
   p->port = port;
   p->tls = tls;
   p->skip_verify = skip;
   p->ca_pem = ca_copy;
   return p;
}

// pool.lock held. Moves idle connections past POOL_IDLE_MS into out (up to
// cap; the rest go next time) and drops unused entries. Returns how many.
static size_t pool_expire(net_conn **out, size_t cap) {
   int64_t now = net_now_ms();
   size_t n = 0;
   for (size_t i = 0; i < pool.n;) {
      pool_host *p = &pool.hosts[i];
      for (int k = 0; k < p->n_idle && n < cap;) {
         if (now - p->idle_since[k] < POOL_IDLE_MS) {
            k++;
            continue;
         }
         out[n++] = p->idle[k];
         p->n_idle--;
         p->idle[k] = p->idle[p->n_idle];
         p->idle_since[k] = p->idle_since[p->n_idle];
      }
      if (p->active == 0 && p->n_idle == 0) {
         NET_FREE(p->ca_pem);
         pool.hosts[i] = pool.hosts[--pool.n];
      }
      else
         i++;
   }
   return n;
}

static void free_conns(net_conn **conns, size_t n) {
   for (size_t i = 0; i < n; i++)
      net_conn_free(conns[i]);
}

static bool is_aborted(http *h) {
   net_mutex_lock(&h->lock);
   bool a = h->aborted;
   net_mutex_unlock(&h->lock);
   return a;
}

// Waits for a slot to h->url's host and takes it, with an idle connection
// when the pool has one (*reused). False with err set on timeout or after
// http_free.
static bool pool_acquire(http *h, net_conn **reused, net_error *err) {
   *reused = NULL;
   net_conn *expired[8];
   size_t n_expired;
   bool ok = false;
   net_slock_lock(&pool.lock);
   n_expired = pool_expire(expired, 8);
   for (;;) {
      if (is_aborted(h)) {
         net_error_set(err, NET_ERR_CANCELLED, "cancelled");
         break;
      }
      pool_host *p = pool_find(h->url.host, h->url.port, h->url.secure,
                               &h->tls, true);
      if (!p) {
         net_error_set(err, NET_ERR_NOMEM, "out of memory");
         break;
      }
      if (p->n_idle > 0) {
         *reused = p->idle[--p->n_idle]; // the most recent
         p->active++;
         ok = true;
         break;
      }
      if (p->active < NET_MAX_PER_HOST) {
         p->active++;
         ok = true;
         break;
      }
      if (past_end(h)) {
         total_timeout(h, err);
         break;
      }
      net_scond_wait(&pool.cond, &pool.lock, h->end);
   }
   net_slock_unlock(&pool.lock);
   free_conns(expired, n_expired);
   if (ok) {
      h->slot = true;
      snprintf(h->slot_host, sizeof(h->slot_host), "%s", h->url.host);
      h->slot_port = h->url.port;
      h->slot_tls = h->url.secure;
   }
   return ok;
}

// Gives back h's slot, and keep (may be NULL) as an idle connection.
static void pool_release(http *h, net_conn *keep) {
   if (!h->slot) {
      net_conn_free(keep);
      return;
   }
   h->slot = false;
   net_slock_lock(&pool.lock);
   pool_host *p =
       pool_find(h->slot_host, h->slot_port, h->slot_tls, &h->tls, false);
   if (p) {
      p->active--;
      if (keep && p->n_idle < NET_MAX_PER_HOST) {
         p->idle[p->n_idle] = keep;
         p->idle_since[p->n_idle++] = net_now_ms();
         keep = NULL;
      }
   }
   net_scond_broadcast(&pool.cond);
   net_slock_unlock(&pool.lock);
   net_conn_free(keep);
}

// Wakes requests waiting for a slot, so a freed one notices.
static void pool_wake(void) {
   net_slock_lock(&pool.lock);
   net_scond_broadcast(&pool.cond);
   net_slock_unlock(&pool.lock);
}

// Connects (unless h->conn came from the pool), sends the request on
// h->conn and reads the response head into buf (HTTP_HEAD_MAX): *len bytes,
// the head is the first *used.
static bool exchange(http *h, char *buf, size_t *len, size_t *used,
                     http_head *hd, net_error *err) {
   net_conn *c = h->conn;
   *len = 0;
   int64_t deadline = capped(h, net_now_ms() + h->connect_timeout_ms);
   if (!h->dialed) {
      if (!net_conn_dial(c, h->url.host, h->url.port, h->url.secure, &h->tls,
                         deadline)) {
         if (net_conn_code(c) == NET_ERR_TIMEOUT && past_end(h))
            total_timeout(h, err);
         else
            net_error_set(err, net_conn_code(c), "%s", net_conn_error(c));
         return false;
      }
      h->dialed = true;
   }

   // Room for everything http_build_request writes.
   size_t cap = strlen(h->url.path) + 1024;
   for (size_t i = 0; h->headers && h->headers[i]; i++)
      cap += strlen(h->headers[i]) + 2;
   char *head = NET_MALLOC(cap);
   if (!head) {
      net_error_set(err, NET_ERR_NOMEM, "out of memory");
      return false;
   }
   int n = http_build_request(head, cap, h->method, &h->url,
                              (const char *const *)h->headers, h->has_body,
                              h->req_body_len);
   if (n < 0) {
      NET_FREE(head);
      net_error_set(err, NET_ERR_PROTOCOL, "invalid request header");
      return false;
   }
   bool sent = net_conn_write_all(c, head, (size_t)n, idle_deadline(h)) &&
               (!h->req_body_len ||
                net_conn_write_all(c, h->req_body, h->req_body_len,
                                   idle_deadline(h)));
   NET_FREE(head);
   if (!sent) {
      conn_error(h, "sending the request", err);
      return false;
   }

   bool head_request = strcmp(h->method, "HEAD") == 0;
   for (;;) {
      int ok = *len ? http_parse_head(buf, *len, head_request, hd, used,
                                      err->message, sizeof(err->message))
                    : 0;
      if (ok < 0) {
         err->code =
             *len >= HTTP_HEAD_MAX ? NET_ERR_TOO_LARGE : NET_ERR_PROTOCOL;
         return false;
      }
      if (ok > 0 && hd->status >= 100 && hd->status < 200) {
         // An interim answer (100 Continue, 103 Early Hints): skip it.
         memmove(buf, buf + *used, *len - *used);
         *len -= *used;
         continue;
      }
      if (ok > 0)
         return true;
      long r = net_conn_read_some(c, buf + *len, HTTP_HEAD_MAX - *len,
                                  idle_deadline(h));
      if (r == NET_CONN_EOF) {
         net_error_set(err, NET_ERR_CLOSED,
                       "connection closed before the response");
         return false;
      }
      if (r < 0) {
         conn_error(h, "waiting for the response", err);
         return false;
      }
      *len += (size_t)r;
   }
}

/* Redirects */

static bool is_redirect(int status) {
   return status == 301 || status == 302 || status == 303 || status == 307 ||
          status == 308;
}

static bool header_named(const char *line, const char *const *names) {
   const char *colon = strchr(line, ':');
   if (!colon)
      return false;
   size_t n = (size_t)(colon - line);
   for (int i = 0; names[i]; i++) {
      if (strlen(names[i]) != n)
         continue;
      size_t k = 0;
      while (k < n &&
             tolower((unsigned char)line[k]) == (unsigned char)names[i][k])
         k++;
      if (k == n)
         return true;
   }
   return false;
}

// Removes the request headers called any of names (lowercase).
static void drop_headers(http *h, const char *const *names) {
   if (!h->headers)
      return;
   size_t out = 0;
   for (size_t i = 0; h->headers[i]; i++) {
      if (header_named(h->headers[i], names))
         NET_FREE(h->headers[i]);
      else
         h->headers[out++] = h->headers[i];
   }
   h->headers[out] = NULL;
}

// Replaces h->conn with pooled (already connected), or with a new one when
// pooled is NULL; the old one is freed. False if http_free came first.
static bool reconnect(http *h, net_conn *pooled, net_error *err) {
   net_conn *fresh = pooled ? pooled : net_conn_new();
   if (!fresh) {
      net_error_set(err, NET_ERR_NOMEM, "out of memory");
      return false;
   }
   h->dialed = h->reused = pooled != NULL;
   net_mutex_lock(&h->lock);
   net_conn *old = h->conn;
   bool aborted = h->aborted;
   if (!aborted)
      h->conn = fresh;
   net_mutex_unlock(&h->lock);
   if (aborted) {
      net_conn_free(fresh);
      net_error_set(err, NET_ERR_CANCELLED, "cancelled");
      return false;
   }
   net_conn_free(old);
   return true;
}

// Points h at the redirect's target, as fetch does: 303 (and 301 / 302 from
// a POST) become GET without a body, credentials don't go to another
// origin, and https never goes to http.
static bool follow(http *h, const http_head *hd, const char *loc,
                   size_t loc_len, net_error *err) {
   net_url next;
   if (net_url_resolve(&h->url, loc, loc_len, &next) != 0) {
      net_error_set(err, NET_ERR_PROTOCOL, "bad redirect Location: %.*s",
                    (int)(loc_len > 200 ? 200 : loc_len), loc);
      return false;
   }
   if (h->url.secure && !next.secure) {
      net_url_free(&next);
      net_error_set(err, NET_ERR_PROTOCOL,
                    "redirect from https to http refused");
      return false;
   }
   bool to_get =
       (hd->status == 303 && strcmp(h->method, "HEAD") != 0) ||
       ((hd->status == 301 || hd->status == 302) &&
        strcmp(h->method, "POST") == 0);
   if (to_get) {
      static const char *const body_headers[] = {
          "content-type", "content-encoding", "content-language",
          "content-location", NULL};
      snprintf(h->method, sizeof(h->method), "GET");
      NET_FREE(h->req_body);
      h->req_body = NULL;
      h->req_body_len = 0;
      h->has_body = false;
      drop_headers(h, body_headers);
   }
   if (!net_url_same_origin(&h->url, &next)) {
      // Credentials, and a Host the caller set for the old origin.
      static const char *const origin_bound[] = {
          "authorization", "cookie", "proxy-authorization", "host", NULL};
      drop_headers(h, origin_bound);
   }
   net_url_free(&h->url);
   h->url = next;
   return reconnect(h, NULL, err);
}

/* The request */

// A pooled connection still open: nothing to read and not closed.
static bool ascii_eq_n(const char *a, const char *b, size_t n) {
   for (size_t i = 0; i < n; i++) {
      if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i]))
         return false;
   }
   return true;
}

static bool conn_alive(net_conn *c) {
   char b;
   return net_conn_read(c, &b, 1) == NET_CONN_AGAIN;
}

static bool idempotent(const char *method) {
   static const char *const ok[] = {"GET",    "HEAD",  "OPTIONS",
                                    "PUT",    "DELETE", "TRACE", NULL};
   for (int i = 0; ok[i]; i++) {
      if (strcmp(method, ok[i]) == 0)
         return true;
   }
   return false;
}

// The response's Connection header has "close".
static bool says_close(const http_head *hd) {
   size_t len;
   const char *v = http_header_find(hd->headers, hd->headers_len, "connection",
                                    &len);
   for (size_t i = 0; v && i + 5 <= len; i++) {
      if (ascii_eq_n(v + i, "close", 5))
         return true;
   }
   return false;
}

static void request(http *h, net_error *err) {
   char *buf = NET_MALLOC(HTTP_HEAD_MAX);
   if (!buf) {
      net_error_set(err, NET_ERR_NOMEM, "out of memory");
      return;
   }
   size_t len = 0, used = 0;
   http_head hd;
   bool keep = false;
   for (int redirects = 0;; redirects++) {
      net_conn *pooled;
      if (!pool_acquire(h, &pooled, err))
         goto out;
      if (pooled && !reconnect(h, pooled, err))
         goto out;
      // The server may have closed an idle connection: check before use.
      if (h->reused && !conn_alive(h->conn) && !reconnect(h, NULL, err))
         goto out;
      if (!exchange(h, buf, &len, &used, &hd, err)) {
         // A reused connection that failed before any answer was probably
         // closed under us; send an idempotent request again, once.
         bool retry = h->reused && len == 0 && err->code == NET_ERR_CLOSED &&
                      idempotent(h->method);
         if (!retry || !reconnect(h, NULL, err))
            goto out;
         *err = (net_error){0};
         if (!exchange(h, buf, &len, &used, &hd, err))
            goto out;
      }
      size_t loc_len = 0;
      const char *loc =
          is_redirect(hd.status) && h->max_redirects >= 0
              ? http_header_find(hd.headers, hd.headers_len, "location",
                                 &loc_len)
              : NULL;
      if (!loc)
         break; // the final answer
      if (redirects == h->max_redirects) {
         net_error_set(err, NET_ERR_PROTOCOL, "too many redirects (%d)",
                       h->max_redirects);
         goto out;
      }
      pool_release(h, NULL); // this connection's body isn't read: not kept
      if (!follow(h, &hd, loc, loc_len, err))
         goto out;
   }

   net_conn *c = h->conn;
   if (!keep_head(h, buf, used, &hd, err))
      goto out;
   emit_response(h);
   if (!h->on_data && hd.body == HTTP_BODY_LENGTH && hd.length > h->max_body) {
      too_large(h, err);
      goto out;
   }
   http_body b;
   http_body_init(&b, &hd);
   if (!decode(h, &b, buf + used, len - used, err))
      goto out;
   while (!b.done) {
      long r = net_conn_read_some(c, buf, READ_SIZE, idle_deadline(h));
      if (r == NET_CONN_EOF) {
         if (b.kind != HTTP_BODY_CLOSE)
            net_error_set(err, NET_ERR_CLOSED,
                          "connection closed before the end of the body");
         break;
      }
      if (r < 0) {
         conn_error(h, "reading the response", err);
         break;
      }
      if (!decode(h, &b, buf, (size_t)r, err))
         break;
   }
   keep = b.done && !err->code && b.kind != HTTP_BODY_CLOSE &&
          hd.version == 11 && !says_close(&hd);
out:
   NET_FREE(buf);
   net_conn *kept = NULL;
   if (keep) {
      net_mutex_lock(&h->lock);
      if (!h->aborted) { // a cancelled connection can't be reused
         kept = h->conn;
         h->conn = NULL;
      }
      net_mutex_unlock(&h->lock);
   }
   pool_release(h, kept);
}

/* Lifetime */

static void http_destroy(http *h) {
   net_url_free(&h->url);
   NET_FREE(h->url_str);
   NET_FREE((char *)h->tls.ca_pem);
   net_strv_free(h->headers);
   NET_FREE(h->req_body);
   NET_FREE(h->head);
   NET_FREE(h->body);
   net_conn_free(h->conn);
   net_mutex_destroy(&h->lock);
   net_mutex_destroy(&h->cb_lock);
   NET_FREE(h);
}

static void http_run(void *arg) {
   http *h = arg;
   http_current = h;
   net_error err = {0};
   request(h, &err);

   net_mutex_lock(&h->lock);
   net_conn *conn = h->conn;
   h->conn = NULL;
   net_mutex_unlock(&h->lock);
   net_conn_free(conn);

   if (h->head && !h->on_data && !err.code) {
      h->res.body = h->body ? h->body : "";
      h->res.body_len = h->body_len;
      if (h->body)
         h->body[h->body_len] = '\0';
   }
   emit_done(h, h->head ? &h->res : NULL, err.code ? &err : NULL);

   net_mutex_lock(&h->lock);
   h->done = true;
   bool free_now = h->aborted;
   net_mutex_unlock(&h->lock);
   if (free_now)
      http_destroy(h);
}

http *http_start(const http_desc *desc, const http_request *req) {
   if (!req)
      return NULL;
   http_desc o = desc ? *desc : (http_desc){0};
   http_request r = *req;
   http *h = NET_CALLOC(1, sizeof(*h));
   if (!h)
      return NULL;
   const char *method = r.method ? r.method : r.body ? "POST" : "GET";
   size_t method_len = strlen(method);
   if (!r.url || net_url_parse(r.url, &h->url) != 0) {
      NET_FREE(h);
      return NULL;
   }
   if (h->url.scheme != NET_HTTP || method_len == 0 ||
       method_len >= sizeof(h->method)) {
      net_url_free(&h->url);
      NET_FREE(h);
      return NULL;
   }
   for (size_t i = 0; i <= method_len; i++)
      h->method[i] = (char)toupper((unsigned char)method[i]);
   h->on_response = o.on_response;
   h->on_data = o.on_data;
   h->on_done = o.on_done;
   h->user_data = o.user_data;
   h->timeout_ms = o.timeout_ms > 0 ? o.timeout_ms : 0;
   h->end = h->timeout_ms ? net_now_ms() + h->timeout_ms : -1;
   h->connect_timeout_ms = o.connect_timeout_ms > 0
                               ? o.connect_timeout_ms
                               : DEFAULT_CONNECT_TIMEOUT_MS;
   h->max_body = o.max_body_size ? o.max_body_size : DEFAULT_MAX_BODY_SIZE;
   h->max_redirects = o.max_redirects == 0  ? DEFAULT_MAX_REDIRECTS
                      : o.max_redirects < 0 ? -1
                                            : o.max_redirects;
   h->idle_timeout_ms = o.idle_timeout_ms == 0  ? DEFAULT_IDLE_TIMEOUT_MS
                        : o.idle_timeout_ms < 0 ? 0
                                                : o.idle_timeout_ms;
   net_mutex_init(&h->lock);
   net_mutex_init(&h->cb_lock);

   bool ok = true;
   h->tls.insecure_skip_verify = o.tls.insecure_skip_verify;
   if (o.tls.ca_pem) {
      size_t n = strlen(o.tls.ca_pem) + 1;
      char *ca = NET_MALLOC(n);
      if (ca)
         memcpy(ca, o.tls.ca_pem, n);
      h->tls.ca_pem = ca;
      ok = ca != NULL;
   }
   h->headers = net_strv_copy(r.headers, &ok);
   if (ok && r.body) {
      h->has_body = true;
      h->req_body_len = r.body_len;
      h->req_body = NET_MALLOC(r.body_len ? r.body_len : 1);
      if (h->req_body)
         memcpy(h->req_body, r.body, r.body_len);
      else
         ok = false;
   }
   h->conn = ok ? net_conn_new() : NULL;
   if (!h->conn || !net_thread_start(http_run, h)) {
      http_destroy(h);
      return NULL;
   }
   return h;
}

void http_free(http *h) {
   if (!h)
      return;
   bool self = http_current == h;
   if (!self)
      net_mutex_lock(&h->cb_lock);
   h->freed = true;
   if (!self)
      net_mutex_unlock(&h->cb_lock);

   net_mutex_lock(&h->lock);
   h->aborted = true;
   bool free_now = h->done;
   if (!free_now && h->conn)
      net_conn_cancel(h->conn);
   net_mutex_unlock(&h->lock);
   if (free_now)
      http_destroy(h);
   else
      pool_wake(); // in case it is waiting for a slot
}

#else // __EMSCRIPTEN__

/* HTTP client for the browser (Emscripten): the http_* API on the
 * browser's fetch, through a small EM_JS shim. A ReadableStream reader
 * streams the body to on_data as it arrives (SSE, LLM token streams), or it
 * is collected for on_done without one, as on native. http_free aborts the
 * fetch with an AbortController.
 *
 * Callbacks run on the browser's main thread. The browser owns the
 * connection: timeout_ms is honoured (setTimeout, then abort), but
 * connect_timeout_ms and idle_timeout_ms are ignored; redirects
 * are followed by the browser (max_redirects = -1 asks for
 * redirect: "manual", which reports an opaque status 0), forbidden headers
 * (Host, Cookie, User-Agent, ...) are dropped, CORS decides which response
 * headers are visible, and version is always 11.
 */

#include <emscripten.h>

#define DEFAULT_MAX_BODY_SIZE ((size_t)64 << 20)

struct http {
   int id; // the shim's fetch, 0 once finished
   void (*on_response)(http *h, const http_response *res, void *user_data);
   void (*on_data)(http *h, const char *data, size_t len, void *user_data);
   void (*on_done)(http *h, const http_response *res, const net_error *err,
                   void *user_data);
   void *user_data;
   size_t max_body;
   bool have_res;
   http_response res;
   char *head; // url, reason and headers for res, one allocation
   char *body; // buffered mode
   size_t body_len, body_cap;
   bool failed; // buffered body too large or out of memory
   net_error err;
};

/* Called by the shim; all on the main thread. Exported (KEEPALIVE) so the
 * JavaScript can reach them, and named for the API's namespace. */

EMSCRIPTEN_KEEPALIVE void http_emscripten_response(http *h, int status,
                                                   const char *reason,
                                                   const char *headers,
                                                   const char *url);
EMSCRIPTEN_KEEPALIVE int http_emscripten_data(http *h, const char *data,
                                              size_t len);
EMSCRIPTEN_KEEPALIVE void http_emscripten_done(http *h, int code,
                                               const char *message);

void http_emscripten_response(http *h, int status, const char *reason,
                              const char *headers, const char *url) {
   size_t ul = strlen(url) + 1, rl = strlen(reason) + 1,
          hl = strlen(headers) + 1;
   h->head = NET_MALLOC(ul + rl + hl);
   if (!h->head) {
      h->failed = true;
      net_error_set(&h->err, NET_ERR_NOMEM, "out of memory");
      return;
   }
   memcpy(h->head, url, ul);
   memcpy(h->head + ul, reason, rl);
   memcpy(h->head + ul + rl, headers, hl);
   h->res = (http_response){
       .url = h->head,
       .status = status,
       .version = 11,
       .reason = h->head + ul,
       .headers = h->head + ul + rl,
       .headers_len = hl - 1,
   };
   h->have_res = true;
   if (h->on_response)
      h->on_response(h, &h->res, h->user_data);
}

// Returns 0 to stop the stream (the buffered body failed).
int http_emscripten_data(http *h, const char *data, size_t len) {
   if (h->failed)
      return false;
   if (h->on_data) {
      h->on_data(h, data, len, h->user_data);
      return true;
   }
   if (len > h->max_body - h->body_len) {
      h->failed = true;
      net_error_set(&h->err, NET_ERR_TOO_LARGE, "response body over %llu bytes",
                    (unsigned long long)h->max_body);
      return false;
   }
   if (h->body_len + len + 1 > h->body_cap) {
      size_t cap = h->body_cap ? h->body_cap : 4096;
      while (cap < h->body_len + len + 1)
         cap *= 2;
      char *p = NET_REALLOC(h->body, cap);
      if (!p) {
         h->failed = true;
         net_error_set(&h->err, NET_ERR_NOMEM, "out of memory");
         return false;
      }
      h->body = p;
      h->body_cap = cap;
   }
   memcpy(h->body + h->body_len, data, len);
   h->body_len += len;
   return true;
}

// code: NET_OK, or the NET_ERR_* the shim saw.
void http_emscripten_done(http *h, int code, const char *message) {
   h->id = 0;
   net_error *err = NULL;
   if (h->failed) {
      err = &h->err;
   } else if (code != NET_OK) {
      net_error_set(&h->err, code, "%s", message);
      err = &h->err;
   } else if (h->have_res && !h->on_data) {
      h->res.body = h->body ? h->body : "";
      h->res.body_len = h->body_len;
      if (h->body)
         h->body[h->body_len] = '\0';
   }
   if (h->on_done)
      h->on_done(h, h->have_res ? &h->res : NULL, err, h->user_data);
}

/* The shim */

// One table of running fetches, by id. Every call back into C first checks
// that the fetch is still in it, so nothing runs after http_free.
EM_JS_DEPS(webc_fetch, "$UTF8ToString,$stringToNewUTF8,malloc,free")

EM_JS(int, webc_fetch_start,
      (void *h, const char *url, const char *method, const char *headers,
       const void *body, size_t body_len, int manual, int timeout_ms),
      {
         const F = globalThis.webcFetch ||
                   (globalThis.webcFetch = {next : 1, live : new Map()});
         const id = F.next++;
         const ctl = new AbortController();
         F.live.set(id, ctl);
         const alive = () => F.live.has(id);
         let timer = 0;
         const finish = (code, msg) => {
            if (!alive())
               return;
            F.live.delete(id);
            clearTimeout(timer);
            const m = stringToNewUTF8(msg);
            _http_emscripten_done(h, code, m);
            _free(m);
         };
         const hdrs = new Headers();
         for (const line of UTF8ToString(headers).split("\n")) {
            const i = line.indexOf(":");
            if (i <= 0)
               continue;
            try {
               hdrs.append(line.slice(0, i).trim(), line.slice(i + 1).trim());
            } catch (e) {
               // a name or value fetch refuses: dropped, like forbidden ones
            }
         }
         const init = {
            method : UTF8ToString(method),
            headers : hdrs,
            signal : ctl.signal,
            redirect : manual ? "manual" : "follow",
         };
         if (body)
            init.body = HEAPU8.slice(body, body + body_len);
         if (timeout_ms > 0)
            timer = setTimeout(() => {
               finish(5, "request timed out after " + timeout_ms + " ms");
               ctl.abort();
            }, timeout_ms);
         fetch(UTF8ToString(url), init)
             .then(async (res) => {
                if (!alive())
                   return;
                let hs = "";
                res.headers.forEach((v, k) => { hs += k + ": " + v + "\r\n"; });
                const a = stringToNewUTF8(res.statusText || "");
                const b = stringToNewUTF8(hs);
                const c = stringToNewUTF8(res.url || "");
                _http_emscripten_response(h, res.status, a, b, c);
                _free(a);
                _free(b);
                _free(c);
                const reader = res.body ? res.body.getReader() : null;
                while (reader) {
                   let r;
                   try {
                      r = await reader.read();
                   } catch (e) {
                      finish(6, "reading the response: " + e.message); // CLOSED
                      return;
                   }
                   if (!alive()) {
                      reader.cancel().catch(() => {});
                      return;
                   }
                   if (r.done)
                      break;
                   const v = r.value;
                   const p = _malloc(v.length || 1);
                   HEAPU8.set(v, p);
                   const go = _http_emscripten_data(h, p, v.length);
                   _free(p);
                   if (!go || !alive()) {
                      ctl.abort();
                      if (!go)
                         finish(0, ""); // the C side has its own error
                      return;
                   }
                }
                finish(0, "");
             })
             .catch((e) => {
                // Network failure, CORS or a bad request: fetch can't tell
                // them apart.
                finish(2, "fetch failed: " + (e && e.message ? e.message : e));
             });
         return id;
      })

EM_JS(void, webc_fetch_abort, (int id), {
   const F = globalThis.webcFetch;
   const ctl = F && F.live.get(id);
   if (ctl) {
      F.live.delete(id);
      ctl.abort();
   }
})

// The shim passes the error codes as numbers.
_Static_assert(NET_ERR_CONNECT == 2 && NET_ERR_TIMEOUT == 5 &&
                   NET_ERR_CLOSED == 6,
               "update the codes in webc_fetch_start");

/* The public API */

http *http_start(const http_desc *desc, const http_request *req) {
   if (!req || !req->url)
      return NULL;
   net_url u;
   if (net_url_parse(req->url, &u) != 0)
      return NULL;
   bool is_http = u.scheme == NET_HTTP;
   net_url_free(&u);
   if (!is_http)
      return NULL;
   http_desc o = desc ? *desc : (http_desc){0};
   const char *method = req->method ? req->method : req->body ? "POST" : "GET";
   char m[16];
   size_t ml = strlen(method);
   if (ml == 0 || ml >= sizeof(m))
      return NULL;
   for (size_t i = 0; i <= ml; i++)
      m[i] = (char)toupper((unsigned char)method[i]);

   size_t hl = 1;
   for (int i = 0; req->headers && req->headers[i]; i++)
      hl += strlen(req->headers[i]) + 1;
   char *headers = NET_MALLOC(hl);
   http *h = NET_CALLOC(1, sizeof(*h));
   if (!headers || !h) {
      NET_FREE(headers);
      NET_FREE(h);
      return NULL;
   }
   size_t n = 0;
   for (int i = 0; req->headers && req->headers[i]; i++) {
      size_t k = strlen(req->headers[i]);
      memcpy(headers + n, req->headers[i], k);
      n += k;
      headers[n++] = '\n';
   }
   headers[n] = '\0';

   h->on_response = o.on_response;
   h->on_data = o.on_data;
   h->on_done = o.on_done;
   h->user_data = o.user_data;
   h->max_body = o.max_body_size ? o.max_body_size : DEFAULT_MAX_BODY_SIZE;
   // fetch copies the body before returning.
   h->id = webc_fetch_start(h, req->url, m, headers, req->body,
                            req->body ? req->body_len : 0,
                            o.max_redirects < 0,
                            o.timeout_ms > 0 ? o.timeout_ms : 0);
   NET_FREE(headers);
   return h;
}

void http_free(http *h) {
   if (!h)
      return;
   if (h->id)
      webc_fetch_abort(h->id);
   NET_FREE(h->head);
   NET_FREE(h->body);
   NET_FREE(h);
}

#endif // __EMSCRIPTEN__

// ==== event_source ===========================================================

// The Server-Sent Events parser (event_source_* in the API).

#define DEFAULT_MAX (1u << 20)

void event_source_init(event_source_parser *p, const event_source_desc *desc) {
   event_source_desc o = desc ? *desc : (event_source_desc){0};
   memset(p, 0, sizeof(*p));
   p->on_event = o.on_event;
   p->user_data = o.user_data;
   p->max = o.max ? o.max : DEFAULT_MAX;
   p->last_id = "";
   p->retry_ms = -1;
}

void event_source_free(event_source_parser *p) {
   NET_FREE(p->line);
   NET_FREE(p->data);
   NET_FREE(p->id_buf);
   memset(p, 0, sizeof(*p));
}

static bool event_source_reserve(char **buf, size_t *cap, size_t need) {
   if (need <= *cap)
      return true;
   size_t n = *cap ? *cap : 256;
   while (n < need)
      n *= 2;
   char *b = NET_REALLOC(*buf, n);
   if (!b)
      return false;
   *buf = b;
   *cap = n;
   return true;
}

static bool line_done(event_source_parser *p) {
   const char *line = p->line;
   size_t len = p->line_len;
   p->line_len = 0;

   if (len == 0) {
      // A blank line dispatches the event, if it has data.
      if (p->data_len) {
         p->data_len--; // the last data line's "\n"
         p->data[p->data_len] = '\0';
         event_source_event ev = {
             .type = p->event[0] ? p->event : "message",
             .id = p->last_id,
             .data = p->data,
             .len = p->data_len,
         };
         if (p->on_event)
            p->on_event(p, &ev, p->user_data);
      }
      p->data_len = 0;
      p->event[0] = '\0';
      return true;
   }
   if (line[0] == ':')
      return true; // a comment, e.g. a keep-alive

   const char *colon = memchr(line, ':', len);
   size_t name_len = colon ? (size_t)(colon - line) : len;
   const char *value = colon ? colon + 1 : line + len;
   if (value < line + len && *value == ' ')
      value++;
   size_t value_len = (size_t)(line + len - value);

   if (name_len == 4 && memcmp(line, "data", 4) == 0) {
      if (p->data_len + value_len + 1 > p->max ||
          !event_source_reserve(&p->data, &p->data_cap,
                                p->data_len + value_len + 2))
         return false;
      memcpy(p->data + p->data_len, value, value_len);
      p->data_len += value_len;
      p->data[p->data_len++] = '\n';
   } else if (name_len == 5 && memcmp(line, "event", 5) == 0) {
      snprintf(p->event, sizeof(p->event), "%.*s", (int)value_len, value);
   } else if (name_len == 2 && memcmp(line, "id", 2) == 0) {
      // An id with a NUL in it is ignored (the spec's rule).
      if (!memchr(value, '\0', value_len)) {
         if (!event_source_reserve(&p->id_buf, &p->id_cap, value_len + 1))
            return false;
         memcpy(p->id_buf, value, value_len);
         p->id_buf[value_len] = '\0';
         p->last_id = p->id_buf;
      }
   } else if (name_len == 5 && memcmp(line, "retry", 5) == 0) {
      long ms = 0;
      size_t i = 0;
      while (i < value_len && value[i] >= '0' && value[i] <= '9' &&
             ms < 100000000)
         ms = ms * 10 + (value[i++] - '0');
      if (value_len && i == value_len)
         p->retry_ms = (int)ms; // only ASCII digits count
   }
   return true;
}

bool event_source_feed(event_source_parser *p, const char *in, size_t len) {
   for (size_t i = 0; i < len; i++) {
      char c = in[i];
      if (p->after_cr) {
         p->after_cr = false;
         if (c == '\n')
            continue;
      }
      if (c == '\r' || c == '\n') {
         p->after_cr = c == '\r';
         if (!line_done(p))
            return false;
         continue;
      }
      // Take the rest of the line in one go.
      size_t end = i;
      while (end < len && in[end] != '\r' && in[end] != '\n')
         end++;
      size_t n = end - i;
      if (p->line_len + n > p->max ||
          !event_source_reserve(&p->line, &p->line_cap, p->line_len + n))
         return false;
      memcpy(p->line + p->line_len, in + i, n);
      p->line_len += n;
      i = end - 1;
   }
   return true;
}

#endif // WEBC_IMPLEMENTATION
