/* Transactional apply: check everything first, write with read-back, roll back all of it on any failure. */
#include "amm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define E(...) (snprintf(err, AMM_ERR, __VA_ARGS__), -1)
#define AMM_BASE 0x400000ULL

/* movabs rax, target+base ; jmp rax  -- a 12-byte absolute jump that reaches a cave anywhere in the address space */
void amm_thunk_bytes(uint64_t target, uint8_t out[AMM_THUNK_LEN]) {
  uint64_t a = target + AMM_BASE;
  out[0] = 0x48; out[1] = 0xb8;
  for (int i = 0; i < 8; i++) out[2 + i] = (uint8_t)(a >> (8 * i));
  out[10] = 0xff; out[11] = 0xe0;
}

struct undo { uint64_t rva; size_t len; uint8_t *old; };
struct journal { struct undo *v; int n, cap; };

static int put(const struct amm_mem_io *io, struct journal *j, uint64_t rva, const uint8_t *b, size_t n) {
  if (j->n == j->cap) {
    int cap = j->cap ? j->cap * 2 : 64; struct undo *v = realloc(j->v, (size_t)cap * sizeof *v);
    if (!v) return -1;
    j->v = v; j->cap = cap;
  }
  uint8_t *old = malloc(n), *chk = malloc(n);
  if (!old || !chk || io->read(io->user, rva, old, n)) { free(old); free(chk); return -1; }
  j->v[j->n++] = (struct undo){rva, n, old};
  int bad = io->write(io->user, rva, b, n) || io->read(io->user, rva, chk, n) || memcmp(chk, b, n);
  free(chk);
  return bad ? -1 : 0;
}
static void rollback(const struct amm_mem_io *io, struct journal *j) {
  while (j->n) { struct undo *u = &j->v[--j->n]; io->write(io->user, u->rva, u->old, u->len); free(u->old); }
}
static void forget(struct journal *j) { for (int i = 0; i < j->n; i++) free(j->v[i].old); free(j->v); }

static int all_free(const uint8_t *b, size_t n) {   /* zero fill, or int3 padding in code */
  int z = 1, cc = 1;
  for (size_t i = 0; i < n; i++) { if (b[i]) z = 0; if (b[i] != 0xcc) cc = 0; }
  return z || cc;
}

static int twin_active(const struct amm_patch *P) {   /* another fix that is on writes these same bytes */
  for (const struct amm_patch *t = P->twin; t && t != P; t = t->twin) if (t->owner && t->owner->active) return 1;
  return 0;
}

int amm_fix_state(const struct amm_fix *F, const struct amm_mem_io *io) {
  int orig = 1, done = 1, held = 0;
  for (int i = 0; i < F->npatches; i++) {
    const struct amm_patch *P = &F->patches[i]; uint8_t buf[4096];
    if (P->len > sizeof buf || io->read(io->user, P->rva, buf, P->len)) return -1;
    int is_new = P->bytes && !memcmp(buf, P->bytes, P->len);
    if (is_new && twin_active(P)) { held++; continue; }   /* written for another fix too: says nothing about this one */
    if (memcmp(buf, P->orig, P->len)) orig = 0;
    if (!is_new) done = 0;
  }
  if (held && held == F->npatches && !F->nmems) return F->active ? 1 : 0;   /* only shared bytes: follow the selection */
  for (int i = 0; i < F->nmems && done; i++) {
    const struct amm_mem *M = &F->mems[i]; uint8_t *buf = malloc(M->size);
    if (!buf || io->read(io->user, M->at, buf, M->size)) { free(buf); return -1; }
    if (!M->bytes || memcmp(buf, M->bytes, M->size)) done = 0;
    free(buf);
  }
  if (!F->npatches && !F->nmems) {   /* service-only fix: the host can only say whether its claims are still stock */
    for (int i = 0; i < F->nclaims; i++) {
      const struct amm_claim *C = &F->claims[i]; uint8_t buf[4096];
      if (!C->orig) continue;
      if (C->len > sizeof buf || io->read(io->user, C->rva, buf, C->len) || memcmp(buf, C->orig, C->len)) return -1;
    }
    return 0;
  }
  if (!F->npatches) return done ? 1 : 0;   /* memory-only fix: "stock" means not ours yet */
  return done ? 1 : orig ? 0 : -1;
}

static int write_slots(const struct amm_fix *F, const struct amm_mem_io *io, struct journal *j, char *err) {
  for (int s = 0; s < F->nsettings; s++) {
    const struct amm_setting *S = &F->settings[s];
    if (!S->slot) continue;
    char name[96]; snprintf(name, sizeof name, "%s", S->slot);
    char *plus = strchr(name, '+'); uint64_t off = plus ? strtoull(plus + 1, NULL, 0) : 0;
    if (plus) *plus = 0;
    for (int m = 0; m < F->nmems; m++) if (!strcmp(F->mems[m].name, name)) {
      uint32_t v = (uint32_t)S->value; uint8_t b[4];
      for (int i = 0; i < 4; i++) b[i] = (uint8_t)(v >> (8 * i));
      if (off + 4 > F->mems[m].size || put(io, j, F->mems[m].at + off, b, 4))
        return E("%s/%s: could not deliver setting %s", F->plugin->id, F->id, S->id);
    }
  }
  return 0;
}

int amm_apply(struct amm_ctx *c, const struct amm_mem_io *io, char *err) {
  /* 1. check: every active fix is stock or already applied, and its memory is free or already ours */
  for (int i = 0; i < c->nplugins; i++)
    for (int k = 0; k < c->plugins[i].nfixes; k++) {
      const struct amm_fix *F = &c->plugins[i].fixes[k];
      if (!F->active) continue;
      for (int x = 0; x < F->nclaims; x++) {   /* the service will write these: they must be stock at launch */
        const struct amm_claim *C = &F->claims[x]; uint8_t buf[4096];
        if (!C->orig) continue;
        if (C->len > sizeof buf || io->read(io->user, C->rva, buf, C->len) || memcmp(buf, C->orig, C->len))
          return E("%s/%s (%s): 0x%llx (%s) is not the game's stock code; another tool changed it, so the service would not be safe; nothing written",
                   F->plugin->id, F->id, F->label, (unsigned long long)C->rva, C->what ? C->what : "claim");
      }
      int st = amm_fix_state(F, io);
      if (st == 1) continue;
      for (int x = 0; x < F->npatches; x++) {
        const struct amm_patch *P = &F->patches[x]; uint8_t buf[4096];
        if (io->read(io->user, P->rva, buf, P->len)) return E("%s/%s: cannot read 0x%llx", F->plugin->id, F->id, (unsigned long long)P->rva);
        if (memcmp(buf, P->orig, P->len) && memcmp(buf, P->bytes, P->len))
          return E("%s/%s (%s): the game code at 0x%llx is neither stock nor this fix (another tool, or another game version); nothing written",
                   F->plugin->id, F->id, F->label, (unsigned long long)P->rva);
      }
      for (int x = 0; x < F->nmems; x++) {
        const struct amm_mem *M = &F->mems[x]; uint8_t *buf = malloc(M->size);
        int bad = !buf || io->read(io->user, M->at, buf, M->size);
        int ok = !bad && (all_free(buf, M->size) || !memcmp(buf, M->bytes, M->size));
        free(buf);
        if (!ok) return E("%s/%s (%s): memory at 0x%llx is in use by something else; nothing written",
                          F->plugin->id, F->id, F->label, (unsigned long long)M->at);
      }
    }
  /* 1b. the slack slots the layout reserved for far-cave trampolines must be free or already our thunk */
  for (int t = 0; t < c->nthunks; t++) {
    uint8_t buf[AMM_THUNK_LEN], want[AMM_THUNK_LEN]; amm_thunk_bytes(c->thunks[t].target, want);
    if (io->read(io->user, c->thunks[t].at, buf, AMM_THUNK_LEN)) return E("cannot read trampoline slot 0x%llx", (unsigned long long)c->thunks[t].at);
    if (!all_free(buf, AMM_THUNK_LEN) && memcmp(buf, want, AMM_THUNK_LEN))
      return E("trampoline slot 0x%llx is in use by something else; nothing written", (unsigned long long)c->thunks[t].at);
  }
  /* 2. write: memory, then trampolines, then the patches that jump through them into the caves */
  struct journal j = {0};
  for (int i = 0; i < c->nplugins; i++)
    for (int k = 0; k < c->plugins[i].nfixes; k++) {
      const struct amm_fix *F = &c->plugins[i].fixes[k];
      if (!F->active) continue;
      for (int x = 0; x < F->nmems; x++)
        if (put(io, &j, F->mems[x].at, F->mems[x].bytes, F->mems[x].size)) {
          rollback(io, &j); forget(&j);
          return E("%s/%s: writing memory %s failed; everything rolled back", F->plugin->id, F->id, F->mems[x].name);
        }
      if (write_slots(F, io, &j, err)) { rollback(io, &j); forget(&j); return -1; }
    }
  for (int t = 0; t < c->nthunks; t++) {
    uint8_t b[AMM_THUNK_LEN]; amm_thunk_bytes(c->thunks[t].target, b);
    if (put(io, &j, c->thunks[t].at, b, AMM_THUNK_LEN)) {
      rollback(io, &j); forget(&j);
      return E("writing trampoline at 0x%llx failed; everything rolled back", (unsigned long long)c->thunks[t].at);
    }
  }
  for (int i = 0; i < c->nplugins; i++)
    for (int k = 0; k < c->plugins[i].nfixes; k++) {
      const struct amm_fix *F = &c->plugins[i].fixes[k];
      if (!F->active) continue;
      for (int x = 0; x < F->npatches; x++)
        if (put(io, &j, F->patches[x].rva, F->patches[x].bytes, F->patches[x].len)) {
          rollback(io, &j); forget(&j);
          return E("%s/%s: writing 0x%llx failed; everything rolled back", F->plugin->id, F->id, (unsigned long long)F->patches[x].rva);
        }
    }
  forget(&j);
  return 0;
}

int amm_revert(struct amm_ctx *c, const struct amm_mem_io *io, char *err) {
  struct journal j = {0};
  for (int i = c->nplugins - 1; i >= 0; i--)
    for (int k = c->plugins[i].nfixes - 1; k >= 0; k--) {
      const struct amm_fix *F = &c->plugins[i].fixes[k];
      if (!F->active || amm_fix_state(F, io) != 1) continue;
      for (int x = 0; x < F->npatches; x++)   /* patches first: nothing may jump into memory being cleared */
        if (put(io, &j, F->patches[x].rva, F->patches[x].orig, F->patches[x].len)) {
          rollback(io, &j); forget(&j); return E("%s/%s: revert failed at 0x%llx; rolled back", F->plugin->id, F->id, (unsigned long long)F->patches[x].rva);
        }
      for (int x = 0; x < F->nmems; x++) {
        uint8_t *z = calloc(1, F->mems[x].size);
        int bad = !z || put(io, &j, F->mems[x].at, z, F->mems[x].size);
        free(z);
        if (bad) { rollback(io, &j); forget(&j); return E("%s/%s: clearing memory %s failed; rolled back", F->plugin->id, F->id, F->mems[x].name); }
      }
    }
  /* the far-cave trampolines: nothing jumps through them now (patches are back to stock), so clear the slack slots */
  for (int t = 0; t < c->nthunks; t++) {
    uint8_t z[AMM_THUNK_LEN] = {0};
    if (put(io, &j, c->thunks[t].at, z, AMM_THUNK_LEN)) { rollback(io, &j); forget(&j); return E("clearing trampoline at 0x%llx failed; rolled back", (unsigned long long)c->thunks[t].at); }
  }
  forget(&j);
  return 0;
}

/* One fix on its own (live toggles): the same checks and rollback as amm_apply, for this fix only. */
int amm_fix_apply(const struct amm_fix *F, const struct amm_mem_io *io, char *err) {
  int st = amm_fix_state(F, io);
  if (st == 1) return 0;
  if (st < 0) return E("%s/%s (%s): the game code is neither stock nor this fix; left as is", F->plugin->id, F->id, F->label);
  for (int x = 0; x < F->nmems; x++) {
    const struct amm_mem *M = &F->mems[x]; uint8_t *buf = malloc(M->size);
    int ok = buf && !io->read(io->user, M->at, buf, M->size) && (all_free(buf, M->size) || !memcmp(buf, M->bytes, M->size));
    free(buf);
    if (!ok) return E("%s/%s (%s): memory at 0x%llx is in use by something else; left as is", F->plugin->id, F->id, F->label, (unsigned long long)M->at);
  }
  struct journal j = {0};
  for (int x = 0; x < F->nmems; x++)
    if (put(io, &j, F->mems[x].at, F->mems[x].bytes, F->mems[x].size)) { rollback(io, &j); forget(&j); return E("%s/%s: write failed; rolled back", F->plugin->id, F->id); }
  if (write_slots(F, io, &j, err)) { rollback(io, &j); forget(&j); return -1; }
  for (int x = 0; x < F->npatches; x++)
    if (put(io, &j, F->patches[x].rva, F->patches[x].bytes, F->patches[x].len)) { rollback(io, &j); forget(&j); return E("%s/%s: write failed at 0x%llx; rolled back", F->plugin->id, F->id, (unsigned long long)F->patches[x].rva); }
  forget(&j);
  return 0;
}

int amm_fix_revert(const struct amm_fix *F, const struct amm_mem_io *io, char *err) {
  int st = amm_fix_state(F, io);
  if (st == 0) return 0;
  if (st < 0) return E("%s/%s (%s): the game code is neither stock nor this fix; left as is", F->plugin->id, F->id, F->label);
  struct journal j = {0};
  for (int x = 0; x < F->npatches; x++)
    if (!twin_active(&F->patches[x]) &&   /* still needed by another fix that is on: stays */
        put(io, &j, F->patches[x].rva, F->patches[x].orig, F->patches[x].len)) { rollback(io, &j); forget(&j); return E("%s/%s: revert failed; rolled back", F->plugin->id, F->id); }
  for (int x = 0; x < F->nmems; x++) {
    uint8_t *z = calloc(1, F->mems[x].size);
    int bad = !z || put(io, &j, F->mems[x].at, z, F->mems[x].size);
    free(z);
    if (bad) { rollback(io, &j); forget(&j); return E("%s/%s: clearing memory failed; rolled back", F->plugin->id, F->id); }
  }
  forget(&j);
  return 0;
}
