/* ammcheck: validate plugins offline, against the registry and optionally a dump of the game's memory.
 *
 *   ammcheck [-r registry] [-p plugins] [-s settings.json] [-b build | -i image] [--apply] [--schema]
 *
 * -i image   a memory image of the game indexed by RVA; the build is detected from its fingerprint and every
 *            active fix is checked against the real bytes. Writes never touch the file (an overlay keeps them).
 * --apply    with -i: apply all active fixes, verify, revert, verify again (the host's transaction, offline).
 * --schema   print the generated settings page (features, providers, settings) as JSON. */
#include "../core/amm.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct seg { uint64_t rva; size_t len; uint8_t *b; };
struct image { int fd; struct seg *v; int n, cap; };

static int img_read(void *u, uint64_t rva, void *buf, size_t n) {
  struct image *im = u;
  if (pread(im->fd, buf, n, (off_t)rva) != (ssize_t)n) return -1;
  for (int i = 0; i < im->n; i++) {   /* overlay, oldest first */
    struct seg *s = &im->v[i];
    uint64_t lo = s->rva > rva ? s->rva : rva, hi = s->rva + s->len < rva + n ? s->rva + s->len : rva + n;
    if (lo < hi) memcpy((uint8_t *)buf + (lo - rva), s->b + (lo - s->rva), hi - lo);
  }
  return 0;
}
static int img_write(void *u, uint64_t rva, const void *buf, size_t n) {
  struct image *im = u;
  if (im->n == im->cap) { im->cap = im->cap ? im->cap * 2 : 64; im->v = realloc(im->v, (size_t)im->cap * sizeof *im->v); }
  uint8_t *b = malloc(n); memcpy(b, buf, n);
  im->v[im->n++] = (struct seg){rva, n, b};
  return 0;
}

static void jstr(const char *s) {
  putchar('"');
  for (; s && *s; s++) { if (*s == '"' || *s == '\\') putchar('\\'); putchar(*s); }
  putchar('"');
}

static void schema(struct amm_ctx *c) {
  printf("{\"build\":"); jstr(c->build->id); printf(",\"features\":[");
  int first = 1;
  for (int fi = 0; fi < c->nfeatures; fi++) {
    struct amm_fix *prov[32]; int n = amm_providers(c, c->features[fi], prov, 32);
    if (!n) continue;
    printf("%s\n {\"feature\":", first ? "" : ","); jstr(c->features[fi]); first = 0;
    printf(",\"providers\":[");
    for (int p = 0; p < n; p++) {
      struct amm_fix *F = prov[p];
      printf("%s\n  {\"ref\":\"%s/%s\",\"label\":", p ? "," : "", F->plugin->id, F->id); jstr(F->label);
      printf(",\"by\":"); jstr(F->plugin->author);
      printf(",\"description\":"); jstr(F->desc ? F->desc : "");
      printf(",\"apply\":\"%s\",\"active\":%s,\"settings\":[", amm_apply_name(F->apply), F->active ? "true" : "false");
      for (int s = 0; s < F->nsettings; s++) {
        struct amm_setting *S = &F->settings[s];
        printf("%s{\"id\":", s ? "," : ""); jstr(S->id); printf(",\"label\":"); jstr(S->label);
        printf(",\"type\":\"%s\",\"value\":%ld,\"default\":%ld", S->type == AMM_BOOL ? "bool" : S->type == AMM_CHOICE ? "choice" : "range", S->value, S->def);
        if (S->type == AMM_RANGE) printf(",\"min\":%ld,\"max\":%ld", S->min, S->max);
        if (S->type == AMM_CHOICE) {
          printf(",\"values\":["); for (int v = 0; v < S->nvalues; v++) printf("%s%ld", v ? "," : "", S->values[v]); printf("]");
          if (S->names) { printf(",\"names\":["); for (int v = 0; v < S->nvalues; v++) { if (v) putchar(','); jstr(S->names[v]); } printf("]"); }
        }
        printf(",\"apply\":\"%s\"}", amm_apply_name(S->apply));
      }
      printf("]}");
    }
    printf("]}");
  }
  printf("\n]}\n");
}

int main(int argc, char **argv) {
  const char *reg = "registry", *plugins = "plugins", *settings = NULL, *build = NULL, *image = NULL;
  int do_apply = 0, do_schema = 0; const char *state_of = NULL;
  struct amm_ctx c = {0};
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-r") && i + 1 < argc) reg = argv[++i];
    else if (!strcmp(argv[i], "-p") && i + 1 < argc) plugins = argv[++i];
    else if (!strcmp(argv[i], "-s") && i + 1 < argc) settings = argv[++i];
    else if (!strcmp(argv[i], "-b") && i + 1 < argc) build = argv[++i];
    else if (!strcmp(argv[i], "-i") && i + 1 < argc) image = argv[++i];
    else if (!strcmp(argv[i], "--apply")) do_apply = 1;
    else if (!strcmp(argv[i], "--schema")) do_schema = 1;
    else if (!strcmp(argv[i], "--avoid") && i + 1 < argc && c.navoid < 32) {   /* start-end: as the host learns them */
      char *dash = strchr(argv[++i], '-');
      if (dash) { c.avoid[c.navoid].start = strtoull(argv[i], NULL, 0); c.avoid[c.navoid].end = strtoull(dash + 1, NULL, 0); c.navoid++; }
    }
    else if (!strcmp(argv[i], "--extra") && i + 1 < argc && c.nextra < 4) {   /* start-end: runtime exec memory the host maps in */
      char *dash = strchr(argv[++i], '-');
      if (dash) { c.extra[c.nextra].kind = AMM_CODE; c.extra[c.nextra].start = strtoull(argv[i], NULL, 0); c.extra[c.nextra].end = strtoull(dash + 1, NULL, 0); c.nextra++; }
    }
    else if (!strcmp(argv[i], "--state-of") && i + 1 < argc) state_of = argv[++i];
    else { fprintf(stderr, "usage: ammcheck [-r registry] [-p plugins] [-s settings.json] [-b build | -i image] [--apply] [--schema]\n"); return 2; }
  }
  char err[AMM_ERR] = "";
  struct image im = {-1, NULL, 0, 0};
  struct amm_mem_io io = {&im, img_read, img_write};
  int rc = 1;
  if (amm_load_registry(&c, reg, err) || amm_load_plugins(&c, plugins, err)) goto out;
  if (image) {
    im.fd = open(image, O_RDONLY);
    if (im.fd < 0) { snprintf(err, sizeof err, "%s: cannot open", image); goto out; }
    if (amm_detect_build(&c, &io, err)) goto out;
  } else if (amm_select_build(&c, build ? build : c.builds[0].id, err)) goto out;
  if (amm_resolve(&c, settings, err) || amm_layout(&c, err)) goto out;

  if (do_schema) { schema(&c); rc = 0; goto out; }
  if (state_of) {   /* write the fix's "on" bytes into the overlay, then ask its state: what the host's live "off" relies on */
    for (int i = 0; i < c.nplugins; i++) for (int k = 0; k < c.plugins[i].nfixes; k++) {
      struct amm_fix *F = &c.plugins[i].fixes[k]; char ref[160];
      snprintf(ref, sizeof ref, "%s/%s", F->plugin->id, F->id);
      if (strcmp(ref, state_of)) continue;
      if (!image) { snprintf(err, sizeof err, "--state-of needs -i image"); goto out; }
      for (int x = 0; x < F->npatches; x++) if (!F->patches[x].bytes || img_write(&im, F->patches[x].rva, F->patches[x].bytes, F->patches[x].len)) { snprintf(err, sizeof err, "%s: bytes not resolved", ref); goto out; }
      printf("%s: %s\n", ref, amm_fix_state(F, &io) == 1 ? "applied" : "NOT recognised");
      rc = 0; goto out;
    }
    snprintf(err, sizeof err, "%s: no such fix", state_of); goto out;
  }

  printf("build %s (%s)%s\n", c.build->id, c.build->title ? c.build->title : "", image ? ", detected from the image" : "");
  printf("%d plugins:\n", c.nplugins);
  for (int i = 0; i < c.nplugins; i++)
    printf("  %-18s %s %s by %s, %s%s\n", c.plugins[i].id, c.plugins[i].name, c.plugins[i].version ? c.plugins[i].version : "",
           c.plugins[i].author, c.plugins[i].license, amm_supports(&c.plugins[i], c.build) ? "" : "  [does not support this build]");
  printf("features:\n");
  for (int fi = 0; fi < c.nfeatures; fi++) {
    struct amm_fix *prov[32]; int n = amm_providers(&c, c.features[fi], prov, 32);
    if (!n) continue;
    printf("  %-24s", c.features[fi]);
    int any = 0;
    for (int p = 0; p < n; p++) { printf(" %s%s/%s", prov[p]->active ? "*" : " ", prov[p]->plugin->id, prov[p]->id); any |= prov[p]->active; }
    printf("%s\n", any ? "" : "   (off)");
  }
  printf("layout:\n");
  for (int i = 0; i < c.nplugins; i++)
    for (int k = 0; k < c.plugins[i].nfixes; k++) {
      struct amm_fix *F = &c.plugins[i].fixes[k];
      if (!F->active) continue;
      printf("  %s/%s: %d patch%s, %s", F->plugin->id, F->id, F->npatches, F->npatches == 1 ? "" : "es", amm_apply_name(F->apply));
      if (F->service_elf) printf("; service %s%s, %d claims", F->service_elf, F->service_ready ? "" : " (not installed)", F->nclaims);
      for (int m = 0; m < F->nmems; m++) printf("; %s %s %zu B at 0x%llx%s", F->mems[m].name, amm_kind_name(F->mems[m].kind), F->mems[m].size, (unsigned long long)F->mems[m].at, F->mems[m].pinned ? " (pinned)" : "");
      if (image) { int st = amm_fix_state(F, &io); printf("; in image: %s", st == 1 ? "applied" : st == 0 ? "stock" : "NEITHER stock nor applied"); }
      printf("\n");
    }
  for (int t = 0; t < c.nthunks; t++)
    printf("  trampoline at 0x%llx -> far cave 0x%llx\n", (unsigned long long)c.thunks[t].at, (unsigned long long)c.thunks[t].target);
  if (do_apply) {
    if (!image) { snprintf(err, sizeof err, "--apply needs -i image"); goto out; }
    if (amm_apply(&c, &io, err)) goto out;
    for (int i = 0; i < c.nplugins; i++) for (int k = 0; k < c.plugins[i].nfixes; k++)
      if (c.plugins[i].fixes[k].active && (c.plugins[i].fixes[k].npatches || c.plugins[i].fixes[k].nmems) && amm_fix_state(&c.plugins[i].fixes[k], &io) != 1) { snprintf(err, sizeof err, "%s/%s not applied after apply", c.plugins[i].id, c.plugins[i].fixes[k].id); goto out; }
    printf("apply: %d writes, every active fix verified\n", im.n);
    if (amm_revert(&c, &io, err)) goto out;
    for (int i = 0; i < c.nplugins; i++) for (int k = 0; k < c.plugins[i].nfixes; k++)
      if (c.plugins[i].fixes[k].active && (c.plugins[i].fixes[k].npatches || c.plugins[i].fixes[k].nmems) && amm_fix_state(&c.plugins[i].fixes[k], &io) == 1) { snprintf(err, sizeof err, "%s/%s still applied after revert", c.plugins[i].id, c.plugins[i].fixes[k].id); goto out; }
    printf("revert: every active fix back to stock\n");
  }
  rc = 0;
out:
  if (rc) fprintf(stderr, "error: %s\n", err);
  if (im.fd >= 0) close(im.fd);
  for (int i = 0; i < im.n; i++) free(im.v[i].b);
  free(im.v);
  amm_free(&c);
  return rc;
}
