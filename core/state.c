/* The state a UI renders: built from the manifests, so the settings page is never hand-written. */
#include "amm.h"
#include "json.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct json *str(const char *s) { return json_new_str(s ? s : ""); }
static struct json *boolean(int v) { struct json *j = json_new(J_BOOL); if (j) j->num = v != 0; return j; }
static struct json *push(struct json *arr, struct json *v) {
  if (!arr || !v) { json_free(v); return NULL; }
  struct json **p = &arr->child; while (*p) p = &(*p)->next;
  *p = v; return v;
}

static struct json *setting_json(const struct amm_setting *S) {
  struct json *o = json_new(J_OBJ);
  json_set(o, "id", str(S->id)); json_set(o, "label", str(S->label)); json_set(o, "description", str(S->desc));
  json_set(o, "type", str(S->type == AMM_BOOL ? "bool" : S->type == AMM_CHOICE ? "choice" : "range"));
  json_set(o, "value", json_new_num((double)S->value)); json_set(o, "default", json_new_num((double)S->def));
  json_set(o, "apply", str(amm_apply_name(S->apply)));
  if (S->type == AMM_RANGE) { json_set(o, "min", json_new_num((double)S->min)); json_set(o, "max", json_new_num((double)S->max)); }
  if (S->type == AMM_CHOICE) {
    struct json *v = json_set(o, "values", json_new(J_ARR)), *n = S->names ? json_set(o, "names", json_new(J_ARR)) : NULL;
    for (int i = 0; i < S->nvalues; i++) { push(v, json_new_num((double)S->values[i])); if (n) push(n, str(S->names[i])); }
  }
  return o;
}

char *amm_state_json(const struct amm_ctx *c) {
  struct json *root = json_new(J_OBJ);
  json_set(root, "standard", json_new_num(AMM_STANDARD));
  if (c->build) { struct json *b = json_obj(root, "build"); json_set(b, "id", str(c->build->id)); json_set(b, "title", str(c->build->title)); }
  struct json *fs = json_set(root, "features", json_new(J_ARR));
  for (int fi = 0; fi < c->nfeatures; fi++) {
    struct amm_fix *prov[32]; int n = amm_providers(c, c->features[fi], prov, 32);
    struct json *f = push(fs, json_new(J_OBJ));
    json_set(f, "id", str(c->features[fi])); json_set(f, "label", str(c->feature_labels[fi])); json_set(f, "category", str(c->feature_cats[fi]));
    struct json *active = json_set(f, "active", json_new(J_NULL)), *ps = json_set(f, "providers", json_new(J_ARR));
    (void)active;
    for (int p = 0; p < n; p++) {
      const struct amm_fix *F = prov[p]; char ref[160];
      snprintf(ref, sizeof ref, "%s/%s", F->plugin->id, F->id);
      if (F->active) json_set(f, "active", str(ref));
      struct json *o = push(ps, json_new(J_OBJ));
      json_set(o, "ref", str(ref)); json_set(o, "plugin", str(F->plugin->id)); json_set(o, "label", str(F->label));
      json_set(o, "by", str(F->author ? F->author : F->plugin->author)); json_set(o, "description", str(F->desc));
      json_set(o, "apply", str(amm_apply_name(F->apply))); json_set(o, "default", boolean(F->def));
      if (F->service_elf) {
        struct json *sv = json_obj(o, "service");
        json_set(sv, "elf", str(F->service_elf)); json_set(sv, "source", str(F->service_source));
        json_set(sv, "ready", boolean(F->service_ready)); json_set(sv, "claims", json_new_num(F->nclaims));
      }
      struct json *ss = json_set(o, "settings", json_new(J_ARR));
      for (int s = 0; s < F->nsettings; s++) push(ss, setting_json(&F->settings[s]));
    }
  }
  struct json *pl = json_set(root, "plugins", json_new(J_ARR));
  for (int i = 0; i < c->nplugins; i++) {
    const struct amm_plugin *P = &c->plugins[i];
    struct json *o = push(pl, json_new(J_OBJ));
    json_set(o, "id", str(P->id)); json_set(o, "name", str(P->name)); json_set(o, "short", str(P->short_name)); json_set(o, "author", str(P->author));
    json_set(o, "version", str(P->version)); json_set(o, "license", str(P->license)); json_set(o, "credits", str(P->credits));
    json_set(o, "enabled", boolean(P->enabled)); json_set(o, "supported", boolean(amm_supports(P, c->build)));
    struct json *bs = json_set(o, "builds", json_new(J_ARR));
    for (int b = 0; b < P->nbuilds; b++) push(bs, str(P->builds[b]));
    struct json *fx = json_set(o, "fixes", json_new(J_ARR));
    for (int k = 0; k < P->nfixes; k++) {
      struct json *x = push(fx, json_new(J_OBJ));
      char ref[160]; snprintf(ref, sizeof ref, "%s/%s", P->id, P->fixes[k].id);
      json_set(x, "ref", str(ref)); json_set(x, "label", str(P->fixes[k].label)); json_set(x, "feature", str(P->fixes[k].feature));
      json_set(x, "active", boolean(P->fixes[k].active));
    }
  }
  char *out = json_dump(root);
  json_free(root);
  return out;
}
