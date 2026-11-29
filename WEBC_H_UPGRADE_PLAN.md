# Upgrade plan: wobble onto `webc.h`

Handoff for moving the client from its copy of the net sources (`client/src/net/`) to the
single header `webc.h` from cbase, and from two transports to one.

## Why

- `client/src/net/` is a copy of the multi-file sources from before the
  webc roadmap work (cbase `webc/`, Nov 2026). It still has the old API
  (`ws_connect`, `ws_desc`, `on_error`) and none of the fixes since.
- webc now has a **browser backend** (`websocket_*` on the browser's own
  WebSocket under `__EMSCRIPTEN__`). So `transport_native.c` and
  `transport_web.c` can become **one `transport.c` with no `#ifdef`s**.
- One vendored file (`deps/webc.h`) replaces 17 source files and the `net`
  CMake target.

wobble only uses the WebSocket part (Phoenix Channels over `wss://`), all
through `src/transport.h`. `main.c`, `bot.c` and `game.c` don't change.

## What changed in webc that matters here

| Before (`src/net/net.h`) | Now (`webc.h`) |
| ------------------------ | -------------- |
| `ws *ws_connect(&(ws_desc){.url = ..., callbacks})` | `websocket *websocket_start(&(websocket_desc){callbacks}, &(websocket_request){.url = ...})` |
| `ws_send_text`, `ws_close`, `ws_free` | `websocket_send_text`, `websocket_close`, `websocket_free` |
| `on_open(w, ud)` | `on_open(w, const char *protocol, const http_response *res, ud)` |
| `on_error(w, message, ud)` then `on_close(w, code, reason, ud)` | **one** `on_close(w, code, reason, const net_error *err, ud)`: `err` is NULL for a clean close, else `{code, message}` |
| errors are strings | `err->code` is `NET_ERR_DNS`, `_CONNECT`, `_TLS`, `_CERT`, `_TIMEOUT`, `_CLOSED`, `_PROTOCOL`, `_TOO_LARGE`, `_NOMEM` |
| `WS_CLOSE_NORMAL` | `WEBSOCKET_CLOSE_NORMAL` |

These are unchanged: the threading contract (callbacks on a network thread natively,
`*_free` from any thread without blocking on I/O), the 30 s pings, and
the 16 MiB message limit. In the browser, callbacks run on the main thread
between frames, so wobble's `Rtask_post` plus `conn_gen` hand-off in `main.c` is
correct on both.

Also new and available if wanted: `websocket_buffered_amount()` and
`max_send_buffer` (backpressure), `websocket_ping()`/`on_pong` (RTT, native
only), and `net_tls` (`.tls = {.ca_pem = ...}` or `insecure_skip_verify`
for a local `wss://` dev server).

## Before starting

1. **Push cbase.** Its `master` is ~24 commits ahead of `origin/master`, and
   cdeps fetches `timwmillard/cbase` from GitHub. The webc work is commits
   `551532d`..`84fafe2` (plus whatever came after).
2. In cbase: `make -C webc check-h test` should pass. That builds `webc.h`
   and runs the native, TLS and browser (emcc + node) tests.

## Steps

### 1. Vendor `webc.h`

`client/deps.lua`, in the first cbase entry (the flattened one):

```lua
files = { 'lib/base.h', 'webc/webc.h' },
```

Re-run cdeps to fetch it and refresh `deps.lock`. That gives `client/deps/webc.h`.

`client/src/deps.c` compiles the implementation once, for every build
(native, bot, tests, web):

```c
#define BASE_IMPLEMENTATION
#include "base.h"

#define WEBC_IMPLEMENTATION
#include "webc.h"
```

`webc.h` doesn't need `base.h`, and its public names are `websocket_*`,
`http_*`, `event_source_*` and `net_*`. Only `deps.c` and `transport.c`
include it, so `main.c`'s `net_kind` / `NET_OPEN` enum is unaffected. The
defaults for `NET_MAX_PER_HOST`, `NET_THREAD_STACK` and `NET_MALLOC` are
fine.

### 2. One `transport.c`

Replace `transport_native.c` and `transport_web.c` with this. `transport.h`
stays as it is, apart from its top comment.

```c
/* transport.c — one WebSocket to the game server, on webc: the OS's TLS on
 * a network thread natively, the browser's own WebSocket on the main
 * thread in the web build. Callbacks may run on another thread: hand them
 * to the game's thread (main.c: Rtask_post) before touching the game. */

#include "transport.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "webc.h"

#define SOCKET_PATH "/socket/websocket?vsn=2.0.0"

struct transport {
   websocket *ws;
   transport_callbacks cb;
};

static void on_open(websocket *w, const char *protocol,
                    const http_response *res, void *ud) {
   (void)w, (void)protocol, (void)res;
   transport *t = ud;
   if (t->cb.on_open)
      t->cb.on_open(t->cb.user_data);
}

static void on_message(websocket *w, const char *data, size_t len,
                       bool binary, void *ud) {
   (void)w;
   transport *t = ud;
   if (!binary && t->cb.on_message) // Phoenix V2 JSON is text
      t->cb.on_message(data, len, t->cb.user_data);
}

// What the player sees. The browser hides failure causes (always
// NET_ERR_CONNECT / _CLOSED), so keep these generic.
static const char *describe(const net_error *err) {
   switch (err->code) {
   case NET_ERR_DNS:
   case NET_ERR_CONNECT:
      return "couldn't reach the server";
   case NET_ERR_TIMEOUT:
      return "the server stopped answering";
   case NET_ERR_TLS:
   case NET_ERR_CERT:
      return "couldn't make a secure connection";
   default:
      return "connection lost";
   }
}

// The one terminal callback: no more deduping error-then-close.
static void on_close(websocket *w, int code, const char *reason,
                     const net_error *err, void *ud) {
   (void)w;
   transport *t = ud;
   char text[160];
   if (err)
      snprintf(text, sizeof(text), "%s", describe(err));
   else if (reason[0])
      snprintf(text, sizeof(text), "%s", reason);
   else
      snprintf(text, sizeof(text), "connection closed (%d)", code);
   if (t->cb.on_close)
      t->cb.on_close(text, t->cb.user_data);
}

transport *transport_connect(const char *server, transport_callbacks cb) {
   size_t n = strlen(server);
   while (n > 0 && server[n - 1] == '/')
      n--;
   char *url = malloc(n + sizeof(SOCKET_PATH));
   transport *t = calloc(1, sizeof(*t));
   if (!url || !t) {
      free(url);
      free(t);
      return NULL;
   }
   memcpy(url, server, n);
   memcpy(url + n, SOCKET_PATH, sizeof(SOCKET_PATH));
   t->cb = cb;
   // Callbacks get t, not t->ws, so one arriving before the assignment
   // below is fine.
   t->ws = websocket_start(
       &(websocket_desc){.on_open = on_open,
                         .on_message = on_message,
                         .on_close = on_close,
                         .user_data = t},
       &(websocket_request){.url = url}); // copied
   free(url);
   if (!t->ws) { // bad URL (not ws:// / wss://) or out of memory
      free(t);
      return NULL;
   }
   return t;
}

bool transport_send(transport *t, const char *data, size_t len) {
   return t && websocket_send_text(t->ws, data, len);
}

void transport_free(transport *t) {
   if (!t)
      return;
   websocket_free(t->ws); // no callback runs once this returns
   free(t);
}
```

Things to decide while doing it:

- **Error text.** Today native shows webc's raw message (e.g. `connect to
  host:443: Connection refused`) and web shows "couldn't reach the server".
  The draft above makes both generic and the same. If the raw detail is
  useful (e.g. in the bot or a log), print `err->message` there as well.
- **`describe()` and reconnecting.** `err->code` is now good enough to
  decide whether to retry, e.g. `_CERT` / `_PROTOCOL` shouldn't be retried
  and `_TIMEOUT` / `_CLOSED` should be. `game_disconnected` only gets a
  string today. If auto-rejoin is wanted later, pass the code through
  `transport_callbacks.on_close`.

### 3. CMake (`client/CMakeLists.txt`)

- Delete the `net` library (`add_library(net STATIC src/net/...)` and its
  link settings) and the `if(EMSCRIPTEN) ... transport_web.c ... else ...
  transport_native.c` split.
- `wobble_core` gets `src/transport.c`. `deps/` must be on its include path
  (`base.h` already comes from there, so it probably is).
- Link per platform, on `wobble_core`:
  - Apple: `-framework Network -framework Security -framework CoreFoundation`
  - Windows: `ws2_32 secur32 crypt32 bcrypt`. **`crypt32` is new** (the
    custom-CA path); the old list was `ws2_32 secur32 bcrypt`.
  - Emscripten: `-lwebsocket.js` (as today)
  - Other Unix: `${CMAKE_DL_LIBS} pthread` (libssl is still `dlopen`ed;
    `NET_LIBSSL` still overrides)
- Keep wobble's `-Wall -Wextra -Wpedantic` on its own files. `webc.h`
  compiles clean under `-std=c11 -Wall -Wextra -Werror -Wpedantic` with
  clang, gcc/mingw and emcc.
- Then `git rm -r client/src/net client/src/transport_native.c
  client/src/transport_web.c`.

### 4. JSON and Phoenix framing: keep wobble's for now

cbase also has `webc_json.h` and `webc_phx.h`, ported *from* wobble's
`json.c` / `phx.c` but without `base.h`: a malloc'd tree, `const char *` +
length strings, `json_free`. wobble's are arena + `string`, and `game.c`
uses them throughout (`json_get(p, S("pts"))`, `string_dup(next, json_str(...))`).
Switching buys nothing for wobble today and touches most of `game.c`.
**Recommendation: leave `json.c` / `phx.c` as they are.** Revisit only if
the two copies drift apart in behaviour (webc's number parsing is
locale-independent; wobble's uses `strtod`).

Also note the name clash if both are ever included in one file: both
define `json`, `json_get`, `json_at`, `json_str`, `phx_parse`.

## Verification

- macOS native: build, join a room against `ws://localhost:4000` and
  `wss://wobblegame.fly.dev`; leave and rejoin (the `conn_gen` drop path);
  kill the server mid-game and check the disconnect message.
- Bots: `./build/wobble_bot -s ws://localhost:4000 -r bots -n 8`, and
  `client/tests/e2e.sh`.
- Web build: `wss://` from the browser, plus the same leave/rejoin and kill-the-server checks.
  `on_open`'s `protocol` is `""` and `res` has no headers there, which
  is expected.
- Windows (MinGW cross build): it links with `crypt32`. **webc's Windows
  backend has only been compiled, never run.** If anything breaks it's
  most likely here (SChannel); run the client on a real Windows machine
  before a release.
- Linux release build: the backend has been compiled but not run on Linux.
  Run it against `wss://wobblegame.fly.dev` before a release. On macOS
  it was tested against Homebrew OpenSSL (`NET_LIBSSL`).
- `game_test`, `link_test`: unchanged; they don't touch the transport.

## Out of scope

- HTTP and SSE from webc: wobble doesn't use them (they are in `webc.h`
  anyway; unused code is a few KB).
- A `phx_socket_url()` helper in `webc_phx.h`: the roadmap holds that until
  a second Phoenix app exists. wobble keeps `SOCKET_PATH`.
- Auto-reconnect: app policy, not webc's (see the error-code note above).

## Rollback

It's one commit in wobble: `deps.lua`/`deps.lock`, `deps.c`,
`transport.c`, `CMakeLists.txt`, and the deleted files. Reverting it
restores `src/net/` and both transports.
