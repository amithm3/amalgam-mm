#include "json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct jp { const char *s, *start; char *err; size_t errlen; int failed; };

static void fail(struct jp *p, const char *what) {
  if (!p->failed) snprintf(p->err, p->errlen, "JSON: %s at byte %ld", what, (long)(p->s - p->start));
  p->failed = 1;
}
static void ws(struct jp *p) { while (*p->s == ' ' || *p->s == '\t' || *p->s == '\n' || *p->s == '\r') p->s++; }
static struct json *node(enum json_type t) { struct json *j = calloc(1, sizeof *j); if (j) j->type = t; return j; }

static char *string(struct jp *p) {
  if (*p->s != '"') { fail(p, "expected a string"); return NULL; }
  p->s++;
  size_t cap = 32, n = 0; char *out = malloc(cap);
  if (!out) { fail(p, "out of memory"); return NULL; }
  for (;;) {
    char c = *p->s++;
    if (!c) { free(out); fail(p, "unterminated string"); return NULL; }
    if (c == '"') break;
    if (c == '\\') {
      char e = *p->s++;
      switch (e) {
      case '"': case '\\': case '/': c = e; break;
      case 'n': c = '\n'; break; case 't': c = '\t'; break; case 'r': c = '\r'; break;
      case 'b': c = '\b'; break; case 'f': c = '\f'; break;
      case 'u': {   /* \uXXXX: encode as UTF-8 (BMP only) */
        unsigned v = 0;
        for (int i = 0; i < 4; i++) {
          char h = *p->s++; v <<= 4;
          if (h >= '0' && h <= '9') v |= (unsigned)(h - '0');
          else if (h >= 'a' && h <= 'f') v |= (unsigned)(h - 'a' + 10);
          else if (h >= 'A' && h <= 'F') v |= (unsigned)(h - 'A' + 10);
          else { free(out); fail(p, "bad \\u escape"); return NULL; }
        }
        char u[3]; int k;
        if (v < 0x80) { u[0] = (char)v; k = 1; }
        else if (v < 0x800) { u[0] = (char)(0xc0 | v >> 6); u[1] = (char)(0x80 | (v & 0x3f)); k = 2; }
        else { u[0] = (char)(0xe0 | v >> 12); u[1] = (char)(0x80 | ((v >> 6) & 0x3f)); u[2] = (char)(0x80 | (v & 0x3f)); k = 3; }
        for (int i = 0; i < k; i++) {
          if (n + 2 > cap) { cap *= 2; char *r = realloc(out, cap); if (!r) { free(out); fail(p, "out of memory"); return NULL; } out = r; }
          out[n++] = u[i];
        }
        continue;
      }
      default: free(out); fail(p, "bad escape"); return NULL;
      }
    }
    if (n + 2 > cap) { cap *= 2; char *r = realloc(out, cap); if (!r) { free(out); fail(p, "out of memory"); return NULL; } out = r; }
    out[n++] = c;
  }
  out[n] = 0;
  return out;
}

static struct json *value(struct jp *p, int depth);

static struct json *container(struct jp *p, int depth, int obj) {
  struct json *j = node(obj ? J_OBJ : J_ARR), **tail = &j->child;
  if (!j) { fail(p, "out of memory"); return NULL; }
  p->s++; ws(p);
  if (*p->s == (obj ? '}' : ']')) { p->s++; return j; }
  for (;;) {
    char *key = NULL;
    if (obj) {
      ws(p); key = string(p); if (!key) { json_free(j); return NULL; }
      ws(p); if (*p->s != ':') { free(key); json_free(j); fail(p, "expected ':'"); return NULL; }
      p->s++;
    }
    struct json *v = value(p, depth + 1);
    if (!v) { free(key); json_free(j); return NULL; }
    v->key = key; *tail = v; tail = &v->next;
    ws(p);
    if (*p->s == ',') { p->s++; continue; }
    if (*p->s == (obj ? '}' : ']')) { p->s++; return j; }
    json_free(j); fail(p, obj ? "expected ',' or '}'" : "expected ',' or ']'"); return NULL;
  }
}

static struct json *value(struct jp *p, int depth) {
  if (depth > 64) { fail(p, "nesting too deep"); return NULL; }
  ws(p);
  const char *s = p->s;
  if (*s == '{' || *s == '[') return container(p, depth, *s == '{');
  if (*s == '"') { char *t = string(p); if (!t) return NULL; struct json *j = node(J_STR); if (!j) { free(t); fail(p, "out of memory"); return NULL; } j->str = t; return j; }
  if (!strncmp(s, "true", 4) || !strncmp(s, "false", 5)) { struct json *j = node(J_BOOL); if (!j) return NULL; j->num = *s == 't'; p->s += *s == 't' ? 4 : 5; return j; }
  if (!strncmp(s, "null", 4)) { p->s += 4; return node(J_NULL); }
  if (*s == '-' || (*s >= '0' && *s <= '9')) {
    char *end; double v = strtod(s, &end);
    if (end == s) { fail(p, "bad number"); return NULL; }
    struct json *j = node(J_NUM); if (!j) return NULL;
    j->num = v; j->str = strndup(s, (size_t)(end - s)); p->s = end; return j;
  }
  fail(p, "unexpected character");
  return NULL;
}

struct json *json_parse(const char *text, char *err, size_t errlen) {
  struct jp p = {text, text, err, errlen, 0};
  struct json *j = value(&p, 0);
  if (!j) return NULL;
  ws(&p);
  if (*p.s) { json_free(j); fail(&p, "trailing characters"); return NULL; }
  return j;
}

void json_free(struct json *j) {
  while (j) {
    struct json *n = j->next;
    json_free(j->child); free(j->key); free(j->str); free(j);
    j = n;
  }
}

struct json *json_get(const struct json *obj, const char *key) {
  if (!obj || obj->type != J_OBJ) return NULL;
  for (struct json *c = obj->child; c; c = c->next) if (c->key && !strcmp(c->key, key)) return c;
  return NULL;
}
const char *json_str(const struct json *obj, const char *key) {
  struct json *v = json_get(obj, key);
  return v && v->type == J_STR ? v->str : NULL;
}
int json_count(const struct json *arr) {
  int n = 0;
  if (arr && (arr->type == J_ARR || arr->type == J_OBJ)) for (struct json *c = arr->child; c; c = c->next) n++;
  return n;
}

struct json *json_new(enum json_type t) { return node(t); }
struct json *json_new_str(const char *s) { struct json *j = node(J_STR); if (j) j->str = strdup(s ? s : ""); return j; }
struct json *json_new_num(double v) {
  struct json *j = node(J_NUM); char b[32];
  if (j) { j->num = v; snprintf(b, sizeof b, "%.15g", v); j->str = strdup(b); }
  return j;
}
void json_del(struct json *obj, const char *key) {
  if (!obj || obj->type != J_OBJ) return;
  for (struct json **p = &obj->child; *p; p = &(*p)->next)
    if ((*p)->key && !strcmp((*p)->key, key)) { struct json *d = *p; *p = d->next; d->next = NULL; json_free(d); return; }
}
struct json *json_set(struct json *obj, const char *key, struct json *v) {
  if (!obj || obj->type != J_OBJ || !v) { json_free(v); return NULL; }
  json_del(obj, key);
  v->key = strdup(key);
  struct json **p = &obj->child; while (*p) p = &(*p)->next;
  *p = v;
  return v;
}
struct json *json_obj(struct json *obj, const char *key) {
  struct json *o = json_get(obj, key);
  return o && o->type == J_OBJ ? o : json_set(obj, key, node(J_OBJ));
}

struct sb { char *b; size_t n, cap; };
static void sb_put(struct sb *s, const char *t, size_t n) {
  if (s->n + n + 1 > s->cap) { size_t c = s->cap ? s->cap : 256; while (s->n + n + 1 > c) c *= 2; char *r = realloc(s->b, c); if (!r) return; s->b = r; s->cap = c; }
  memcpy(s->b + s->n, t, n); s->n += n; s->b[s->n] = 0;
}
static void sb_str(struct sb *s, const char *t) {
  sb_put(s, "\"", 1);
  for (; *t; t++) {
    char e[8];
    if (*t == '"' || *t == '\\') { e[0] = '\\'; e[1] = *t; sb_put(s, e, 2); }
    else if ((unsigned char)*t < 0x20) { snprintf(e, sizeof e, "\\u%04x", (unsigned char)*t); sb_put(s, e, 6); }
    else sb_put(s, t, 1);
  }
  sb_put(s, "\"", 1);
}
static void dump(struct sb *s, const struct json *j) {
  switch (j->type) {
  case J_NULL: sb_put(s, "null", 4); break;
  case J_BOOL: if (j->num) sb_put(s, "true", 4); else sb_put(s, "false", 5); break;
  case J_NUM: { char b[32]; snprintf(b, sizeof b, "%.15g", j->num); sb_put(s, b, strlen(b)); break; }
  case J_STR: sb_str(s, j->str ? j->str : ""); break;
  case J_ARR: case J_OBJ:
    sb_put(s, j->type == J_ARR ? "[" : "{", 1);
    for (struct json *c = j->child; c; c = c->next) {
      if (c != j->child) sb_put(s, ",", 1);
      if (j->type == J_OBJ) { sb_str(s, c->key ? c->key : ""); sb_put(s, ":", 1); }
      dump(s, c);
    }
    sb_put(s, j->type == J_ARR ? "]" : "}", 1);
  }
}
char *json_dump(const struct json *j) {
  struct sb s = {0};
  sb_put(&s, "", 0);
  if (j) dump(&s, j);
  return s.b;
}
