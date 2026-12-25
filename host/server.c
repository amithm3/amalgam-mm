/* HTTP server and JSON API.
 *
 *   GET  /                 the UI
 *   GET  /api/state        build, features with providers and settings, plugins, sources, and any error
 *   POST /api/select       {"feature": id, "ref": "plugin/fix" | "off"}
 *   POST /api/value        {"ref": "plugin/fix/setting", "value": n}
 *   POST /api/plugin       {"id": id, "enabled": bool}
 *   POST /api/install      body: the plugin's manifest.json (the browser downloads it from a catalog or a file)
 *   POST /api/uninstall    {"id": id}
 *   POST /api/sources      {"sources": [url, ...]}   catalog URLs the Store page reads
 *
 * Every change is checked by reloading everything; a change that leaves the setup unusable is undone and
 * answered with 409 and the reason. */
#include "server.h"
#include "../core/json.h"
#include "ui_html.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_BODY (2 * 1024 * 1024)

static char *read_text(const char *path) {
  FILE *f = fopen(path, "rb"); if (!f) return NULL;
  char *b = malloc(MAX_BODY + 1); size_t n = b ? fread(b, 1, MAX_BODY, f) : 0;
  fclose(f);
  if (b) b[n] = 0;
  return b;
}
static int write_text(const char *path, const char *text) {   /* atomic: temp file, then rename */
  char tmp[1100]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
  FILE *f = fopen(tmp, "wb"); if (!f) return -1;
  size_t n = strlen(text); int bad = fwrite(text, 1, n, f) != n;
  if (fclose(f)) bad = 1;
  return bad || rename(tmp, path) ? -1 : 0;
}

int amm_server_reload(struct amm_server *s) {
  amm_free(&s->ctx);
  s->error[0] = 0; s->loaded = 0;
  char *e = s->error;
  if (amm_load_registry(&s->ctx, s->registry, e) || amm_select_build(&s->ctx, s->build ? s->build : s->ctx.builds[0].id, e) ||
      amm_load_plugins(&s->ctx, s->plugins, e)) return -1;
  s->loaded = 1;
  for (int i = 0; i < s->navoid && i < 32; i++) { s->ctx.avoid[i].start = s->avoid[i].start; s->ctx.avoid[i].end = s->avoid[i].end; }
  s->ctx.navoid = s->navoid < 32 ? s->navoid : 32;
  s->ctx.nextra = 0;
  if (s->xmem_proven && s->ctx.build->pool)    /* the host maps a near DirectMemory pool at gameplay and places overflow caves in it; count on it for fit */
    s->ctx.extra[s->ctx.nextra++] = (struct amm_region){AMM_CODE, AMM_XMEM_RVA, AMM_XMEM_RVA + s->xmem_size, NULL};
  if (amm_resolve(&s->ctx, s->settings, e) || amm_layout(&s->ctx, e)) return -1;
  return 0;
}

/* settings.json as a tree; created empty when missing */
static struct json *settings_load(struct amm_server *s) {
  char *t = read_text(s->settings); char jerr[160];
  struct json *j = t && *t ? json_parse(t, jerr, sizeof jerr) : NULL;
  free(t);
  return j && j->type == J_OBJ ? j : (json_free(j), json_new(J_OBJ));
}

/* applies a settings change: write, reload, and undo both if the result is unusable */
static int settings_change(struct amm_server *s, struct json *cfg, char *err) {
  char *old = read_text(s->settings), *text = json_dump(cfg);
  int rc = 0;
  if (!text || write_text(s->settings, text)) { snprintf(err, AMM_ERR, "cannot write %s", s->settings); rc = -1; }
  else if (amm_server_reload(s) || (s->on_change && s->on_change(s, s->error))) {
    snprintf(err, AMM_ERR, "%s", s->error);
    if (old) write_text(s->settings, old); else remove(s->settings);
    amm_server_reload(s);
    rc = -1;
  }
  free(old); free(text);
  return rc;
}

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static const char *x_plural(int n) { return n == 1 ? "it" : "them"; }
static int feature_on(const struct amm_ctx *c, const char *feature) {
  for (int i = 0; i < c->nplugins; i++) for (int k = 0; k < c->plugins[i].nfixes; k++)
    if (c->plugins[i].fixes[k].active && !strcmp(c->plugins[i].fixes[k].feature, feature)) return 1;
  return 0;
}

/* activity ring (own lock: the host adds events while a request holds g_mx) */
#define NEV 40
static pthread_mutex_t g_evmx = PTHREAD_MUTEX_INITIALIZER;
static struct { long seq; long t; int level; char text[240]; } g_ev[NEV];
static long g_evseq;
void amm_server_event(struct amm_server *s, int level, const char *text) {
  (void)s;
  pthread_mutex_lock(&g_evmx);
  int i = (int)(g_evseq % NEV);
  g_ev[i].seq = ++g_evseq; g_ev[i].t = (long)time(NULL); g_ev[i].level = level;
  snprintf(g_ev[i].text, sizeof g_ev[i].text, "%s", text);
  pthread_mutex_unlock(&g_evmx);
}
static struct json *events_json(void) {
  struct json *a = json_new(J_ARR), **tail = &a->child;
  pthread_mutex_lock(&g_evmx);
  long first = g_evseq > NEV ? g_evseq - NEV + 1 : 1;
  for (long q = first; q <= g_evseq; q++) {
    int i = (int)((q - 1) % NEV);
    struct json *o = json_new(J_OBJ);
    json_set(o, "seq", json_new_num((double)g_ev[i].seq)); json_set(o, "t", json_new_num((double)g_ev[i].t));
    json_set(o, "level", json_new_str(g_ev[i].level == AMM_EV_ERROR ? "error" : g_ev[i].level == AMM_EV_LATER ? "later" : "info"));
    json_set(o, "text", json_new_str(g_ev[i].text));
    *tail = o; tail = &o->next;
  }
  pthread_mutex_unlock(&g_evmx);
  return a;
}
void amm_server_lock(struct amm_server *s) { (void)s; pthread_mutex_lock(&g_mx); }
void amm_server_unlock(struct amm_server *s) { (void)s; pthread_mutex_unlock(&g_mx); }

/* last message about features switched off to make room (read by the API reply) */
static char g_also[300];
static int select_locked(struct amm_server *s, const char *feature, const char *ref, char *err) {
  struct json *cfg = settings_load(s);
  json_set(json_obj(cfg, "select"), feature, json_new_str(ref));
  /* a version that can't run with other features (e.g. a frame generator that applies its own close fix) turns them
   * off, and says so, instead of leaving the user with an error to work out */
  g_also[0] = 0;
  /* Turn off every feature that can't run alongside the one just selected, in BOTH directions, so the
   * UI resolves the conflict instead of leaving an error for the user: (a) features this provider
   * excludes, and (b) features whose active provider excludes this one. `excludes` is thus effectively
   * symmetric; resolve.c refuses either way, this just makes the picker clear it automatically. */
  const char *sel_label = feature;
  for (int f = 0; f < s->ctx.nfeatures; f++) if (!strcmp(s->ctx.features[f], feature)) sel_label = s->ctx.feature_labels[f];
  const char *offs[64]; int noff = 0;
  for (int i = 0; s->loaded && i < s->ctx.nplugins; i++) for (int k = 0; k < s->ctx.plugins[i].nfixes; k++) {
    const struct amm_fix *G = &s->ctx.plugins[i].fixes[k]; char r[160];
    snprintf(r, sizeof r, "%s/%s", G->plugin->id, G->id);
    int is_sel = !strcmp(r, ref);
    for (int x = 0; x < G->nexcludes; x++) {
      const char *victim = NULL;
      if (is_sel) victim = G->excludes[x];                                     /* (a) selected provider excludes it */
      else if (G->active && G->feature && !strcmp(G->excludes[x], feature))    /* (b) an active rule excludes the new feature */
        victim = G->feature;
      if (!victim || !strcmp(victim, feature)) continue;
      int dup = 0; for (int j = 0; j < noff; j++) if (!strcmp(offs[j], victim)) dup = 1;
      if (!dup && noff < (int)(sizeof offs / sizeof offs[0])) offs[noff++] = victim;
    }
  }
  size_t o = 0; int n = 0;
  for (int j = 0; j < noff; j++) {
    int was_on = feature_on(&s->ctx, offs[j]);
    const char *label = offs[j];
    for (int f = 0; f < s->ctx.nfeatures; f++) if (!strcmp(s->ctx.features[f], offs[j])) label = s->ctx.feature_labels[f];
    json_set(json_obj(cfg, "select"), offs[j], json_new_str("off"));
    if (!was_on) continue;   /* already off: nothing to tell */
    n++;
    o += (size_t)snprintf(g_also + o, o < sizeof g_also ? sizeof g_also - o : 0, "%s%s", o ? ", " : "", label);
  }
  if (o && o < sizeof g_also) snprintf(g_also + o, sizeof g_also - o, " turned off: can't run with %s, re-enable %s by hand", sel_label, x_plural(n));
  int rc = settings_change(s, cfg, err);
  json_free(cfg);
  return rc;
}
static int value_locked(struct amm_server *s, const char *ref, double v, char *err) {
  struct json *cfg = settings_load(s);
  json_set(json_obj(cfg, "values"), ref, json_new_num(v));
  int rc = settings_change(s, cfg, err);
  json_free(cfg);
  return rc;
}
int amm_server_select(struct amm_server *s, const char *feature, const char *ref, char *err) {
  pthread_mutex_lock(&g_mx); int rc = select_locked(s, feature, ref, err); pthread_mutex_unlock(&g_mx); return rc;
}
int amm_server_value(struct amm_server *s, const char *ref, long value, char *err) {
  pthread_mutex_lock(&g_mx); int rc = value_locked(s, ref, (double)value, err); pthread_mutex_unlock(&g_mx); return rc;
}

/* drops every selection and value that names a plugin (after uninstalling it) */
static void forget_plugin(struct json *cfg, const char *id) {
  size_t n = strlen(id);
  const char *maps[] = {"select", "values"};
  for (int m = 0; m < 2; m++) {
    struct json *o = json_get(cfg, maps[m]);
    for (struct json *c = o ? o->child : NULL; c;) {
      struct json *next = c->next;
      const char *ref = m == 0 ? (c->type == J_STR ? c->str : "") : c->key;
      if (ref && !strncmp(ref, id, n) && ref[n] == '/') json_del(o, c->key);
      c = next;
    }
  }
  json_del(json_get(cfg, "plugins"), id);
}

static char *state_reply(struct amm_server *s, const char *message) {
  char *state = s->loaded ? amm_state_json(&s->ctx) : strdup("null");
  struct json *cfg = settings_load(s), *src = json_get(cfg, "sources");
  char *sources = src ? json_dump(src) : strdup("[]");
  struct json *err = json_new_str(s->error), *msg = json_new_str(message ? message : "");
  char *e = json_dump(err), *m = json_dump(msg);
  size_t n = strlen(state) + strlen(sources) + strlen(e) + strlen(m) + 64;
  char *out = malloc(n);
  struct json *gm = json_new_str(s->game), *ev = events_json(); char *g = json_dump(gm), *evs = json_dump(ev);
  n += strlen(g) + strlen(evs) + 32;
  out = realloc(out, n);
  if (out) snprintf(out, n, "{\"state\":%s,\"sources\":%s,\"error\":%s,\"message\":%s,\"game\":%s,\"events\":%s}", state, sources, e, m, g, evs);
  free(state); free(sources); free(e); free(m); free(g); free(evs); json_free(err); json_free(msg); json_free(gm); json_free(ev); json_free(cfg);
  return out;
}

/* ---------- API ---------- */

static int api(struct amm_server *s, const char *method, const char *path, const char *body, char **reply) {
  char err[AMM_ERR] = "";
  if (!strcmp(method, "GET") && !strcmp(path, "/api/state")) { *reply = state_reply(s, NULL); return 200; }
  if (strcmp(method, "POST")) return 405;

  if (!strcmp(path, "/api/install")) {
    char id[80]; int was_ok = s->loaded && !s->error[0];
    if (amm_lib_install(s->plugins, body, id, sizeof id, err)) goto fail;
    /* undo when the manifest is broken, or when it breaks a setup that worked (e.g. its defaults conflict) */
    if (amm_server_reload(s) && (!s->loaded || was_ok)) {
      snprintf(err, sizeof err, "%s", s->error);
      amm_lib_restore(s->plugins, id); amm_server_reload(s);
      goto fail;
    }
    amm_lib_commit(s->plugins, id);
    char m[160]; snprintf(m, sizeof m, "Installed %s", id);
    *reply = state_reply(s, m); return 200;
  }

  char jerr[160]; struct json *req = json_parse(body ? body : "", jerr, sizeof jerr);
  if (!req || req->type != J_OBJ) { json_free(req); snprintf(err, sizeof err, "request body: %s", req ? "expected an object" : jerr); goto fail; }
  struct json *cfg = settings_load(s);
  int rc = -1; char m[200] = "";

  if (!strcmp(path, "/api/select")) {
    const char *f = json_str(req, "feature"), *ref = json_str(req, "ref");
    if (!f || !ref) snprintf(err, sizeof err, "need feature and ref");
    else { rc = select_locked(s, f, ref, err); if (g_also[0]) snprintf(m, sizeof m, "%s", g_also); else snprintf(m, sizeof m, "%s: %s", f, ref); }
  } else if (!strcmp(path, "/api/value")) {
    const char *ref = json_str(req, "ref"); struct json *v = json_get(req, "value");
    if (!ref || !v || (v->type != J_NUM && v->type != J_BOOL)) snprintf(err, sizeof err, "need ref and a numeric value");
    else { rc = value_locked(s, ref, v->num, err); snprintf(m, sizeof m, "%s = %g", ref, v->num); }
  } else if (!strcmp(path, "/api/plugin")) {
    const char *id = json_str(req, "id"); struct json *en = json_get(req, "enabled");
    if (!id || !en || en->type != J_BOOL) snprintf(err, sizeof err, "need id and enabled");
    else {
      struct json *p = json_obj(json_obj(cfg, "plugins"), id);
      if (en->num) json_del(json_get(cfg, "plugins"), id);
      else { struct json *b = json_new(J_BOOL); b->num = 0; json_set(p, "enabled", b); }
      rc = settings_change(s, cfg, err); snprintf(m, sizeof m, "%s %s", id, en->num ? "enabled" : "disabled");
    }
  } else if (!strcmp(path, "/api/uninstall")) {
    const char *id = json_str(req, "id");
    if (!id) snprintf(err, sizeof err, "need id");
    else if (!amm_lib_uninstall(s->plugins, id, err)) {
      char *old = read_text(s->settings);
      forget_plugin(cfg, id);
      char *text = json_dump(cfg);
      write_text(s->settings, text); free(text);
      if (amm_server_reload(s) && !s->loaded) {   /* cannot happen for a removal, but never leave a broken library */
        snprintf(err, sizeof err, "%s", s->error);
        amm_lib_restore(s->plugins, id); if (old) write_text(s->settings, old); amm_server_reload(s);
      } else { amm_lib_commit(s->plugins, id); rc = 0; snprintf(m, sizeof m, "Uninstalled %s", id); }
      free(old);
    }
  } else if (!strcmp(path, "/api/sources")) {
    struct json *list = json_get(req, "sources");
    if (!list || list->type != J_ARR) snprintf(err, sizeof err, "need sources: [urls]");
    else {
      struct json *copy = json_new(J_ARR), **tail = &copy->child;
      for (struct json *u = list->child; u; u = u->next)
        if (u->type == J_STR && !strncmp(u->str, "https://", 8)) { *tail = json_new_str(u->str); tail = &(*tail)->next; }
      json_set(cfg, "sources", copy);
      char *text = json_dump(cfg);
      rc = write_text(s->settings, text) ? (snprintf(err, sizeof err, "cannot write settings"), -1) : 0;
      free(text); snprintf(m, sizeof m, "Sources saved");
    }
  } else { json_free(req); json_free(cfg); return 404; }
  json_free(req); json_free(cfg);
  if (rc) goto fail;
  *reply = state_reply(s, m);
  return 200;
fail:;
  struct json *e = json_new_str(err); char *t = json_dump(e); json_free(e);
  size_t n = strlen(t) + 16; *reply = malloc(n);
  if (*reply) snprintf(*reply, n, "{\"error\":%s}", t);
  free(t);
  return 409;
}

/* ---------- HTTP ---------- */

static void send_all(int fd, const char *b, size_t n) {
  while (n) { ssize_t w = send(fd, b, n, 0); if (w <= 0) return; b += w; n -= (size_t)w; }
}
static void respond(int fd, int code, const char *type, const char *body, size_t n) {
  const char *text = code == 200 ? "OK" : code == 404 ? "Not Found" : code == 405 ? "Method Not Allowed" :
                     code == 409 ? "Conflict" : code == 413 ? "Payload Too Large" : "Bad Request";
  char h[256];
  int hl = snprintf(h, sizeof h, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n",
                    code, text, type, n);
  send_all(fd, h, (size_t)hl);
  send_all(fd, body, n);
}

static void handle(struct amm_server *s, int fd) {
  char *buf = malloc(MAX_BODY + 8192); size_t n = 0; char *hend = NULL;
  if (!buf) return;
  while (n < 8192 && !hend) {
    ssize_t r = recv(fd, buf + n, 8192 - n, 0);
    if (r <= 0) { free(buf); return; }
    n += (size_t)r; buf[n] = 0; hend = strstr(buf, "\r\n\r\n");
  }
  if (!hend) { respond(fd, 400, "text/plain", "bad request", 11); free(buf); return; }
  char method[8] = "", path[256] = "";
  sscanf(buf, "%7s %255s", method, path);
  char *q = strchr(path, '?'); if (q) *q = 0;
  size_t len = 0;
  for (char *l = strstr(buf, "\r\n"); l && l < hend; l = strstr(l + 2, "\r\n")) {   /* header names ignore case */
    const char *k = "content-length:"; size_t i = 0;
    while (k[i] && l[2 + i] && (l[2 + i] | 0x20) == k[i]) i++;
    if (!k[i]) { len = strtoul(l + 2 + i, NULL, 10); break; }
  }
  if (len > MAX_BODY) { respond(fd, 413, "text/plain", "too large", 9); free(buf); return; }
  char *body = hend + 4; size_t have = n - (size_t)(body - buf);
  while (have < len) {
    ssize_t r = recv(fd, body + have, len - have, 0);
    if (r <= 0) break;
    have += (size_t)r;
  }
  body[have < len ? have : len] = 0;

  if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html")))
    respond(fd, 200, "text/html; charset=utf-8", (const char *)UI_HTML, sizeof UI_HTML - 1);
  else if (!strncmp(path, "/api/", 5)) {
    char *reply = NULL;
    pthread_mutex_lock(&g_mx);
    int code = api(s, method, path, body, &reply);
    pthread_mutex_unlock(&g_mx);
    if (reply) respond(fd, code, "application/json", reply, strlen(reply));
    else respond(fd, code, "text/plain", "", 0);
    free(reply);
  } else respond(fd, 404, "text/plain", "not found", 9);
  free(buf);
}

int amm_server_run(struct amm_server *s, int port, int bind_any) {
  signal(SIGPIPE, SIG_IGN);
  int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
  if (fd < 0) return -1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in a; memset(&a, 0, sizeof a);
  a.sin_family = AF_INET; a.sin_port = htons((unsigned short)port);
  a.sin_addr.s_addr = htonl(bind_any ? INADDR_ANY : INADDR_LOOPBACK);
  if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 8)) { close(fd); return -1; }
  for (;;) {
    int c = accept(fd, NULL, NULL);
    if (c < 0) continue;
    handle(s, c);
    close(c);
  }
}
