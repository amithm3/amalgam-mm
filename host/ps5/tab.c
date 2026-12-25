#include "tab.h"
#include "tab_code.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define B 0x400000ULL
static const struct tab_layout *g_t = &TAB_LAYOUTS[0];   /* the addresses of the game build in use (tools/mktab_code.py) */
static int use_layout(const char *build) {
  for (int i = 0; i < TAB_NLAYOUTS; i++) if (!strcmp(TAB_LAYOUTS[i].build, build)) { g_t = &TAB_LAYOUTS[i]; return 0; }
  return -1;
}
#define TAB_RO (g_t->ro)
#define TAB_RO_END (g_t->ro_end)
#define TAB_RW (g_t->rw)
#define TAB_RW_END (g_t->rw_end)
#define TAB_TEXT_VT (g_t->text_vt)
#define TAB_PROVIDER (g_t->provider)
#define TAB_REC (g_t->rec)
#define TAB_ATTR_TBL (g_t->attr_tbl)
#define TAB_ROW_LIST (g_t->row_list)
#define TAB_TEXT_TBL (g_t->text_tbl)
#define TAB_RO_DYN (g_t->ro_dyn)
#define TAB_HEAD (g_t->head)
#define TAB_RING (g_t->ring)
#define TAB_RW_DYN (g_t->rw_dyn)
#define TAB_L(x) (g_t->l_##x)
#define MEMBER_SZ 104
#define ROWREC_SZ 80
#define FIRST_ORDER 1010   /* row sort numbers count down from here; below 983 the Settings page crashes */

enum { ROW_FEATURE, ROW_SETTING };
struct row {
  int kind, slider, nprov;
  char feature[64], ref[200];         /* ROW_FEATURE: feature id; ROW_SETTING: "plugin/fix/setting" */
  char prov[16][160];                 /* ROW_FEATURE: provider refs, slider value i = prov[i-1], 0 = Off */
  enum amm_stype stype; int nvalues; long values[32]; long min;   /* ROW_SETTING */
  uint64_t val_rva;
  uint32_t last;                      /* the value last written to or read from the game */
};
static struct row g_rows[TAB_MAX_ROWS];
static uint64_t g_rowrec[TAB_MAX_ROWS];
static uint32_t g_ring_seen;
int tab_probe;
static int g_nrows, g_live;
int g_dropped;   /* features left out because the tab is full (they stay in the web UI) */

static uint32_t joaat(const char *s) {
  uint32_t h = 0;
  for (; *s; s++) { unsigned char c = (unsigned char)*s; if (c >= 'A' && c <= 'Z') c += 32; h += c; h += h << 10; h ^= h >> 6; }
  h += h << 3; h ^= h >> 11; return h + (h << 15);
}
struct area { uint64_t base, end; uint8_t *buf; size_t used; };
static uint64_t alloc(struct area *a, size_t n, size_t align) {
  while ((a->base + a->used) % align) a->used++;
  uint64_t at = a->base + a->used;
  if (at + n > a->end) return 0;
  a->used += n;
  return at;
}
static void put(struct area *a, uint64_t at, const void *d, size_t n) { memcpy(a->buf + (at - a->base), d, n); }
static void q(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static void u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

struct texts { int n; uint32_t hash[TAB_MAX_TEXTS]; char *str[TAB_MAX_TEXTS]; };
static int text(struct texts *t, const char *key, const char *s) {
  if (t->n >= TAB_MAX_TEXTS) return -1;
  uint32_t h = joaat(key);
  for (int i = 0; i < t->n; i++) if (t->hash[i] == h) return -1;   /* hash collision */
  t->hash[t->n] = h; t->str[t->n] = strdup(s); t->n++;
  return 0;
}

/* a provider's name in a slider description: the plugin's short name, and when that plugin offers several versions of
 * the feature, what sets this one apart (its label after the feature's name), as the web UI does */
static void prov_name(char *out, size_t n, struct amm_fix *const *prov, int np, int i, const char *flabel) {
  int same = 0;
  for (int k = 0; k < np; k++) if (prov[k]->plugin == prov[i]->plugin) same++;
  const char *extra = "";
  size_t fl = strlen(flabel);
  if (same > 1) extra = !strncmp(prov[i]->label, flabel, fl) ? prov[i]->label + fl : prov[i]->label;
  while (*extra == ' ') extra++;
  snprintf(out, n, "%s%s%s", prov[i]->plugin->short_name, *extra ? " " : "", extra);
}

/* in-game order: what people change while playing first; launch-only graphics tweaks last (they also live in the web UI) */
static const char *const CATS[] = {"Performance", "Visual", "Characters", "Game", "Display", "Camera", "Graphics", "Other"};

/* row value from the manager's current state (under the server lock) */
static uint32_t row_value(const struct amm_ctx *c, const struct row *r) {
  if (r->kind == ROW_FEATURE) {
    struct amm_fix *prov[32]; int n = amm_providers(c, r->feature, prov, 32);
    for (int i = 0; i < n; i++) if (prov[i]->active) {
      char ref[200]; snprintf(ref, sizeof ref, "%s/%s", prov[i]->plugin->id, prov[i]->id);
      for (int k = 0; k < r->nprov; k++) if (!strcmp(r->prov[k], ref)) return (uint32_t)(k + 1);
    }
    return 0;
  }
  char fix[200]; snprintf(fix, sizeof fix, "%s", r->ref); char *sl = strrchr(fix, '/'); if (!sl) return 0; *sl = 0;
  for (int i = 0; i < c->nplugins; i++) for (int k = 0; k < c->plugins[i].nfixes; k++) {
    const struct amm_fix *F = &c->plugins[i].fixes[k]; char ref[200];
    snprintf(ref, sizeof ref, "%s/%s", F->plugin->id, F->id);
    if (strcmp(ref, fix)) continue;
    for (int s = 0; s < F->nsettings; s++) if (!strcmp(F->settings[s].id, sl + 1)) {
      const struct amm_setting *S = &F->settings[s];
      if (S->type == AMM_CHOICE) { for (int v = 0; v < S->nvalues; v++) if (S->values[v] == S->value) return (uint32_t)v; return 0; }
      return (uint32_t)(S->value - S->min);
    }
  }
  return 0;
}

static int tab_build(const struct amm_ctx *c, const struct amm_mem_io *io, char *err, int max_rows);
/* as many rows as fit: the text and row tables share a fixed area, so retry with one row fewer until they do */
int tab_install(const struct amm_ctx *c, const struct amm_mem_io *io, char *err) {
  if (use_layout(c->build->id)) { snprintf(err, AMM_ERR, "the tab is not made for game version %s yet", c->build->id); return -1; }
  int max_rows = (int)((TAB_RW_END - TAB_RW_DYN) / (MEMBER_SZ + 8));
  if (max_rows > TAB_MAX_ROWS) max_rows = TAB_MAX_ROWS;
  for (; max_rows >= 4; max_rows--) {
    int r = tab_build(c, io, err, max_rows);
    if (r >= 0 || !strstr(err, "fit")) return r;
  }
  return -1;
}
static int tab_build(const struct amm_ctx *c, const struct amm_mem_io *io, char *err, int max_rows) {
  struct area ro = {TAB_RO, TAB_RO_END, calloc(1, TAB_RO_END - TAB_RO), TAB_RO_DYN - TAB_RO};
  struct area rw = {TAB_RW, TAB_RW_END, calloc(1, TAB_RW_END - TAB_RW), TAB_RW_DYN - TAB_RW};
  struct texts T = {0};
  int rc = -1;
  g_nrows = 0; g_live = 0; g_dropped = 0;
  if (!ro.buf || !rw.buf) { snprintf(err, AMM_ERR, "out of memory"); goto out; }
  const uint32_t PAGE = joaat("amm_page"), TAB_NAME = joaat("ammtab"), TAB_TITLE = joaat("amm_tab");
  text(&T, "amm_tab", "Mods");

  /* rows: per category, each feature with providers, then the active provider's settings */
  char desc[TAB_MAX_ROWS][400]; char title[TAB_MAX_ROWS][96]; int sec_of[TAB_MAX_ROWS];
  for (int ci = 0; ci < (int)(sizeof CATS / sizeof *CATS); ci++) {
    for (int fi = 0; fi < c->nfeatures; fi++) {
      if (strcmp(c->feature_cats[fi], CATS[ci])) continue;
      struct amm_fix *prov[32]; int n = amm_providers(c, c->features[fi], prov, 32);
      if (!n || n > 16) continue;
      if (g_nrows >= max_rows) { g_dropped++; continue; }
      struct row *r = &g_rows[g_nrows]; memset(r, 0, sizeof *r);
      r->kind = ROW_FEATURE; r->nprov = n; r->slider = n > 1;
      snprintf(r->feature, sizeof r->feature, "%s", c->features[fi]);
      const struct amm_fix *act = NULL;
      for (int p = 0; p < n; p++) { snprintf(r->prov[p], sizeof r->prov[p], "%s/%s", prov[p]->plugin->id, prov[p]->id); if (prov[p]->active) act = prov[p]; }
      snprintf(title[g_nrows], sizeof title[0], "%s", c->feature_labels[fi]);
      const struct amm_fix *shown = act ? act : prov[0];
      const char *when = shown->apply == AMM_LAUNCH ? "Applies at the next game start." : "Applies at once.";
      if (n > 1) {
        size_t o = (size_t)snprintf(desc[g_nrows], sizeof desc[0], "0 = Off");
        for (int p = 0; p < n && o < sizeof desc[0]; p++)
          { char nm[96]; prov_name(nm, sizeof nm, prov, n, p, c->feature_labels[fi]);
            o += (size_t)snprintf(desc[g_nrows] + o, sizeof desc[0] - o, ", %d = %s", p + 1, nm); }
        snprintf(desc[g_nrows] + o, o < sizeof desc[0] ? sizeof desc[0] - o : 0, ". %s", when);
      } else snprintf(desc[g_nrows], sizeof desc[0], "%s by %s. %s", shown->label, shown->plugin->author, when);
      sec_of[g_nrows] = ci;
      g_nrows++;
      for (int s = 0; act && s < act->nsettings && g_nrows < max_rows; s++) {
        const struct amm_setting *S = &act->settings[s];
        struct row *w = &g_rows[g_nrows]; memset(w, 0, sizeof *w);
        w->kind = ROW_SETTING; w->stype = S->type; w->slider = S->type != AMM_BOOL; w->min = S->min;
        snprintf(w->ref, sizeof w->ref, "%s/%s/%s", act->plugin->id, act->id, S->id);
        if (S->type == AMM_CHOICE) { w->nvalues = S->nvalues < 32 ? S->nvalues : 32; memcpy(w->values, S->values, (size_t)w->nvalues * sizeof(long)); }
        snprintf(title[g_nrows], sizeof title[0], "%s: %s", act->plugin->short_name, S->label);
        if (S->type == AMM_CHOICE) {
          size_t o = 0;
          for (int v = 0; v < w->nvalues && o < sizeof desc[0]; v++)
            o += (size_t)snprintf(desc[g_nrows] + o, sizeof desc[0] - o, "%s%d = %s", v ? ", " : "", v, S->names ? S->names[v] : "");
          if (!S->names) snprintf(desc[g_nrows], sizeof desc[0], "Steps 0 to %d.", w->nvalues - 1);
        } else if (S->type == AMM_RANGE) snprintf(desc[g_nrows], sizeof desc[0], "%s%s0 = %ld ... %ld = %ld.", S->desc ? S->desc : "", S->desc ? " " : "", S->min, S->max - S->min, S->max);
        else snprintf(desc[g_nrows], sizeof desc[0], "%s", S->desc ? S->desc : S->label);
        sec_of[g_nrows] = ci;
        g_nrows++;
      }
    }
  }
  if (!g_nrows) { snprintf(err, AMM_ERR, "no features to show"); goto out; }
  int used_cat[16] = {0};
  for (int i = 0; i < g_nrows; i++) used_cat[sec_of[i]] = 1;
  for (int ci = 0; ci < (int)(sizeof CATS / sizeof *CATS); ci++) if (used_cat[ci]) {
    char k[48]; snprintf(k, sizeof k, "amm_sec_%s", CATS[ci]);
    if (text(&T, k, CATS[ci])) { snprintf(err, AMM_ERR, "text table full"); goto out; }
  }
  for (int i = 0; i < g_nrows; i++) {
    char k[48];
    snprintf(k, sizeof k, "amm_r%d", i); if (text(&T, k, title[i])) { snprintf(err, AMM_ERR, "text table full or collision"); goto out; }
    snprintf(k, sizeof k, "amm_r%d_d", i); if (text(&T, k, desc[i])) { snprintf(err, AMM_ERR, "text table full or collision"); goto out; }
  }

  /* fixed tables */
  uint8_t b[64];
  for (int i = 0; i < 8; i++) { q(b, B + (i == 2 ? TAB_L(getstr) : TAB_L(ret0))); put(&ro, TAB_TEXT_VT + 8 * (uint64_t)i, b, 8); }
  q(b, B + TAB_L(attr_has)); q(b + 8, B + TAB_L(attr_log)); q(b + 16, B + g_t->provider_fn3); put(&ro, TAB_PROVIDER, b, 24);
  memset(b, 0, 48); q(b, B + g_t->ptr0); u32(b + 24, PAGE); u32(b + 28, TAB_NAME); u32(b + 32, TAB_TITLE); u32(b + 36, (uint32_t)TAB_H_COMMON);
  put(&ro, TAB_REC, b, 48);
  for (int i = 0; i < TAB_NATTRS; i++) { q(b, B + g_t->attrs[i][0]); q(b + 8, g_t->attrs[i][1]); put(&ro, TAB_ATTR_TBL + 16 * (uint64_t)i, b, 16); }

  /* text table, objects, strings */
  u32(b, (uint32_t)T.n); u32(b + 4, 0); put(&ro, TAB_TEXT_TBL, b, 8);
  for (int i = 0; i < T.n; i++) {
    uint64_t obj = alloc(&ro, 16, 8), str = alloc(&ro, strlen(T.str[i]) + 1, 1);
    if (!obj || !str) { snprintf(err, AMM_ERR, "the tab's text does not fit"); goto out; }
    put(&ro, str, T.str[i], strlen(T.str[i]) + 1);
    q(b, B + TAB_TEXT_VT); q(b + 8, B + str); put(&ro, obj, b, 16);
    u32(b, T.hash[i]); u32(b + 4, 0); q(b + 8, B + obj); put(&ro, TAB_TEXT_TBL + 8 + 16 * (uint64_t)i, b, 16);
  }

  /* registry head, values, members, row records */
  q(b, B + TAB_HEAD + 0x20); q(b + 8, B + TAB_HEAD + 0x20); put(&rw, TAB_HEAD, b, 16);
  int order = FIRST_ORDER;
  for (int i = 0; i < g_nrows; i++, order--) {
    struct row *r = &g_rows[i];
    uint64_t val = alloc(&rw, 4, 4), mem = alloc(&rw, MEMBER_SZ, 8), rr = alloc(&ro, ROWREC_SZ, 8);
    if (!val || !mem || !rr) { snprintf(err, AMM_ERR, "the tab's rows do not fit"); goto out; }
    r->val_rva = val; g_rowrec[i] = rr;
    char k[48]; uint32_t w[20] = {0};
    snprintf(k, sizeof k, "amm_sec_%s", CATS[sec_of[i]]);
    w[0] = PAGE; w[1] = PAGE; w[2] = joaat(k); w[3] = (uint32_t)(9 - sec_of[i]);
    snprintf(k, sizeof k, "amm_r%d", i); w[4] = joaat(k);
    snprintf(k, sizeof k, "amm_r%d_d", i); w[5] = joaat(k);
    w[6] = (uint32_t)r->slider; w[9] = (uint32_t)order;
    if (tab_probe && r->kind == ROW_FEATURE && r->nprov > 1) w[6] = 2;   /* research: list widget */
    if (r->slider) {
      w[10] = 0; w[12] = 1;
      w[11] = r->kind == ROW_FEATURE ? (uint32_t)r->nprov : r->stype == AMM_CHOICE ? (uint32_t)(r->nvalues - 1) : 0;
      if (r->kind == ROW_SETTING && r->stype == AMM_RANGE) {
        char fix[200]; snprintf(fix, sizeof fix, "%s", r->ref); char *sl = strrchr(fix, '/'); *sl = 0;
        for (int p = 0; p < c->nplugins; p++) for (int x = 0; x < c->plugins[p].nfixes; x++) {
          const struct amm_fix *F = &c->plugins[p].fixes[x]; char ref[200]; snprintf(ref, sizeof ref, "%s/%s", F->plugin->id, F->id);
          if (!strcmp(ref, fix)) for (int s = 0; s < F->nsettings; s++) if (!strcmp(F->settings[s].id, sl + 1)) w[11] = (uint32_t)(F->settings[s].max - F->settings[s].min);
        }
      }
    }
    put(&ro, rr, w, sizeof w);
    uint8_t m[MEMBER_SZ]; memset(m, 0, sizeof m);
    q(m + 0x00, B + mem + 0x18); q(m + 0x10, B + val); q(m + 0x18, B + g_t->member_type);
    q(m + 0x20, B + mem + 0x28); q(m + 0x28, B + mem + 0x58);
    snprintf(k, sizeof k, "amm_r%d_m", i); u32(m + 0x40, joaat(k)); m[0x44] = r->slider ? 6 : 0; m[0x46] = 1;
    q(m + 0x48, 0xffff); q(m + 0x58, B + TAB_PROVIDER); q(m + 0x60, B + rr);
    put(&rw, mem, m, MEMBER_SZ);
    q(b, B + mem); put(&ro, TAB_ROW_LIST + 8 * (uint64_t)i, b, 8);
    r->last = row_value(c, r);
    put(&rw, val, &r->last, 4);
  }

  /* install: check everything, then data, code, hooks last; undo on failure */
  struct { uint64_t rva; const uint8_t *now; size_t len; const uint8_t *orig; } L[] = {
    {TAB_RO, ro.buf, TAB_RO_END - TAB_RO, NULL}, {TAB_RW, rw.buf, TAB_RW_END - TAB_RW, NULL},
    {g_t->code_a, g_t->code_a_bytes, g_t->code_a_len, NULL}, {g_t->code_b, g_t->code_b_bytes, g_t->code_b_len, NULL},
    {g_t->code_c, g_t->code_c_bytes, g_t->code_c_len, NULL},
    {g_t->h_text, NULL, 5, g_t->h_text_orig}, {g_t->h_tab, NULL, 6, g_t->h_tab_orig}, {g_t->h_rows, NULL, 8, g_t->h_rows_orig},
  };
  uint8_t hook[3][8];
  int32_t d;
  hook[0][0] = 0xe9; d = (int32_t)(TAB_L(text) - (g_t->h_text + 5)); memcpy(hook[0] + 1, &d, 4);
  hook[1][0] = 0xe8; d = (int32_t)(TAB_L(tab) - (g_t->h_tab + 5)); memcpy(hook[1] + 1, &d, 4); hook[1][5] = 0x90;
  hook[2][0] = 0xe8; d = (int32_t)(TAB_L(rows) - (g_t->h_rows + 5)); memcpy(hook[2] + 1, &d, 4); memset(hook[2] + 5, 0x90, 3);
  L[5].now = hook[0]; L[6].now = hook[1]; L[7].now = hook[2];
  int n = (int)(sizeof L / sizeof *L);
  static uint8_t cur[TAB_AREA_MAX];
  for (int i = 0; i < n; i++) {
    if (io->read(io->user, L[i].rva, cur, L[i].len)) { snprintf(err, AMM_ERR, "tab: 0x%llx unreadable", (unsigned long long)L[i].rva); goto out; }
    if (L[i].orig) { if (memcmp(cur, L[i].orig, L[i].len) && memcmp(cur, L[i].now, L[i].len)) { snprintf(err, AMM_ERR, "tab: hook 0x%llx is not stock (another tab or patch?)", (unsigned long long)L[i].rva); goto out; } }
    else for (size_t k = 0; k < L[i].len; k++) if (cur[k] && cur[k] != 0xcc) { snprintf(err, AMM_ERR, "tab: memory 0x%llx is in use", (unsigned long long)(L[i].rva + k)); goto out; }
  }
  int done = 0;
  for (; done < n; done++) {
    if (io->write(io->user, L[done].rva, L[done].now, L[done].len) || io->read(io->user, L[done].rva, cur, L[done].len) || memcmp(cur, L[done].now, L[done].len)) break;
  }
  if (done < n) {
    static const uint8_t zero[TAB_AREA_MAX];
    for (int i = done; i >= 0; i--) io->write(io->user, L[i].rva, L[i].orig ? L[i].orig : zero, L[i].len);
    snprintf(err, AMM_ERR, "tab: write failed; rolled back"); goto out;
  }
  if (!io->read(io->user, g_t->h_flag, b, 2) && !memcmp(b, g_t->h_flag_orig, 2)) io->write(io->user, g_t->h_flag, g_t->h_flag_new, 2);
  g_live = 1; rc = g_nrows; g_ring_seen = 0;
out:
  for (int i = 0; i < T.n; i++) free(T.str[i]);
  free(ro.buf); free(rw.buf);
  if (rc < 0) g_nrows = 0;
  return rc;
}

void tab_forget(void) { g_live = 0; g_nrows = 0; }

void tab_sync(struct amm_server *s, const struct amm_mem_io *io) {
  if (!g_live) return;
  for (int i = 0; i < g_nrows; i++) {
    struct row *r = &g_rows[i]; uint32_t cur;
    if (io->read(io->user, r->val_rva, &cur, 4)) return;   /* the game is going away */
    if (cur == r->last) continue;
    char err[AMM_ERR] = ""; int rc = -1;
    if (r->kind == ROW_FEATURE) {
      const char *ref = cur == 0 ? "off" : cur <= (uint32_t)r->nprov ? r->prov[cur - 1] : NULL;
      if (ref) rc = amm_server_select(s, r->feature, ref, err);
    } else {
      long v = r->stype == AMM_CHOICE ? (cur < (uint32_t)r->nvalues ? r->values[cur] : -1) : r->min + (long)cur;
      if (r->stype != AMM_CHOICE || v >= 0) rc = amm_server_value(s, r->ref, v, err);
    }
    r->last = cur;
    (void)rc;   /* a refused change is put back below from the manager's state */
  }
  /* bring every row to the manager's state (changes from the web UI, refused changes, provider switches) */
  amm_server_lock(s);
  for (int i = 0; i < g_nrows; i++) {
    struct row *r = &g_rows[i]; uint32_t want = row_value(&s->ctx, r);
    if (want != r->last && !io->write(io->user, r->val_rva, &want, 4)) r->last = want;
  }
  amm_server_unlock(s);
}

int tab_queries(const struct amm_mem_io *io, uint32_t *ids, int *rows, uint32_t *callers, int max) {
  if (!g_live) return 0;
  uint32_t ring[4 + 8 * 4];
  if (io->read(io->user, TAB_RING, ring, sizeof ring)) return 0;
  uint32_t count = ring[0], n = 0;
  if (count - g_ring_seen > 8) g_ring_seen = count - 8;   /* older entries were overwritten */
  for (; g_ring_seen < count && (int)n < max; g_ring_seen++, n++) {
    const uint32_t *e = ring + 4 + 4 * (g_ring_seen & 7);
    ids[n] = e[0]; callers[n] = e[2] - (uint32_t)B; rows[n] = -1;
    for (int i = 0; i < g_nrows; i++) if ((uint32_t)(B + g_rowrec[i]) == e[1]) rows[n] = i;
  }
  return (int)n;
}

struct tab_file { uint32_t magic, pid, nrows, pad; char build[32]; struct row rows[TAB_MAX_ROWS]; uint64_t rowrec[TAB_MAX_ROWS]; };
#define TAB_FILE_MAGIC 0x32544d41u   /* "AMT2" */

void tab_save(const char *path, int pid) {
  static struct tab_file t;
  memset(&t, 0, sizeof t);
  t.magic = TAB_FILE_MAGIC; t.pid = (uint32_t)pid; t.nrows = (uint32_t)g_nrows; snprintf(t.build, sizeof t.build, "%s", g_t->build);
  memcpy(t.rows, g_rows, sizeof g_rows); memcpy(t.rowrec, g_rowrec, sizeof g_rowrec);
  FILE *f = fopen(path, "wb"); if (!f) return;
  fwrite(&t, sizeof t, 1, f); fclose(f);
}

int tab_reattach(const char *path, int pid, const struct amm_mem_io *io) {
  static struct tab_file t;
  FILE *f = fopen(path, "rb"); if (!f) return 0;
  int ok = fread(&t, sizeof t, 1, f) == 1; fclose(f);
  if (!ok || t.magic != TAB_FILE_MAGIC || t.pid != (uint32_t)pid || !t.nrows || t.nrows > TAB_MAX_ROWS) return 0;
  t.build[sizeof t.build - 1] = 0;
  if (use_layout(t.build)) return 0;
  /* the game must still hold our tab: the rows hook calls our code, and the row list points at these row records */
  uint8_t h[5]; int32_t d = (int32_t)(TAB_L(rows) - (g_t->h_rows + 5));
  if (io->read(io->user, g_t->h_rows, h, 5) || h[0] != 0xe8 || memcmp(h + 1, &d, 4)) return 0;
  for (uint32_t i = 0; i < t.nrows; i++) {
    uint64_t m, rr;
    if (io->read(io->user, TAB_ROW_LIST + 8 * i, &m, 8) || io->read(io->user, m - B + 0x60, &rr, 8) || rr != B + t.rowrec[i]) return 0;
  }
  memcpy(g_rows, t.rows, sizeof g_rows); memcpy(g_rowrec, t.rowrec, sizeof g_rowrec);
  g_nrows = (int)t.nrows; g_live = 1; g_ring_seen = 0;
  for (int i = 0; i < g_nrows; i++) { uint32_t v; if (!io->read(io->user, g_rows[i].val_rva, &v, 4)) g_rows[i].last = v; }
  return g_nrows;
}
