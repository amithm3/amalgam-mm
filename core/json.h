/* Minimal JSON reader for manifests and settings: a tree of nodes, no writer. */
#pragma once
#include <stddef.h>

enum json_type { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ };

struct json {
  enum json_type type;
  char *key;              /* member name when the parent is an object */
  char *str;              /* J_STR: decoded string; J_NUM: the literal as written */
  double num;             /* J_NUM, J_BOOL (0/1) */
  struct json *child;     /* J_ARR, J_OBJ: first element */
  struct json *next;      /* next sibling */
};

/* Parses text. Returns NULL on a syntax error and writes a message with the byte offset into err. */
struct json *json_parse(const char *text, char *err, size_t errlen);
void json_free(struct json *j);

struct json *json_get(const struct json *obj, const char *key);   /* object member or NULL */
const char *json_str(const struct json *obj, const char *key);    /* string member or NULL */
int json_count(const struct json *arr);

/* building and writing (settings.json, API replies) */
struct json *json_new(enum json_type t);
struct json *json_new_str(const char *s);
struct json *json_new_num(double v);
struct json *json_set(struct json *obj, const char *key, struct json *v);   /* replaces an existing member; returns v */
struct json *json_obj(struct json *obj, const char *key);                   /* member object, created when missing */
void json_del(struct json *obj, const char *key);
char *json_dump(const struct json *j);                                      /* malloc'd text */
