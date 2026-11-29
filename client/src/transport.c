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
// NET_ERR_CONNECT / _CLOSED), so keep these generic; the detail goes to
// stderr.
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
   if (err) {
      if (err->message[0])
         fprintf(stderr, "transport: %s\n", err->message);
      snprintf(text, sizeof(text), "%s", describe(err));
   } else if (reason && reason[0]) {
      snprintf(text, sizeof(text), "%s", reason);
   } else {
      snprintf(text, sizeof(text), "connection closed (%d)", code);
   }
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
