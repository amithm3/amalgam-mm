/* Loading: the registry (builds, features) and plugin manifests, with every field checked. */
#include "amm.h"
#include "json.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define E(...) (snprintf(err, AMM_ERR, __VA_ARGS__), -1)

static char *xstrdup(const char *s) { return s ? strdup(s) : NULL; }

static char *read_file(const char *path) {
  FILE *f = fopen(path, "rb"); if (!f) return NULL;
  if (fseek(f, 0, SEEK_END)) { fclose(f); return NULL; }
  long n = ftell(f); if (n < 0 || n > 16 * 1024 * 1024) { fclose(f); return NULL; }
  rewind(f);
  char *b = malloc((size_t)n + 1);
  if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
  if (b) b[n] = 0;
  fclose(f);
  return b;
}
static struct json *load_json(const char *path, char *err) {
  char *t = read_file(path);
  if (!t) { snprintf(err, AMM_ERR, "%s: cannot read", path); return NULL; }
  char jerr[160]; struct json *j = json_parse(t, jerr, sizeof jerr);
  free(t);
  if (!j) snprintf(err, AMM_ERR, "%s: %s", path, jerr);
  return j;
}

int amm_hex(const char *h, uint8_t *out, size_t max) {   /* plain hex (spaces allowed); returns byte count or -1 */
  size_t n = 0; int half = -1;
  for (; *h; h++) {
    int v;
    if (*h == ' ') continue;
    if (*h >= '0' && *h <= '9') v = *h - '0';
    else if (*h >= 'a' && *h <= 'f') v = *h - 'a' + 10;
    else if (*h >= 'A' && *h <= 'F') v = *h - 'A' + 10;
    else return -1;
    if (half < 0) half = v;
    else { if (n >= max) return -1; out[n++] = (uint8_t)(half << 4 | v); half = -1; }
  }
  return half < 0 ? (int)n : -1;
}
static int u64(const struct json *j, uint64_t *v) {   /* "0x..." string or number */
  if (!j) return -1;
  if (j->type == J_NUM) { if (j->num < 0) return -1; *v = (uint64_t)j->num; return 0; }
  if (j->type != J_STR) return -1;
  char *end; unsigned long long x = strtoull(j->str, &end, 0);
  if (end == j->str || *end) return -1;
  *v = x; return 0;
}
static int kind_of(const char *s, enum amm_kind *k) {
  if (!s) return -1;
  if (!strcmp(s, "code")) *k = AMM_CODE; else if (!strcmp(s, "rodata")) *k = AMM_RODATA;
  else if (!strcmp(s, "data")) *k = AMM_DATA; else return -1;
  return 0;
}
static int apply_of(const char *s, enum amm_apply *a) {
  if (!s) { *a = AMM_LAUNCH; return 0; }
  if (!strcmp(s, "live")) *a = AMM_LIVE; else if (!strcmp(s, "paused")) *a = AMM_PAUSED;
  else if (!strcmp(s, "launch")) *a = AMM_LAUNCH; else return -1;
  return 0;
}
const char *amm_kind_name(enum amm_kind k) { return k == AMM_CODE ? "code" : k == AMM_RODATA ? "rodata" : "data"; }
const char *amm_apply_name(enum amm_apply a) { return a == AMM_LIVE ? "live" : a == AMM_PAUSED ? "paused" : "launch"; }

static char **strings(const struct json *arr, int *n) {
  *n = json_count(arr);
  if (!*n) return NULL;
  char **v = calloc((size_t)*n, sizeof *v); int i = 0;
  for (struct json *c = arr->child; c; c = c->next) v[i++] = xstrdup(c->type == J_STR ? c->str : "");
  return v;
}
static int ident_ok(const char *s) {   /* ids: lowercase letters, digits, '.', '-', '_' */
  if (!s || !*s || strlen(s) > 64) return 0;
  for (; *s; s++) if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '.' || *s == '-' || *s == '_')) return 0;
  return 1;
}

/* ---------- registry ---------- */

int amm_load_registry(struct amm_ctx *c, const char *dir, char *err) {
  char path[1024];
  snprintf(path, sizeof path, "%s/builds.json", dir);
  struct json *j = load_json(path, err); if (!j) return -1;
  struct json *bs = json_get(j, "builds");
  c->nbuilds = json_count(bs);
  if (!c->nbuilds) { json_free(j); return E("%s: no builds", path); }
  c->builds = calloc((size_t)c->nbuilds, sizeof *c->builds);
  int i = 0;
  for (struct json *b = bs->child; b; b = b->next, i++) {
    struct amm_build *B = &c->builds[i];
    B->id = xstrdup(json_str(b, "id")); B->title = xstrdup(json_str(b, "title"));
    if (!B->id) { json_free(j); return E("%s: build %d has no id", path, i); }
    struct json *fp = json_get(b, "fingerprint");
    B->nfp = json_count(fp);
    if (B->nfp < 2) { json_free(j); return E("%s: build %s needs at least 2 fingerprint sites", path, B->id); }
    B->fp = calloc((size_t)B->nfp, sizeof *B->fp);
    int k = 0;
    for (struct json *s = fp->child; s; s = s->next, k++) {
      uint8_t buf[64]; const char *h = json_str(s, "bytes"); int n = h ? amm_hex(h, buf, sizeof buf) : -1;
      if (u64(json_get(s, "rva"), &B->fp[k].rva) || n < 4) { json_free(j); return E("%s: build %s fingerprint %d invalid", path, B->id, k); }
      B->fp[k].len = (size_t)n; B->fp[k].bytes = malloc((size_t)n); memcpy(B->fp[k].bytes, buf, (size_t)n);
    }
    struct json *rs = json_get(b, "regions");
    B->nregions = json_count(rs);
    B->regions = calloc((size_t)(B->nregions ? B->nregions : 1), sizeof *B->regions);
    struct json *pool = json_get(b, "pool"); B->pool = pool && pool->type == J_BOOL && pool->num != 0;
    k = 0;
    if (rs) for (struct json *r = rs->child; r; r = r->next, k++) {
      struct amm_region *R = &B->regions[k];
      if (kind_of(json_str(r, "kind"), &R->kind) || u64(json_get(r, "start"), &R->start) || u64(json_get(r, "end"), &R->end) || R->end <= R->start) {
        json_free(j); return E("%s: build %s region %d invalid", path, B->id, k);
      }
      R->note = xstrdup(json_str(r, "note"));
    }
  }
  json_free(j);

  snprintf(path, sizeof path, "%s/features.json", dir);
  j = load_json(path, err); if (!j) return -1;
  struct json *fs = json_get(j, "features");
  c->nfeatures = json_count(fs);
  c->features = calloc((size_t)(c->nfeatures ? c->nfeatures : 1), sizeof *c->features);
  c->feature_labels = calloc((size_t)(c->nfeatures ? c->nfeatures : 1), sizeof *c->feature_labels);
  c->feature_cats = calloc((size_t)(c->nfeatures ? c->nfeatures : 1), sizeof *c->feature_cats);
  i = 0;
  if (fs) for (struct json *f = fs->child; f; f = f->next, i++) {
    const char *id = json_str(f, "id");
    if (!ident_ok(id)) { json_free(j); return E("%s: feature %d has an invalid id", path, i); }
    c->features[i] = xstrdup(id);
    c->feature_labels[i] = xstrdup(json_str(f, "label") ? json_str(f, "label") : id);
    c->feature_cats[i] = xstrdup(json_str(f, "category") ? json_str(f, "category") : "Other");
  }
  json_free(j);
  return 0;
}

static int known_feature(const struct amm_ctx *c, const char *id) {
  for (int i = 0; i < c->nfeatures; i++) if (!strcmp(c->features[i], id)) return 1;
  return 0;
}

/* ---------- plugins ---------- */

static int load_setting(struct amm_setting *S, const struct json *s, const char *where, char *err) {
  S->id = xstrdup(json_str(s, "id")); S->label = xstrdup(json_str(s, "label")); S->desc = xstrdup(json_str(s, "description"));
  if (!ident_ok(S->id) || !S->label) return E("%s: setting needs an id and a label", where);
  const char *t = json_str(s, "type");
  if (!t || !strcmp(t, "bool")) { S->type = AMM_BOOL; S->min = 0; S->max = 1; }
  else if (!strcmp(t, "choice")) {
    S->type = AMM_CHOICE;
    struct json *v = json_get(s, "values"); S->nvalues = json_count(v);
    if (S->nvalues < 2) return E("%s: setting %s: a choice needs 2 or more values", where, S->id);
    S->values = calloc((size_t)S->nvalues, sizeof *S->values);
    int i = 0; for (struct json *x = v->child; x; x = x->next) S->values[i++] = (long)x->num;
    struct json *nm = json_get(s, "names");
    if (nm) { int n; S->names = strings(nm, &n); if (n != S->nvalues) return E("%s: setting %s: names and values differ in count", where, S->id); }
  } else if (!strcmp(t, "range")) {
    S->type = AMM_RANGE;
    struct json *lo = json_get(s, "min"), *hi = json_get(s, "max");
    if (!lo || !hi || lo->num > hi->num) return E("%s: setting %s: a range needs min <= max", where, S->id);
    S->min = (long)lo->num; S->max = (long)hi->num;
  } else return E("%s: setting %s: unknown type %s", where, S->id, t);
  struct json *d = json_get(s, "default");
  S->def = d ? (long)d->num : S->type == AMM_CHOICE ? S->values[0] : S->min;
  S->value = S->def;
  if (apply_of(json_str(s, "apply"), &S->apply)) return E("%s: setting %s: bad apply", where, S->id);
  struct json *dl = json_get(s, "deliver");
  if (dl) { S->slot = xstrdup(json_str(dl, "slot")); S->service_key = xstrdup(json_str(dl, "service")); }
  return 0;
}

static int load_fix(struct amm_ctx *c, struct amm_plugin *P, struct amm_fix *F, const struct json *f, const char *mpath, char *err) {
  F->plugin = P;
  F->id = xstrdup(json_str(f, "id")); F->feature = xstrdup(json_str(f, "feature"));
  F->label = xstrdup(json_str(f, "label")); F->desc = xstrdup(json_str(f, "description"));
  F->author = xstrdup(json_str(f, "author"));
  char where[512]; snprintf(where, sizeof where, "%s: fix %s", mpath, F->id ? F->id : "?");
  if (!ident_ok(F->id)) return E("%s: invalid fix id", mpath);
  if (!F->feature || !known_feature(c, F->feature)) return E("%s: feature \"%s\" is not in registry/features.json", where, F->feature ? F->feature : "");
  if (!F->label) return E("%s: needs a label", where);
  if (apply_of(json_str(f, "apply"), &F->apply)) return E("%s: apply must be live, paused or launch", where);
  struct json *d = json_get(f, "default"); F->def = d && d->num != 0;

  /* "builds": {"<build>": {patches, memory, claims, service}} replaces the fix's own bytes for that build. Without an
   * entry the fix's own bytes count for the plugin's first build only. */
  const struct json *src = f, *per = json_get(f, "builds"), *own = per ? json_get(per, c->build->id) : NULL;
  if (own) {
    src = own;
    struct json *od = json_get(own, "default"); if (od) F->def = od->num != 0;   /* e.g. off until it was tested there */
  } else if (strcmp(c->build->id, P->builds[0])) F->unsupported = 1;
  struct json *ps = json_get(src, "patches");
  F->npatches = json_count(ps);
  F->patches = calloc((size_t)(F->npatches ? F->npatches : 1), sizeof *F->patches);
  int i = 0;
  if (ps) for (struct json *p = ps->child; p; p = p->next, i++) {
    struct amm_patch *X = &F->patches[i]; uint8_t buf[4096];
    const char *o = json_str(p, "orig"), *n = json_str(p, "new");
    int len = o ? amm_hex(o, buf, sizeof buf) : -1;
    if (u64(json_get(p, "rva"), &X->rva) || len <= 0 || !n) return E("%s: patch %d needs rva, orig (hex) and new", where, i);
    X->len = (size_t)len; X->orig = malloc(X->len); memcpy(X->orig, buf, X->len); X->tmpl = xstrdup(n);
  }
  struct json *ms = json_get(src, "memory");
  F->nmems = json_count(ms);
  F->mems = calloc((size_t)(F->nmems ? F->nmems : 1), sizeof *F->mems);
  i = 0;
  if (ms) for (struct json *m = ms->child; m; m = m->next, i++) {
    struct amm_mem *M = &F->mems[i]; uint64_t sz = 0, al = 1;
    M->name = xstrdup(json_str(m, "name"));
    if (!ident_ok(M->name) || kind_of(json_str(m, "kind"), &M->kind) || u64(json_get(m, "size"), &sz) || !sz || sz > 1 << 20)
      return E("%s: memory %d needs name, kind (code/rodata/data) and size", where, i);
    if (json_get(m, "align") && u64(json_get(m, "align"), &al)) return E("%s: memory %s: bad align", where, M->name);
    if (!al || (al & (al - 1))) return E("%s: memory %s: align must be a power of two", where, M->name);
    M->size = (size_t)sz; M->align = (size_t)al;
    if (json_get(m, "at")) { if (u64(json_get(m, "at"), &M->at)) return E("%s: memory %s: bad at", where, M->name); M->pinned = 1; }
    struct json *jf = json_get(m, "far"); M->far = jf && jf->type == J_BOOL && jf->num != 0;
    M->init = xstrdup(json_str(m, "init"));
  }
  struct json *cs = json_get(src, "claims");
  F->nclaims = json_count(cs);
  F->claims = calloc((size_t)(F->nclaims ? F->nclaims : 1), sizeof *F->claims);
  i = 0;
  if (cs) for (struct json *m = cs->child; m; m = m->next, i++) {
    struct amm_claim *C = &F->claims[i]; uint64_t len = 0; uint8_t buf[4096];
    if (u64(json_get(m, "rva"), &C->rva)) return E("%s: claim %d needs an rva", where, i);
    const char *o = json_str(m, "orig");
    if (o) {
      int n = amm_hex(o, buf, sizeof buf);
      if (n <= 0) return E("%s: claim %d: bad orig hex", where, i);
      C->orig = malloc((size_t)n); memcpy(C->orig, buf, (size_t)n); len = (uint64_t)n;
    } else if (u64(json_get(m, "len"), &len) || !len || len > 1 << 20) return E("%s: claim %d needs len or orig", where, i);
    C->len = (size_t)len;
    C->what = xstrdup(json_str(m, "what"));
    const char *pr = json_str(m, "protect"); C->rwx = pr && !strcmp(pr, "rwx");
  }
  struct json *svc = json_get(src, "service");
  if (!svc) svc = json_get(f, "service");
  if (svc) {
    F->service_elf = xstrdup(json_str(svc, "elf")); F->service_source = xstrdup(json_str(svc, "source"));
    if (!F->service_elf || strchr(F->service_elf, '/')) return E("%s: service.elf must be a file name in the plugin folder", where);
    char p[1200]; snprintf(p, sizeof p, "%s/%s", P->dir, F->service_elf);
    if (!strcmp(F->service_elf, "builtin")) F->service_ready = 1;   /* the host itself provides it */
    else { FILE *t = fopen(p, "rb"); F->service_ready = t != NULL; if (t) fclose(t); }
  }
  if (F->nclaims && !svc) return E("%s: claims need a service that writes them", where);
  struct json *ss = json_get(f, "settings");
  F->nsettings = json_count(ss);
  F->settings = calloc((size_t)(F->nsettings ? F->nsettings : 1), sizeof *F->settings);
  i = 0;
  if (ss) for (struct json *s = ss->child; s; s = s->next, i++) if (load_setting(&F->settings[i], s, where, err)) return -1;
  F->requires = strings(json_get(f, "requires"), &F->nrequires);
  F->excludes = strings(json_get(f, "excludes"), &F->nexcludes);
  for (i = 0; i < F->nrequires; i++) if (!known_feature(c, F->requires[i])) return E("%s: requires unknown feature %s", where, F->requires[i]);
  for (i = 0; i < F->nexcludes; i++) if (!known_feature(c, F->excludes[i])) return E("%s: excludes unknown feature %s", where, F->excludes[i]);
  if (!F->npatches && !F->nmems && !F->nclaims && !F->service_elf) return E("%s: changes nothing (no patches, memory, claims or service)", where);
  return 0;
}

static int load_plugin(struct amm_ctx *c, struct amm_plugin *P, const char *dir, char *err) {
  char path[1024]; snprintf(path, sizeof path, "%s/manifest.json", dir);
  struct json *j = load_json(path, err); if (!j) return -1;
  struct json *st = json_get(j, "standard");
  if (!st || st->num != AMM_STANDARD) { json_free(j); return E("%s: standard must be %d", path, AMM_STANDARD); }
  P->dir = xstrdup(dir); P->enabled = 1;
  P->id = xstrdup(json_str(j, "id")); P->name = xstrdup(json_str(j, "name")); P->short_name = xstrdup(json_str(j, "short") ? json_str(j, "short") : json_str(j, "name")); P->author = xstrdup(json_str(j, "author"));
  P->license = xstrdup(json_str(j, "license")); P->version = xstrdup(json_str(j, "version")); P->credits = xstrdup(json_str(j, "credits"));
  if (!ident_ok(P->id) || !P->name || !P->author || !P->license) { json_free(j); return E("%s: needs id, name, author and license", path); }
  P->builds = strings(json_get(j, "builds"), &P->nbuilds);
  if (!P->nbuilds) { json_free(j); return E("%s: lists no game builds", path); }
  struct json *fx = json_get(j, "fixes");
  P->nfixes = json_count(fx);
  if (!P->nfixes) { json_free(j); return E("%s: has no fixes", path); }
  P->fixes = calloc((size_t)P->nfixes, sizeof *P->fixes);
  int i = 0;
  for (struct json *f = fx->child; f; f = f->next, i++) {
    if (load_fix(c, P, &P->fixes[i], f, path, err)) { json_free(j); return -1; }
    for (int k = 0; k < i; k++) if (!strcmp(P->fixes[k].id, P->fixes[i].id)) { json_free(j); return E("%s: fix id %s used twice", path, P->fixes[i].id); }
  }
  json_free(j);
  return 0;
}

static int cmp_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int amm_load_plugins(struct amm_ctx *c, const char *dir, char *err) {
  if (!c->build) return E("no game build selected");
  DIR *d = opendir(dir);
  if (!d) return E("%s: cannot open the plugins folder", dir);
  char *names[256]; int n = 0; struct dirent *e;
  while ((e = readdir(d)) && n < 256) {
    if (e->d_name[0] == '.') continue;
    char p[1024]; snprintf(p, sizeof p, "%s/%s/manifest.json", dir, e->d_name);
    FILE *f = fopen(p, "r"); if (!f) continue; fclose(f);
    names[n++] = strdup(e->d_name);
  }
  closedir(d);
  qsort(names, (size_t)n, sizeof *names, cmp_name);   /* stable order on every platform */
  c->plugins = calloc((size_t)(n ? n : 1), sizeof *c->plugins);
  int rc = 0;
  for (int i = 0; i < n; i++) {
    char p[1024]; snprintf(p, sizeof p, "%s/%s", dir, names[i]);
    if (!rc && load_plugin(c, &c->plugins[c->nplugins], p, err)) rc = -1;
    else if (!rc) {
      for (int k = 0; k < c->nplugins; k++)
        if (!strcmp(c->plugins[k].id, c->plugins[c->nplugins].id)) { rc = E("%s: plugin id %s used twice", p, c->plugins[k].id); break; }
      c->nplugins++;
    }
    free(names[i]);
  }
  return rc;
}

/* ---------- builds ---------- */

int amm_select_build(struct amm_ctx *c, const char *id, char *err) {
  for (int i = 0; i < c->nbuilds; i++) if (!strcmp(c->builds[i].id, id)) { c->build = &c->builds[i]; return 0; }
  return E("game build %s is not in registry/builds.json", id);
}

int amm_detect_build(struct amm_ctx *c, const struct amm_mem_io *io, char *err) {
  for (int i = 0; i < c->nbuilds; i++) {
    const struct amm_build *B = &c->builds[i]; int ok = 1;
    for (int k = 0; k < B->nfp && ok; k++) {
      uint8_t buf[64];
      ok = !io->read(io->user, B->fp[k].rva, buf, B->fp[k].len) && !memcmp(buf, B->fp[k].bytes, B->fp[k].len);
    }
    if (ok) { c->build = B; return 0; }
  }
  return E("game version not supported: no build in registry/builds.json matches this game");
}

/* ---------- cleanup ---------- */

void amm_free(struct amm_ctx *c) {
  for (int i = 0; i < c->nplugins; i++) {
    struct amm_plugin *P = &c->plugins[i];
    for (int k = 0; k < P->nfixes; k++) {
      struct amm_fix *F = &P->fixes[k];
      for (int x = 0; x < F->npatches; x++) { free(F->patches[x].orig); free(F->patches[x].tmpl); free(F->patches[x].bytes); }
      for (int x = 0; x < F->nmems; x++) { free(F->mems[x].name); free(F->mems[x].init); free(F->mems[x].bytes); }
      for (int x = 0; x < F->nsettings; x++) {
        struct amm_setting *S = &F->settings[x];
        free(S->id); free(S->label); free(S->desc); free(S->values); free(S->slot); free(S->service_key);
        if (S->names) for (int y = 0; y < S->nvalues; y++) free(S->names[y]);
        free(S->names);
      }
      for (int x = 0; x < F->nrequires; x++) free(F->requires[x]);
      for (int x = 0; x < F->nexcludes; x++) free(F->excludes[x]);
      for (int x = 0; x < F->nclaims; x++) { free(F->claims[x].what); free(F->claims[x].orig); }
      free(F->patches); free(F->mems); free(F->settings); free(F->requires); free(F->excludes); free(F->claims);
      free(F->service_elf); free(F->service_source);
      free(F->id); free(F->feature); free(F->label); free(F->desc); free(F->author);
    }
    for (int k = 0; k < P->nbuilds; k++) free(P->builds[k]);
    free(P->builds); free(P->fixes);
    free(P->dir); free(P->id); free(P->name); free(P->short_name); free(P->author); free(P->license); free(P->version); free(P->credits);
  }
  free(c->plugins);
  for (int i = 0; i < c->nbuilds; i++) {
    struct amm_build *B = &c->builds[i];
    for (int k = 0; k < B->nfp; k++) free(B->fp[k].bytes);
    for (int k = 0; k < B->nregions; k++) free(B->regions[k].note);
    free(B->fp); free(B->regions); free(B->id); free(B->title);
  }
  free(c->builds);
  for (int i = 0; i < c->nfeatures; i++) { free(c->features[i]); free(c->feature_labels[i]); free(c->feature_cats[i]); }
  free(c->features); free(c->feature_labels); free(c->feature_cats);
  memset(c, 0, sizeof *c);
}
