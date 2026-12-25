/* Selection: one provider per feature, the user's setting values, and requires/excludes between features. */
#include "amm.h"
#include "json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define E(...) (snprintf(err, AMM_ERR, __VA_ARGS__), -1)

int amm_supports(const struct amm_plugin *P, const struct amm_build *B) {
  for (int i = 0; i < P->nbuilds; i++) if (B && !strcmp(P->builds[i], B->id)) return 1;
  return 0;
}

int amm_fix_supported(const struct amm_fix *F, const struct amm_build *B) { return !F->unsupported && amm_supports(F->plugin, B); }

/* providers of a feature for the current build, in plugin order */
int amm_providers(const struct amm_ctx *c, const char *feature, struct amm_fix **out, int max) {
  int n = 0;
  for (int i = 0; i < c->nplugins; i++) {
    if (!c->plugins[i].enabled || !amm_supports(&c->plugins[i], c->build)) continue;
    for (int k = 0; k < c->plugins[i].nfixes; k++) {
      struct amm_fix *F = &c->plugins[i].fixes[k];
      if (!F->unsupported && !strcmp(F->feature, feature) && n < max) out[n++] = F;
    }
  }
  return n;
}

static struct amm_fix *find_fix(struct amm_ctx *c, const char *ref) {   /* "plugin/fix" */
  const char *slash = strchr(ref, '/');
  if (!slash) return NULL;
  for (int i = 0; i < c->nplugins; i++) {
    struct amm_plugin *P = &c->plugins[i];
    if (strlen(P->id) != (size_t)(slash - ref) || strncmp(P->id, ref, (size_t)(slash - ref))) continue;
    for (int k = 0; k < P->nfixes; k++) if (!strcmp(P->fixes[k].id, slash + 1)) return &P->fixes[k];
  }
  return NULL;
}

static int feature_active(const struct amm_ctx *c, const char *feature) {
  for (int i = 0; i < c->nplugins; i++)
    for (int k = 0; k < c->plugins[i].nfixes; k++)
      if (c->plugins[i].fixes[k].active && !strcmp(c->plugins[i].fixes[k].feature, feature)) return 1;
  return 0;
}

static int set_value(struct amm_setting *S, long v, const char *ref, char *err) {
  int ok = S->type == AMM_CHOICE ? 0 : v >= S->min && v <= S->max;
  if (S->type == AMM_CHOICE) for (int i = 0; i < S->nvalues; i++) if (S->values[i] == v) ok = 1;
  if (!ok) return E("settings: %s = %ld is not an allowed value", ref, v);
  S->value = v;
  return 0;
}

int amm_resolve(struct amm_ctx *c, const char *settings_path, char *err) {
  if (!c->build) return E("no game build selected");
  struct json *cfg = NULL;
  if (settings_path) {
    FILE *f = fopen(settings_path, "rb");
    if (f) {
      char *t = malloc(1 << 20); size_t n = t ? fread(t, 1, (1 << 20) - 1, f) : 0; fclose(f);
      if (!t) return E("out of memory");
      t[n] = 0; char jerr[160]; cfg = json_parse(t, jerr, sizeof jerr); free(t);
      if (!cfg) return E("%s: %s", settings_path, jerr);
    }
  }
  struct json *sel = json_get(cfg, "select"), *vals = json_get(cfg, "values"), *pls = json_get(cfg, "plugins");
  int rc = 0;
  for (int i = 0; i < c->nplugins; i++) {
    struct json *e = json_get(json_get(pls, c->plugins[i].id), "enabled");
    c->plugins[i].enabled = !(e && e->type == J_BOOL && !e->num);
  }

  for (int i = 0; i < c->nplugins; i++) for (int k = 0; k < c->plugins[i].nfixes; k++) c->plugins[i].fixes[k].active = 0;
  for (int fi = 0; fi < c->nfeatures && !rc; fi++) {
    const char *feature = c->features[fi];
    struct amm_fix *prov[32]; int n = amm_providers(c, feature, prov, 32);
    struct json *choice = json_get(sel, feature);
    if (choice) {
      if (choice->type != J_STR) { rc = E("settings: select.%s must be \"plugin/fix\" or \"off\"", feature); break; }
      if (!strcmp(choice->str, "off")) continue;
      struct amm_fix *F = find_fix(c, choice->str);
      if (!F) { rc = E("settings: select.%s = %s: no such installed fix", feature, choice->str); break; }
      if (strcmp(F->feature, feature)) { rc = E("settings: %s provides %s, not %s", choice->str, F->feature, feature); break; }
      if (!amm_fix_supported(F, c->build)) continue;   /* made for another game version: the choice is kept, the feature stays off here */
      if (F->plugin->enabled) F->active = 1;   /* a disabled plugin's choice leaves the feature off */
    } else {
      for (int p = 0; p < n; p++) if (prov[p]->def) { prov[p]->active = 1; break; }
    }
  }
  /* a selection for a feature the registry doesn't know is a typo worth reporting */
  if (!rc && sel) for (struct json *s = sel->child; s; s = s->next) {
    int known = 0; for (int fi = 0; fi < c->nfeatures; fi++) if (!strcmp(c->features[fi], s->key)) known = 1;
    if (!known) { rc = E("settings: select.%s: unknown feature", s->key); break; }
  }
  /* values: "plugin/fix/setting" */
  if (!rc && vals) for (struct json *v = vals->child; v && !rc; v = v->next) {
    char ref[256]; snprintf(ref, sizeof ref, "%s", v->key);
    char *last = strrchr(ref, '/');
    if (!last || v->type != J_NUM) { rc = E("settings: values.%s must be \"plugin/fix/setting\": number", v->key); break; }
    *last = 0;
    struct amm_fix *F = find_fix(c, ref); struct amm_setting *S = NULL;
    if (F) for (int i = 0; i < F->nsettings; i++) if (!strcmp(F->settings[i].id, last + 1)) S = &F->settings[i];
    if (!S) { rc = E("settings: values.%s: no such setting", v->key); break; }
    rc = set_value(S, (long)v->num, v->key, err);
  }
  /* requires / excludes between active features */
  for (int i = 0; i < c->nplugins && !rc; i++)
    for (int k = 0; k < c->plugins[i].nfixes && !rc; k++) {
      struct amm_fix *F = &c->plugins[i].fixes[k];
      if (!F->active) continue;
      for (int r = 0; r < F->nrequires && !rc; r++)
        if (!feature_active(c, F->requires[r])) rc = E("%s/%s (%s) requires %s, which is off", F->plugin->id, F->id, F->label, F->requires[r]);
      for (int x = 0; x < F->nexcludes && !rc; x++)
        if (feature_active(c, F->excludes[x])) rc = E("%s/%s (%s) cannot run together with %s", F->plugin->id, F->id, F->label, F->excludes[x]);
    }
  json_free(cfg);
  return rc;
}
