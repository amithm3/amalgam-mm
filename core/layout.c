/* Memory coordination: every byte an active fix touches is known before anything is written.
 * Patches and pinned memory are checked for overlaps; requested memory is placed in the build's free regions;
 * templates are resolved into bytes. */
#include "amm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define E(...) (snprintf(err, AMM_ERR, __VA_ARGS__), -1)
#define AMM_BASE 0x400000ULL   /* GTA VI's eboot loads at a fixed base */
#define AMM_FAR_RVA 0x80000000ULL  /* an RVA at/above this is beyond rel32 of the code: reach it through a thunk */

int amm_hex(const char *h, uint8_t *out, size_t max);

static int is_far(uint64_t rva) { return rva >= AMM_FAR_RVA; }
/* the slack trampoline that reaches a far target, or 0 if none has been reserved yet */
static uint64_t thunk_for(const struct amm_ctx *c, uint64_t target) {
  for (int i = 0; i < c->nthunks; i++) if (c->thunks[i].target == target) return c->thunks[i].at;
  return 0;
}

struct claim { uint64_t start, end; const struct amm_fix *fix; const char *what; const struct amm_patch *patch; };
struct claims { struct claim *v; int n, cap; };

static int claim_add(struct claims *cl, uint64_t s, uint64_t e, const struct amm_fix *f, const char *what) {
  if (cl->n == cl->cap) {
    int cap = cl->cap ? cl->cap * 2 : 64; struct claim *v = realloc(cl->v, (size_t)cap * sizeof *v);
    if (!v) return -1;
    cl->v = v; cl->cap = cap;
  }
  cl->v[cl->n++] = (struct claim){s, e, f, what, NULL};
  return 0;
}
/* first claim by another fix that overlaps [s, e); a fix's own ranges may overlap (a service area around its cave) */
static const struct claim *overlap(const struct claims *cl, uint64_t s, uint64_t e, const struct amm_fix *self) {
  for (int i = 0; i < cl->n; i++) if ((!self || cl->v[i].fix != self) && s < cl->v[i].end && cl->v[i].start < e) return &cl->v[i];
  return NULL;
}
static int in_region(const struct amm_region *R, int nr, enum amm_kind k, uint64_t s, uint64_t e) {
  for (int i = 0; i < nr; i++)
    if (R[i].kind == k && s >= R[i].start && e <= R[i].end) return 1;
  return 0;
}

/* target of a placeholder: "<mem>[+off]" of the same fix, or "game+0x<rva>" */
static int target(const struct amm_fix *F, const char *t, size_t tl, uint64_t *rva) {
  char buf[96]; if (tl >= sizeof buf) return -1;
  memcpy(buf, t, tl); buf[tl] = 0;
  char *plus = strchr(buf, '+'); uint64_t off = 0;
  if (plus) { *plus = 0; char *end; off = strtoull(plus + 1, &end, 0); if (*end) return -1; }
  if (!strcmp(buf, "game")) { *rva = off; return 0; }
  for (int i = 0; i < F->nmems; i++)
    if (!strcmp(F->mems[i].name, buf)) { if (off > F->mems[i].size) return -1; *rva = F->mems[i].at + off; return 0; }
  return -1;
}
static const struct amm_setting *setting(const struct amm_fix *F, const char *t, size_t tl) {
  for (int i = 0; i < F->nsettings; i++)
    if (strlen(F->settings[i].id) == tl && !strncmp(F->settings[i].id, t, tl)) return &F->settings[i];
  return NULL;
}

/* Resolves hex + placeholders at address at into out (max bytes). Placeholders:
 *   {rel32:T}       T - (field + 4): a jmp/call rel32 or a RIP displacement that ends its instruction
 *   {rel32:T,+N}    the same when N more bytes (an immediate) follow the displacement in the instruction
 *   {abs64:T}       the absolute address of T
 *   {u8:S} {u32:S}  the current value of this fix's setting S
 *   {pick:S|v=hex;v=hex;...}  the bytes listed for S's current value (e.g. a float scale per resolution)
 * T is "<memory>[+offset]" of the same fix or "game+0x<rva>". */
static int resolve(const struct amm_ctx *c, const struct amm_fix *F, const char *tmpl, uint64_t at, uint8_t *out, size_t max, char *err, const char *what) {
  size_t n = 0; const char *p = tmpl;
  while (*p) {
    if (*p == ' ') { p++; continue; }
    if (*p == '{') {
      const char *close = strchr(p, '}');
      if (!close) return E("%s/%s: %s: unclosed {", F->plugin->id, F->id, what);
      const char *colon = memchr(p, ':', (size_t)(close - p));
      if (!colon) return E("%s/%s: %s: bad placeholder", F->plugin->id, F->id, what);
      size_t kl = (size_t)(colon - p - 1); const char *arg = colon + 1; size_t al = (size_t)(close - arg);
      if (kl == 5 && !strncmp(p + 1, "rel32", 5)) {
        const char *comma = memchr(arg, ',', al); long extra = 0; size_t tl = al;
        if (comma) { tl = (size_t)(comma - arg); extra = strtol(comma + 1, NULL, 0); if (extra < 0 || extra > 15) return E("%s/%s: %s: bad rel32 tail", F->plugin->id, F->id, what); }
        uint64_t t;
        if (target(F, arg, tl, &t)) return E("%s/%s: %s: unknown target in {rel32:%.*s}", F->plugin->id, F->id, what, (int)al, arg);
        if (is_far(t)) {   /* cave landed in a far region: jump to its slack trampoline, which abs-jumps the rest */
          uint64_t th = thunk_for(c, t);
          if (!th) return E("%s/%s: %s: far target 0x%llx has no trampoline", F->plugin->id, F->id, what, (unsigned long long)t);
          t = th;
        }
        if (n + 4 > max) return E("%s/%s: %s: too long", F->plugin->id, F->id, what);
        int64_t rel = (int64_t)t - (int64_t)(at + n + 4 + (uint64_t)extra);
        if (rel < INT32_MIN || rel > INT32_MAX) return E("%s/%s: %s: rel32 out of range", F->plugin->id, F->id, what);
        uint32_t r = (uint32_t)(int32_t)rel;
        for (int i = 0; i < 4; i++) out[n++] = (uint8_t)(r >> (8 * i));
      } else if (kl == 5 && !strncmp(p + 1, "abs64", 5)) {
        uint64_t t;
        if (target(F, arg, al, &t)) return E("%s/%s: %s: unknown target in {abs64:%.*s}", F->plugin->id, F->id, what, (int)al, arg);
        if (n + 8 > max) return E("%s/%s: %s: too long", F->plugin->id, F->id, what);
        t += AMM_BASE;
        for (int i = 0; i < 8; i++) out[n++] = (uint8_t)(t >> (8 * i));
      } else if (kl == 4 && !strncmp(p + 1, "pick", 4)) {
        const char *bar = memchr(arg, '|', al);
        const struct amm_setting *S = bar ? setting(F, arg, (size_t)(bar - arg)) : NULL;
        if (!S) return E("%s/%s: %s: {pick:...} needs a setting of this fix", F->plugin->id, F->id, what);
        const char *q = bar + 1; int found = 0;
        while (q < close && !found) {
          const char *eq = memchr(q, '=', (size_t)(close - q)), *semi = memchr(q, ';', (size_t)(close - q));
          if (!semi) semi = close;
          if (!eq || eq > semi) return E("%s/%s: %s: bad {pick:...} entry", F->plugin->id, F->id, what);
          if (strtol(q, NULL, 0) == S->value) {
            char hx[512]; size_t hl = (size_t)(semi - eq - 1);
            if (hl >= sizeof hx) return E("%s/%s: %s: {pick:...} value too long", F->plugin->id, F->id, what);
            memcpy(hx, eq + 1, hl); hx[hl] = 0;
            int k = amm_hex(hx, out + n, max - n);
            if (k < 0) return E("%s/%s: %s: bad hex in {pick:...}", F->plugin->id, F->id, what);
            n += (size_t)k; found = 1;
          }
          q = semi + 1;
        }
        if (!found) return E("%s/%s: %s: no bytes listed for %s = %ld", F->plugin->id, F->id, what, S->id, S->value);
      } else if ((kl == 2 && !strncmp(p + 1, "u8", 2)) || (kl == 3 && !strncmp(p + 1, "u32", 3))) {
        const struct amm_setting *S = setting(F, arg, al);
        if (!S) return E("%s/%s: %s: unknown setting in placeholder", F->plugin->id, F->id, what);
        int w = kl == 2 ? 1 : 4;
        if (n + (size_t)w > max) return E("%s/%s: %s: too long", F->plugin->id, F->id, what);
        for (int i = 0; i < w; i++) out[n++] = (uint8_t)((unsigned long)S->value >> (8 * i));
      } else return E("%s/%s: %s: unknown placeholder {%.*s}", F->plugin->id, F->id, what, (int)(close - p - 1), p + 1);
      p = close + 1;
      continue;
    }
    const char *q = p; while (*q && *q != '{' && *q != ' ') q++;
    if ((q - p) % 2) return E("%s/%s: %s: odd number of hex digits", F->plugin->id, F->id, what);
    char hx[4096]; size_t hl = (size_t)(q - p); if (hl >= sizeof hx) return E("%s/%s: %s: too long", F->plugin->id, F->id, what);
    memcpy(hx, p, hl); hx[hl] = 0;
    int k = amm_hex(hx, out + n, max - n);
    if (k < 0) return E("%s/%s: %s: bad hex or too long", F->plugin->id, F->id, what);
    n += (size_t)k; p = q;
  }
  return (int)n;
}

static const char *fixname(const struct amm_fix *f, char *b, size_t n) { snprintf(b, n, "%s/%s (%s)", f->plugin->id, f->id, f->label); return b; }

static int identical(const struct amm_patch *a, const struct amm_patch *b) {   /* same bytes to the same bytes */
  return a->rva == b->rva && a->len == b->len && !memcmp(a->orig, b->orig, a->len) && !strchr(a->tmpl, '{') &&
         !strcmp(a->tmpl, b->tmpl);
}
/* rings of identical patches across all fixes (active or not: a revert must know about twins that stay on) */
static void link_twins(struct amm_ctx *c) {
  for (int i = 0; i < c->nplugins; i++)
    for (int k = 0; k < c->plugins[i].nfixes; k++)
      for (int x = 0; x < c->plugins[i].fixes[k].npatches; x++) {
        struct amm_patch *P = &c->plugins[i].fixes[k].patches[x];
        P->twin = NULL; P->owner = &c->plugins[i].fixes[k];
      }
  for (int i = 0; i < c->nplugins; i++)
    for (int k = 0; k < c->plugins[i].nfixes; k++)
      for (int x = 0; x < c->plugins[i].fixes[k].npatches; x++) {
        struct amm_patch *P = &c->plugins[i].fixes[k].patches[x];
        if (P->twin) continue;
        struct amm_patch *last = P;
        for (int i2 = 0; i2 < c->nplugins; i2++)
          for (int k2 = 0; k2 < c->plugins[i2].nfixes; k2++) {
            if (&c->plugins[i2].fixes[k2] == P->owner) continue;
            for (int x2 = 0; x2 < c->plugins[i2].fixes[k2].npatches; x2++) {
              struct amm_patch *Q = &c->plugins[i2].fixes[k2].patches[x2];
              if (!Q->twin && identical(P, Q)) { last->twin = Q; last = Q; }
            }
          }
        if (last != P) last->twin = P;
      }
}

int amm_layout(struct amm_ctx *c, char *err) {
  if (!c->build) return E("no game build selected");
  link_twins(c);
  const struct amm_build *B = c->build;
  struct claims cl = {0};
  int rc = 0;
  char a[200], b[200];
  /* the build's fixed slack, plus any extra regions the host mapped into the game this launch */
  c->out_of_space = 0;
  c->nthunks = 0;
  struct amm_region REG[32]; int RF[32]; int NR = 0;   /* RF[r]: region is "far" (beyond rel32: caves there need a thunk) */
  for (int i = 0; i < B->nregions && NR < 32; i++) { REG[NR] = B->regions[i]; RF[NR] = is_far(REG[NR].start); NR++; }
  for (int i = 0; i < c->nextra && NR < 32; i++) { REG[NR] = c->extra[i]; RF[NR] = is_far(REG[NR].start); NR++; }

  /* 1. fixed claims: patches and pinned memory */
  for (int i = 0; i < c->nplugins && !rc; i++)
    for (int k = 0; k < c->plugins[i].nfixes && !rc; k++) {
      struct amm_fix *F = &c->plugins[i].fixes[k];
      if (!F->active) continue;
      for (int x = 0; x < F->npatches && !rc; x++) {
        const struct amm_patch *P = &F->patches[x];
        const struct claim *o = NULL; int shared = 0;   /* the same write as a fix already on is shared, anything else clashes */
        for (int q = 0; q < cl.n && !o; q++)
          if (cl.v[q].fix != F && P->rva < cl.v[q].end && cl.v[q].start < P->rva + P->len) {
            if (cl.v[q].patch && identical(cl.v[q].patch, P)) shared = 1; else o = &cl.v[q];
          }
        if (!o && shared) continue;
        if (o) rc = E("conflict: %s and %s both change 0x%llx", fixname(F, a, sizeof a), fixname(o->fix, b, sizeof b), (unsigned long long)(P->rva > o->start ? P->rva : o->start));
        else if (claim_add(&cl, P->rva, P->rva + P->len, F, "patch")) rc = E("out of memory");
        else cl.v[cl.n - 1].patch = P;
      }
      for (int x = 0; x < F->nclaims && !rc; x++) {
        const struct amm_claim *C = &F->claims[x];
        const struct claim *o = overlap(&cl, C->rva, C->rva + C->len, F);
        if (o) rc = E("conflict: %s and %s both use 0x%llx (%s)", fixname(F, a, sizeof a), fixname(o->fix, b, sizeof b),
                      (unsigned long long)(C->rva > o->start ? C->rva : o->start), C->what ? C->what : "claim");
        else if (claim_add(&cl, C->rva, C->rva + C->len, F, C->what ? C->what : "claim")) rc = E("out of memory");
      }
      for (int x = 0; x < F->nmems && !rc; x++) {
        struct amm_mem *M = &F->mems[x];
        if (!M->pinned) continue;
        if (!in_region(REG, NR, M->kind, M->at, M->at + M->size))
          rc = E("%s: pinned memory %s at 0x%llx (%zu bytes) is outside the build's free %s regions", fixname(F, a, sizeof a), M->name, (unsigned long long)M->at, M->size, amm_kind_name(M->kind));
        else {
          const struct claim *o = overlap(&cl, M->at, M->at + M->size, F);
          if (o) rc = E("conflict: %s and %s both use memory at 0x%llx", fixname(F, a, sizeof a), fixname(o->fix, b, sizeof b), (unsigned long long)(M->at > o->start ? M->at : o->start));
          else if (claim_add(&cl, M->at, M->at + M->size, F, M->name)) rc = E("out of memory");
        }
      }
    }
  /* ranges learned to be unsafe on this console: never handed out */
  for (int a2 = 0; a2 < c->navoid && !rc; a2++)
    if (claim_add(&cl, c->avoid[a2].start, c->avoid[a2].end, NULL, "unsafe (overwritten at runtime)")) rc = E("out of memory");
  /* 2. place requested memory. Largest blocks first (best-fit-ish): the game's slack is fragmented by fixed claims,
   *    so placing big caves before small ones keeps a small cave from splitting a gap a big one then needs. */
  struct place { struct amm_fix *F; struct amm_mem *M; };
  struct place *PL = NULL; int npl = 0, cappl = 0;
  for (int i = 0; i < c->nplugins; i++)
    for (int k = 0; k < c->plugins[i].nfixes; k++) {
      struct amm_fix *F = &c->plugins[i].fixes[k];
      if (!F->active) continue;
      for (int x = 0; x < F->nmems; x++) {
        if (F->mems[x].pinned) continue;
        if (npl == cappl) { cappl = cappl ? cappl * 2 : 64; struct place *np = realloc(PL, (size_t)cappl * sizeof *np); if (!np) { free(PL); return E("out of memory"); } PL = np; }
        PL[npl].F = F; PL[npl].M = &F->mems[x]; npl++;
      }
    }
  for (int a2 = 0; a2 < npl; a2++)   /* sort by size, descending (insertion sort; npl is small) */
    for (int b2 = a2; b2 > 0 && PL[b2].M->size > PL[b2 - 1].M->size; b2--) {
      struct place t = PL[b2]; PL[b2] = PL[b2 - 1]; PL[b2 - 1] = t;
    }
  for (int pi = 0; pi < npl && !rc; pi++) {
    {
      struct amm_fix *F = PL[pi].F; struct amm_mem *M = PL[pi].M;
      {
        int placed = 0;
        /* A far region holds only position-independent (far) code -- an ordinary cave's own rel32s would break there.
         * A far/PIC cave prefers the far pool (pass 0) to conserve the scarce slack, else falls back to the slack
         * (pass 1); an ordinary cave uses only near regions. Within a pass, slack regions come first (first-fit). */
        for (int pass = 0; pass < 2 && !placed; pass++)
        for (int r = 0; r < NR && !placed; r++) {
          const struct amm_region *R = &REG[r];
          if (R->kind != M->kind) continue;
          if (M->far) { if (pass == 0 ? !RF[r] : RF[r]) continue; }   /* far mem: far regions first, then near */
          else if (RF[r]) continue;                                   /* ordinary mem: never a far region */
          uint64_t s = (R->start + M->align - 1) & ~(uint64_t)(M->align - 1);
          while (s + M->size <= R->end) {
            const struct claim *o = overlap(&cl, s, s + M->size, NULL);
            if (!o) { M->at = s; placed = 1; break; }
            s = (o->end + M->align - 1) & ~(uint64_t)(M->align - 1);
          }
        }
        if (!placed) {   /* say who holds the space, so the user knows what to turn off */
          if (M->kind == AMM_CODE) c->out_of_space = 1;
          const struct amm_fix *big[3] = {0}; uint64_t used[3] = {0};
          for (int q = 0; q < cl.n; q++) {
            const struct amm_fix *o = cl.v[q].fix; uint64_t u = 0;
            if (!o || o == F) continue;
            for (int r = 0; r < NR; r++) if (REG[r].kind == M->kind) {
              uint64_t s0 = cl.v[q].start > REG[r].start ? cl.v[q].start : REG[r].start;
              uint64_t e0 = cl.v[q].end < REG[r].end ? cl.v[q].end : REG[r].end;
              if (e0 > s0) u += e0 - s0;
            }
            if (!u) continue;
            int slot = -1;
            for (int z = 0; z < 3; z++) if (big[z] == o) slot = z;
            if (slot >= 0) { used[slot] += u; continue; }
            for (int z = 0; z < 3; z++) if (!big[z] || u > used[z]) {
              for (int y = 2; y > z; y--) { big[y] = big[y - 1]; used[y] = used[y - 1]; }
              big[z] = o; used[z] = u; break;
            }
          }
          char who[300] = ""; size_t w = 0;
          for (int z = 0; z < 3 && big[z]; z++)
            w += (size_t)snprintf(who + w, w < sizeof who ? sizeof who - w : 0, "%s%s %s (%llu B)", z ? ", " : "", big[z]->plugin->short_name, big[z]->label, (unsigned long long)used[z]);
          rc = E("%s doesn't fit: the game has no free %s space left for its %zu bytes. Most is used by %s; turn one off to make room",
                 fixname(F, a, sizeof a), amm_kind_name(M->kind), M->size, who[0] ? who : "other fixes");
        }
        else if (claim_add(&cl, M->at, M->at + M->size, F, M->name)) rc = E("out of memory");
      }
    }
  }
  free(PL);
  /* 2b. trampolines: any hook whose {rel32:T} target landed in a far region needs a 12-byte thunk in the slack
   *     (one per distinct far target). The hook's rel32 then reaches the thunk, which abs-jumps to the far cave. */
  for (int i = 0; i < c->nplugins && !rc; i++)
    for (int k = 0; k < c->plugins[i].nfixes && !rc; k++) {
      struct amm_fix *F = &c->plugins[i].fixes[k];
      if (!F->active) continue;
      for (int x = 0; x < F->npatches && !rc; x++) {
        const char *p = F->patches[x].tmpl;
        while ((p = strstr(p, "{rel32:"))) {
          const char *arg = p + 7, *close = strchr(arg, '}');
          if (!close) break;
          const char *comma = memchr(arg, ',', (size_t)(close - arg));
          size_t tl = (size_t)((comma ? comma : close) - arg);
          uint64_t t;
          if (!target(F, arg, tl, &t) && is_far(t) && !thunk_for(c, t)) {
            if (c->nthunks >= (int)(sizeof c->thunks / sizeof c->thunks[0])) { rc = E("too many far trampolines needed"); break; }
            int placed = 0;
            for (int r = 0; r < NR && !placed; r++) {   /* reserve 12 bytes in a near code region (slack) */
              if (REG[r].kind != AMM_CODE || RF[r]) continue;
              uint64_t s = REG[r].start;
              while (s + AMM_THUNK_LEN <= REG[r].end) {
                const struct claim *o = overlap(&cl, s, s + AMM_THUNK_LEN, NULL);
                if (!o) { c->thunks[c->nthunks++] = (struct amm_thunk){t, s}; placed = 1; break; }
                s = o->end;
              }
            }
            if (!placed) { c->out_of_space = 1; rc = E("%s: no slack left for a %d-byte trampoline to reach the far cave pool", fixname(F, a, sizeof a), AMM_THUNK_LEN); }
            else if (claim_add(&cl, c->thunks[c->nthunks - 1].at, c->thunks[c->nthunks - 1].at + AMM_THUNK_LEN, F, "trampoline")) rc = E("out of memory");
          }
          p = close + 1;
        }
      }
    }
  /* 3. resolve templates now that every address is known */
  for (int i = 0; i < c->nplugins && !rc; i++)
    for (int k = 0; k < c->plugins[i].nfixes && !rc; k++) {
      struct amm_fix *F = &c->plugins[i].fixes[k];
      if (!F->active) continue;
      for (int x = 0; x < F->nmems && !rc; x++) {
        struct amm_mem *M = &F->mems[x];
        free(M->bytes); M->bytes = calloc(1, M->size);
        if (!M->bytes) { rc = E("out of memory"); break; }
        if (M->init) {
          char what[96]; snprintf(what, sizeof what, "memory %s", M->name);
          int n = resolve(c, F, M->init, M->at, M->bytes, M->size, err, what);
          if (n < 0) rc = -1;
        }
      }
      for (int x = 0; x < F->npatches && !rc; x++) {
        struct amm_patch *P = &F->patches[x];
        free(P->bytes); P->bytes = malloc(P->len + 16);
        if (!P->bytes) { rc = E("out of memory"); break; }
        char what[96]; snprintf(what, sizeof what, "patch at 0x%llx", (unsigned long long)P->rva);
        int n = resolve(c, F, P->tmpl, P->rva, P->bytes, P->len + 16, err, what);
        if (n < 0) rc = -1;
        else if ((size_t)n != P->len) rc = E("%s/%s: %s: new is %d bytes, orig is %zu", F->plugin->id, F->id, what, n, P->len);
        else if (!memcmp(P->bytes, P->orig, P->len)) rc = E("%s/%s: %s: new equals orig", F->plugin->id, F->id, what);
      }
      for (int x = 0; x < F->nsettings && !rc; x++) {
        const struct amm_setting *S = &F->settings[x];
        uint64_t t;
        if (S->slot && target(F, S->slot, strlen(S->slot), &t)) rc = E("%s/%s: setting %s delivers to unknown slot %s", F->plugin->id, F->id, S->id, S->slot);
      }
    }
  /* 4. inactive fixes whose bytes don't depend on placed memory: resolve them too, so a running game's state can be
   *    read for every fix (a live "off" must recognise the "on" bytes it is turning off) */
  for (int i = 0; i < c->nplugins && !rc; i++)
    for (int k = 0; k < c->plugins[i].nfixes && !rc; k++) {
      struct amm_fix *F = &c->plugins[i].fixes[k];
      if (F->active || F->nmems) continue;
      for (int x = 0; x < F->npatches && !rc; x++) {
        struct amm_patch *P = &F->patches[x];
        free(P->bytes); P->bytes = malloc(P->len + 16);
        if (!P->bytes) { rc = E("out of memory"); break; }
        char what[96]; snprintf(what, sizeof what, "patch at 0x%llx", (unsigned long long)P->rva);
        int n = resolve(c, F, P->tmpl, P->rva, P->bytes, P->len + 16, err, what);
        if (n < 0) rc = -1;
        else if ((size_t)n != P->len) rc = E("%s/%s: %s: new is %d bytes, orig is %zu", F->plugin->id, F->id, what, n, P->len);
      }
    }
  free(cl.v);
  return rc;
}
