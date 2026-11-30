/* json.h — a small JSON parser and writer for API responses and
 * WebSocket messages, on base.h: the tree is built in an arena and strings
 * are `string` slices. Objects, arrays, strings (escapes and \u
 * surrogates), numbers, true / false / null.
 *
 * Single file, stb-style. Needs base.h (lib/base.h). In exactly one C file:
 *
 *    #define JSON_IMPLEMENTATION
 *    #include "json.h"
 *
 * (and BASE_IMPLEMENTATION in one C file, for base.h itself).
 *
 * Reading, e.g. into a scratch arena dropped after the message:
 *
 *    arena_temp t = arena_temp_begin(&scratch);
 *    json *root = json_parse(&scratch, text);
 *    if (root) {
 *       string msg = json_str(json_get(json_get(root, S("error")),
 *                                      S("message")));
 *       f64 n = json_num(json_at(json_get(root, S("items")), 0), 0);
 *    }
 *    arena_temp_end(t);
 *
 * Writing, into a string_builder:
 *
 *    string_builder sb = sb_init(&scratch);
 *    sb_append(&sb, S("{\"name\":"));
 *    json_write_string(&sb, name);
 *    sb_push(&sb, '}');
 *    string out = sb_string(&sb);
 *    websocket_send_text(w, out.data, out.len);
 *
 * Numbers are read and written with '.' whatever the C locale is.
 */

#ifndef JSON_H
#define JSON_H

#include "base.h"

typedef enum {
   JSON_NULL,
   JSON_BOOL,
   JSON_NUMBER,
   JSON_STRING,
   JSON_ARRAY,
   JSON_OBJECT,
} json_type;

typedef struct json json;
struct json {
   json_type type;
   bool boolean; // JSON_BOOL
   f64 number;   // JSON_NUMBER
   string str;   // JSON_STRING, decoded to UTF-8
   json *items;  // JSON_ARRAY items, JSON_OBJECT values
   string *keys; // JSON_OBJECT keys, decoded
   usize len;    // number of items (and keys)
};

// Parses all of text. NULL if it isn't valid JSON or nests deeper than 64.
// The tree and its strings are allocated in a, so text can go away; there
// is nothing to free but the arena.
json *json_parse(arena *a, string text);

// Lookups take NULL and the wrong type, so they chain:
//    json_str(json_get(json_get(j, S("error")), S("message")))

// The member key of an object, or NULL. The first one wins if a key repeats.
json *json_get(json *j, string key);
// Item i of an array, or NULL.
json *json_at(json *j, usize i);
// j's string, or an empty string if j isn't one.
string json_str(const json *j);
// j's number, or fallback if j isn't one.
f64 json_num(const json *j, f64 fallback);
// j's number truncated to an integer, or fallback if j isn't a number or
// doesn't fit.
i64 json_int(const json *j, i64 fallback);
// True only for JSON true.
bool json_bool(const json *j);

// Appends s as a JSON string literal, quotes included.
void json_write_string(string_builder *sb, string s);
// Appends a number; NaN and infinities become null.
void json_write_number(string_builder *sb, f64 v);

#endif // JSON_H

#ifdef JSON_IMPLEMENTATION
#ifndef JSON_IMPLEMENTED
#define JSON_IMPLEMENTED

#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JSON_MAX_DEPTH 64

/* Writer */

void json_write_string(string_builder *sb, string s) {
   sb_push(sb, '"');
   usize run = 0; // start of the bytes not yet copied
   for (usize i = 0; i < s.len; i++) {
      unsigned char c = (unsigned char)s.data[i];
      const char *esc = NULL;
      char u[8];
      switch (c) {
      case '"': esc = "\\\""; break;
      case '\\': esc = "\\\\"; break;
      case '\b': esc = "\\b"; break;
      case '\f': esc = "\\f"; break;
      case '\n': esc = "\\n"; break;
      case '\r': esc = "\\r"; break;
      case '\t': esc = "\\t"; break;
      default:
         if (c < 0x20) {
            snprintf(u, sizeof(u), "\\u%04x", c);
            esc = u;
         }
      }
      if (esc) {
         sb_append_from_bytes(sb, s.data + run, i - run);
         sb_append_from(sb, esc);
         run = i + 1;
      }
   }
   sb_append_from_bytes(sb, s.data + run, s.len - run);
   sb_push(sb, '"');
}

// The C locale's decimal point, which strtod and printf use.
static char json_decimal_point_(void) {
   const char *dp = localeconv()->decimal_point;
   return dp && dp[0] ? dp[0] : '.';
}

void json_write_number(string_builder *sb, f64 v) {
   if (isnan(v) || isinf(v)) {
      sb_append(sb, S("null"));
      return;
   }
   char tmp[32];
   // Integers print as integers; others with enough digits to round-trip.
   if (v == floor(v) && fabs(v) < 1e15)
      snprintf(tmp, sizeof(tmp), "%.0f", v);
   else
      snprintf(tmp, sizeof(tmp), "%.17g", v);
   char dp = json_decimal_point_();
   if (dp != '.')
      for (char *p = tmp; *p; p++)
         if (*p == dp)
            *p = '.';
   sb_append_from(sb, tmp);
}

/* Parser. Everything goes in the arena, so a failure part-way just
 * returns: the caller's arena (or its arena_temp_end) reclaims it. */

typedef struct {
   arena *a;
   const char *p, *end;
   int depth;
} json_parser_;

typedef LIST(json) json_list_;
typedef LIST(string) json_key_list_;

static void json_skip_space_(json_parser_ *ps) {
   while (ps->p < ps->end && (*ps->p == ' ' || *ps->p == '\t' ||
                              *ps->p == '\n' || *ps->p == '\r'))
      ps->p++;
}

static bool json_literal_(json_parser_ *ps, string word) {
   if ((usize)(ps->end - ps->p) < word.len ||
       memcmp(ps->p, word.data, word.len) != 0)
      return false;
   ps->p += word.len;
   return true;
}

static int json_hex4_(const char *p) {
   int v = 0;
   for (int i = 0; i < 4; i++) {
      char c = p[i];
      int d = c >= '0' && c <= '9'   ? c - '0'
              : c >= 'a' && c <= 'f' ? c - 'a' + 10
              : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                     : -1;
      if (d < 0)
         return -1;
      v = v * 16 + d;
   }
   return v;
}

// At the opening quote. Decodes into a string in the arena.
static bool json_parse_string_(json_parser_ *ps, string *out) {
   ps->p++;
   string_builder sb = sb_init(ps->a);
   while (ps->p < ps->end && *ps->p != '"') {
      unsigned char c = (unsigned char)*ps->p;
      if (c < 0x20)
         return false;
      if (c != '\\') {
         // Copy the run up to the next quote or escape in one go.
         const char *run = ps->p;
         while (ps->p < ps->end && *ps->p != '"' && *ps->p != '\\' &&
                (unsigned char)*ps->p >= 0x20)
            ps->p++;
         sb_append_from_bytes(&sb, run, (usize)(ps->p - run));
         continue;
      }
      if (ps->end - ps->p < 2)
         return false;
      char e = ps->p[1];
      ps->p += 2;
      switch (e) {
      case '"':
      case '\\':
      case '/': sb_push(&sb, e); break;
      case 'b': sb_push(&sb, '\b'); break;
      case 'f': sb_push(&sb, '\f'); break;
      case 'n': sb_push(&sb, '\n'); break;
      case 'r': sb_push(&sb, '\r'); break;
      case 't': sb_push(&sb, '\t'); break;
      case 'u': {
         if (ps->end - ps->p < 4)
            return false;
         int cp = json_hex4_(ps->p);
         if (cp < 0)
            return false;
         ps->p += 4;
         if (cp >= 0xD800 && cp <= 0xDBFF && ps->end - ps->p >= 6 &&
             ps->p[0] == '\\' && ps->p[1] == 'u') {
            int lo = json_hex4_(ps->p + 2);
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
               cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
               ps->p += 6;
            }
         }
         sb_push_rune(&sb, (rune)cp); // a lone surrogate becomes U+FFFD
         break;
      }
      default:
         return false;
      }
   }
   if (ps->p >= ps->end)
      return false;
   ps->p++;
   *out = sb_string(&sb);
   return true;
}

static bool json_parse_number_(json_parser_ *ps, f64 *out) {
   const char *start = ps->p;
   if (ps->p < ps->end && *ps->p == '-')
      ps->p++;
   if (ps->p >= ps->end || !(*ps->p >= '0' && *ps->p <= '9'))
      return false;
   while (ps->p < ps->end &&
          ((*ps->p >= '0' && *ps->p <= '9') || *ps->p == '.' ||
           *ps->p == 'e' || *ps->p == 'E' || *ps->p == '+' || *ps->p == '-'))
      ps->p++;
   char buf[64];
   usize n = (usize)(ps->p - start);
   if (n >= sizeof(buf))
      return false;
   memcpy(buf, start, n);
   buf[n] = '\0';
   char dp = json_decimal_point_();
   if (dp != '.') {
      char *dot = strchr(buf, '.');
      if (dot)
         *dot = dp;
   }
   char *end;
   *out = strtod(buf, &end);
   return end == buf + n;
}

static bool json_parse_value_(json_parser_ *ps, json *out);

static bool json_parse_array_(json_parser_ *ps, json *out) {
   ps->p++;
   json_list_ items = list_init(ps->a);
   json_skip_space_(ps);
   if (ps->p < ps->end && *ps->p == ']') {
      ps->p++;
   } else {
      for (;;) {
         json item;
         if (!json_parse_value_(ps, &item))
            return false;
         list_append(&items, item);
         json_skip_space_(ps);
         if (ps->p < ps->end && *ps->p == ',') {
            ps->p++;
            continue;
         }
         if (ps->p < ps->end && *ps->p == ']') {
            ps->p++;
            break;
         }
         return false;
      }
   }
   out->type = JSON_ARRAY;
   out->items = items.items;
   out->len = items.len;
   return true;
}

static bool json_parse_object_(json_parser_ *ps, json *out) {
   ps->p++;
   json_list_ values = list_init(ps->a);
   json_key_list_ keys = list_init(ps->a);
   json_skip_space_(ps);
   if (ps->p < ps->end && *ps->p == '}') {
      ps->p++;
   } else {
      for (;;) {
         json_skip_space_(ps);
         string key;
         if (ps->p >= ps->end || *ps->p != '"' ||
             !json_parse_string_(ps, &key))
            return false;
         json_skip_space_(ps);
         if (ps->p >= ps->end || *ps->p != ':')
            return false;
         ps->p++;
         json value;
         if (!json_parse_value_(ps, &value))
            return false;
         list_append(&keys, key);
         list_append(&values, value);
         json_skip_space_(ps);
         if (ps->p < ps->end && *ps->p == ',') {
            ps->p++;
            continue;
         }
         if (ps->p < ps->end && *ps->p == '}') {
            ps->p++;
            break;
         }
         return false;
      }
   }
   out->type = JSON_OBJECT;
   out->items = values.items;
   out->keys = keys.items;
   out->len = values.len;
   return true;
}

static bool json_parse_value_(json_parser_ *ps, json *out) {
   memset(out, 0, sizeof(*out));
   json_skip_space_(ps);
   if (ps->p >= ps->end)
      return false;
   switch (*ps->p) {
   case '{':
   case '[': {
      if (++ps->depth > JSON_MAX_DEPTH)
         return false;
      bool ok = *ps->p == '{' ? json_parse_object_(ps, out)
                              : json_parse_array_(ps, out);
      ps->depth--;
      return ok;
   }
   case '"':
      out->type = JSON_STRING;
      return json_parse_string_(ps, &out->str);
   case 't':
      out->type = JSON_BOOL;
      out->boolean = true;
      return json_literal_(ps, S("true"));
   case 'f':
      out->type = JSON_BOOL;
      return json_literal_(ps, S("false"));
   case 'n':
      out->type = JSON_NULL;
      return json_literal_(ps, S("null"));
   default:
      out->type = JSON_NUMBER;
      return json_parse_number_(ps, &out->number);
   }
}

json *json_parse(arena *a, string text) {
   if (!text.data)
      return NULL;
   json_parser_ ps = {a, text.data, text.data + text.len, 0};
   json *root = arena_alloc(a, sizeof(*root));
   if (!json_parse_value_(&ps, root))
      return NULL;
   json_skip_space_(&ps);
   return ps.p == ps.end ? root : NULL;
}

/* Lookups */

json *json_get(json *j, string key) {
   if (!j || j->type != JSON_OBJECT)
      return NULL;
   for (usize i = 0; i < j->len; i++)
      if (string_eq(j->keys[i], key))
         return &j->items[i];
   return NULL;
}

json *json_at(json *j, usize i) {
   if (!j || j->type != JSON_ARRAY || i >= j->len)
      return NULL;
   return &j->items[i];
}

string json_str(const json *j) {
   return j && j->type == JSON_STRING ? j->str : S("");
}

f64 json_num(const json *j, f64 fallback) {
   return j && j->type == JSON_NUMBER ? j->number : fallback;
}

i64 json_int(const json *j, i64 fallback) {
   if (!j || j->type != JSON_NUMBER || isnan(j->number) ||
       j->number >= 9223372036854775807.0 || j->number < -9223372036854775807.0)
      return fallback;
   return (i64)j->number;
}

bool json_bool(const json *j) {
   return j && j->type == JSON_BOOL && j->boolean;
}

#endif // JSON_IMPLEMENTED
#endif // JSON_IMPLEMENTATION
