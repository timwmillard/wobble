/* phx_json.h — Phoenix Channels V2 JSON framing, for talking to an Elixir
 * Phoenix server over a WebSocket (websocket_start on
 * "wss://host/socket/websocket?vsn=2.0.0"). Every frame is an array:
 *
 *    [join_ref, ref, topic, event, payload]
 *
 * No I/O and no channel state: the app owns refs, joining and the
 * heartbeat (a "heartbeat" event on topic "phoenix" every ~30 s).
 *
 * Single file, stb-style. Needs json.h and base.h. In exactly one C file:
 *
 *    #define JSON_IMPLEMENTATION
 *    #define PHX_JSON_IMPLEMENTATION
 *    #include "phx_json.h"
 *
 * Receiving, e.g. in a websocket message handler, into a scratch arena:
 *
 *    phx_msg m;
 *    arena_temp t = arena_temp_begin(&scratch);
 *    if (phx_parse(&scratch, string_view_bytes(data, len), &m) &&
 *        string_eq(m.event, S("phx_reply")) &&
 *        string_eq(phx_reply_status(&m), S("ok")))
 *       ... json_get(phx_reply_response(&m), S("token")) ...
 *    arena_temp_end(t);
 *
 * Sending:
 *
 *    string_builder sb = sb_init(&scratch);
 *    phx_write(&sb, S("1"), S("1"), S("room:lobby"), S("phx_join"), S("{}"));
 *    string frame = sb_string(&sb);
 *    websocket_send_text(w, frame.data, frame.len);
 */

#ifndef PHX_JSON_H
#define PHX_JSON_H

#include "json.h"

typedef struct {
   string join_ref; // empty when null
   string ref;      // empty when null
   string topic;
   string event;
   json *payload; // an object, never NULL after a successful parse
} phx_msg;

// Parses one frame into a. False if it isn't a 5-element array with string
// topic and event and an object payload.
bool phx_parse(arena *a, string text, phx_msg *out);

// Appends a frame to sb. join_ref and ref may be empty for null. payload is
// raw JSON (an object), written as is; empty for {}.
void phx_write(string_builder *sb, string join_ref, string ref, string topic,
               string event, string payload);

// For a phx_reply: payload.status ("ok" / "error", empty if missing) and
// payload.response (NULL if missing).
string phx_reply_status(const phx_msg *m);
json *phx_reply_response(const phx_msg *m);

#endif // PHX_JSON_H

#ifdef PHX_JSON_IMPLEMENTATION
#ifndef PHX_JSON_IMPLEMENTED
#define PHX_JSON_IMPLEMENTED

static string phx_ref_(const json *j) {
   return j && j->type == JSON_STRING ? j->str : (string){0};
}

bool phx_parse(arena *a, string text, phx_msg *out) {
   json *j = json_parse(a, text);
   if (!j || j->type != JSON_ARRAY || j->len != 5)
      return false;
   json *topic = json_at(j, 2), *event = json_at(j, 3),
        *payload = json_at(j, 4);
   if (topic->type != JSON_STRING || event->type != JSON_STRING ||
       payload->type != JSON_OBJECT)
      return false;
   *out = (phx_msg){
       .join_ref = phx_ref_(json_at(j, 0)),
       .ref = phx_ref_(json_at(j, 1)),
       .topic = topic->str,
       .event = event->str,
       .payload = payload,
   };
   return true;
}

static void phx_write_ref_(string_builder *sb, string ref) {
   if (ref.len)
      json_write_string(sb, ref);
   else
      sb_append(sb, S("null"));
}

void phx_write(string_builder *sb, string join_ref, string ref, string topic,
               string event, string payload) {
   sb_push(sb, '[');
   phx_write_ref_(sb, join_ref);
   sb_push(sb, ',');
   phx_write_ref_(sb, ref);
   sb_push(sb, ',');
   json_write_string(sb, topic);
   sb_push(sb, ',');
   json_write_string(sb, event);
   sb_push(sb, ',');
   sb_append(sb, payload.len ? payload : S("{}"));
   sb_push(sb, ']');
}

string phx_reply_status(const phx_msg *m) {
   return json_str(json_get(m->payload, S("status")));
}

json *phx_reply_response(const phx_msg *m) {
   return json_get(m->payload, S("response"));
}

#endif // PHX_JSON_IMPLEMENTED
#endif // PHX_JSON_IMPLEMENTATION
