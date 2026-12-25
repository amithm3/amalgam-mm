/* Amalgam Mod Manager host for the PS5 (v0: byte fixes; services come later).
 *
 * - Seeds /data/amalgam-mm/ with the registry (every start) and the bundled plugins (first start only, so an uninstall
 *   sticks).
 * - Serves the manager UI and API on port 6170 (every interface) from a second thread.
 * - Watches for GTA VI. As it starts, once its code is mapped, the game is stopped once, the chosen fixes are applied
 *   as one transaction (checked, verified, rolled back on failure) and the game is resumed.
 * - While it runs, a change made in the UI switches live fixes on or off at once; the rest apply at the next launch.
 *
 * Console routines (game lookup, code-page writes, notifications) follow Amalgam / gk-lzp-lsfg / LPZ Framegen. */
#include "../server.h"
#include "../../core/json.h"
#include "app_info.h"
#include "bundle.h"
#include "tab.h"
#include "engine.h"
#include "xmem.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <time.h>
#include <unistd.h>
#include <ps5/kernel.h>

int sceKernelGetAppInfo(pid_t pid, app_info_t *info);
int sceNotificationSend(int userId, bool isLogged, const char *payload);
int sceKernelSetProcessName(const char *name);

#define BASE 0x400000ULL
#define DIR_DATA "/data/amalgam-mm"
#define PORT 6170
#ifndef AMM_VERSION
#define AMM_VERSION "dev"
#endif

static struct amm_server g_srv;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pid_t g_pid;          /* the running game the host patched, 0 when none */
/* Changes are collected per feature and notified once, 4 s after the last one (a slider moved step by step, or
 * several rows changed in a row, make one message). The latest result per feature wins. */
enum { R_NOW = 1, R_LATER = 2, R_FAILED = 3 };
struct pend_item { char label[64], choice[64], reason[120]; int result; };
static struct pend_item g_pend[24];
static int g_npend;
static struct timespec g_n_last;
static void pend(const char *label, const char *choice, int result, const char *reason) {
  int i = 0;
  for (; i < g_npend && strcmp(g_pend[i].label, label); i++);
  if (i == g_npend) { if (g_npend == 24) return; g_npend++; }
  snprintf(g_pend[i].label, sizeof g_pend[i].label, "%s", label);
  snprintf(g_pend[i].choice, sizeof g_pend[i].choice, "%s", choice);
  snprintf(g_pend[i].reason, sizeof g_pend[i].reason, "%s", reason ? reason : "");
  g_pend[i].result = result;
  clock_gettime(CLOCK_MONOTONIC, &g_n_last);
}
/* a short, plain reason from the core's message */
static const char *reason_of(const char *e) {
  if (strstr(e, "neither stock")) return "the game code was changed by something else";
  if (strstr(e, "in use")) return "the memory it needs is in use";
  if (strstr(e, "rolled back")) return "writing to the game failed (rolled back)";
  return "it could not be applied";
}
static FILE *g_log;

static void logf_(const char *fmt, ...) {
  if (!g_log) return;
  time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm);
  fprintf(g_log, "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
  va_list ap; va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
  fputc('\n', g_log); fflush(g_log);
}
static void notify(const char *msg) {
  char buf[640], safe[300]; size_t k = 0;
  for (const char *p = msg; *p && k < sizeof safe - 1; p++) if (*p != '"' && *p != '\\') safe[k++] = *p;
  safe[k] = 0;
  snprintf(buf, sizeof buf, "{\"rawData\":{\"viewTemplateType\":\"InteractiveToastTemplateB\",\"channelType\":\"Downloads\",\"useCaseId\":\"IDC\",\"toastOverwriteType\":\"No\",\"isImmediate\":true,\"priority\":100,\"viewData\":{\"message\":{\"body\":\"%s\"}},\"platformViews\":{}},\"createdDateTime\":\"2026-01-01T00:00:00.000Z\",\"expirationDuration\":0,\"queueType\":\"NotificationQueue\",\"viewTemplateType\":\"InteractiveToastTemplateB\",\"localNotificationId\":\"amalgammm\"}", safe);
  sceNotificationSend(0xFE, true, buf);
}

static const char *const TITLES[] = {"PPSA38500", "PPSA01547", "PPSA29660"};   /* GTA VI's regional title IDs */

/* Which game build to show and prepare for before the game runs (the frame-generation engine starts first): the
 * installed game's version, else the build seen last. The fingerprint has the last word when the game starts. */
#define BUILD_PATH DIR_DATA "/build.txt"
static char g_build[32];
static void use_build(const char *id) { snprintf(g_build, sizeof g_build, "%s", id); g_srv.build = g_build; }
static int known_build(const char *id) {
  struct amm_ctx c = {0}; char err[AMM_ERR];
  int ok = !amm_load_registry(&c, DIR_DATA "/registry", err) && !amm_select_build(&c, id, err);
  amm_free(&c);
  return ok;
}
static int installed_version(const char *title, char *out, size_t n) {   /* contentVersion of the title's param.json */
  char path[128]; snprintf(path, sizeof path, "/user/appmeta/%s/param.json", title);
  FILE *f = fopen(path, "rb"); if (!f) return -1;
  static char t[65536]; size_t got = fread(t, 1, sizeof t - 1, f); fclose(f); t[got] = 0;
  char jerr[160]; struct json *j = json_parse(t, jerr, sizeof jerr);
  const char *v = json_str(j, "contentVersion");
  int ok = v && *v; if (ok) snprintf(out, n, "%s", v);
  json_free(j);
  return ok ? 0 : -1;
}
static void pick_build(void) {
  char last[32] = "", first[32] = "", v[32];
  FILE *f = fopen(BUILD_PATH, "r"); if (f) { if (!fgets(last, sizeof last, f)) last[0] = 0; fclose(f); last[strcspn(last, "\r\n")] = 0; }
  for (size_t t = 0; t < sizeof TITLES / sizeof *TITLES; t++) {
    if (installed_version(TITLES[t], v, sizeof v)) continue;
    if (!known_build(v)) { logf_("%s is installed in version %s, which the manager doesn't know", TITLES[t], v); continue; }
    logf_("%s is installed in version %s", TITLES[t], v);
    if (!first[0] || !strcmp(v, last)) snprintf(first, sizeof first, "%s", v);
  }
  if (first[0]) use_build(first);
  else if (last[0] && known_build(last)) use_build(last);
}
static pid_t find_game(void) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0}; size_t sz = 0; pid_t found = -1;
  if (sysctl(mib, 4, NULL, &sz, NULL, 0)) return -1;
  void *buf = malloc(sz);
  if (!buf) return -1;
  if (sysctl(mib, 4, buf, &sz, NULL, 0)) { free(buf); return -1; }
  for (char *p = buf; p < (char *)buf + sz;) {
    struct kinfo_proc *ki = (struct kinfo_proc *)p; p += ki->ki_structsize;
    if (strcmp(ki->ki_comm, "eboot.bin")) continue;
    app_info_t ai; memset(&ai, 0, sizeof ai);
    if (sceKernelGetAppInfo(ki->ki_pid, &ai)) continue;
    for (size_t t = 0; t < sizeof TITLES / sizeof *TITLES; t++) if (!strcmp(ai.title_id, TITLES[t])) found = ki->ki_pid;
    if (found > 0) break;
  }
  free(buf);
  return found;
}

/* Other programs that patch GTA VI too: the manager is meant to be its only patcher. Names as those payloads set them. */
static void foreign_patchers(char *out, size_t n) {
  static const char *const NAMES[] = {"ViceTuner", "vicetuner", "unlockfps", "gtavi_fps", "ps5-mvfg", "Amalgam.elf", "Amalgam-boot", "Amalgam-fg", "vipatch", "VI-Patch"};
  const char *own = engine_own_names();
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0}; size_t sz = 0; out[0] = 0;
  if (sysctl(mib, 4, NULL, &sz, NULL, 0)) return;
  void *buf = malloc(sz);
  if (!buf || sysctl(mib, 4, buf, &sz, NULL, 0)) { free(buf); return; }
  size_t o = 0;
  for (char *p = buf; p < (char *)buf + sz;) {
    struct kinfo_proc *ki = (struct kinfo_proc *)p; p += ki->ki_structsize;
    for (size_t i = 0; i < sizeof NAMES / sizeof *NAMES; i++)
      if (strstr(ki->ki_comm, NAMES[i]) && !(own && *own && strstr(ki->ki_comm, own)) && !strstr(out, ki->ki_comm) && o < n)
        o += (size_t)snprintf(out + o, n - o, "%s%s", o ? ", " : "", ki->ki_comm);
  }
  free(buf);
}

/* game memory through the kernel; code pages are made writable for the write and put back */
static int io_read(void *u, uint64_t rva, void *buf, size_t n) {
  return kernel_proc_copyout(*(pid_t *)u, (intptr_t)(BASE + rva), buf, n) ? -1 : 0;
}
static int io_write(void *u, uint64_t rva, const void *buf, size_t n) {
  pid_t pid = *(pid_t *)u; intptr_t a = (intptr_t)(BASE + rva);
  if (!kernel_proc_copyin(pid, buf, a, n)) return 0;
  uint8_t probe;
  if (kernel_proc_copyout(pid, a, &probe, 1)) return -1;   /* gone or unmapped: don't touch its memory map */
  intptr_t pg = a & ~0x3fffL; size_t len = (size_t)(((a + (intptr_t)n + 0x3fff) & ~0x3fffL) - pg);
  int old = kernel_get_vmem_protection(pid, pg, len);
  if (kernel_mprotect(pid, pg, len, PROT_READ | PROT_WRITE | PROT_EXEC)) return -1;
  int rc = kernel_proc_copyin(pid, buf, a, n);
  kernel_mprotect(pid, pg, len, old);
  return rc ? -1 : 0;
}

/* ---------- first run ---------- */

static int write_file(const char *path, const char *text) {
  char tmp[512]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
  FILE *f = fopen(tmp, "wb"); if (!f) return -1;
  size_t n = strlen(text); int bad = fwrite(text, 1, n, f) != n;
  if (fclose(f)) bad = 1;
  return bad || rename(tmp, path) ? -1 : 0;
}
/* The registry and the bundled plugins follow the host: each start writes the host's version of every bundled plugin
 * that is installed. plugins/.seeded lists the ids already offered, so a plugin the user uninstalled stays out. */
static int seeded(const char *id) {
  FILE *f = fopen(DIR_DATA "/plugins/.seeded", "r"); char line[128]; int found = 0;
  if (!f) return 0;
  while (fgets(line, sizeof line, f)) { line[strcspn(line, "\r\n")] = 0; if (!strcmp(line, id)) found = 1; }
  fclose(f);
  return found;
}
static void seed(void) {
  mkdir(DIR_DATA, 0755); mkdir(DIR_DATA "/registry", 0755); mkdir(DIR_DATA "/plugins", 0755);
  for (int i = 0; i < BUNDLE_N; i++) {
    char id[96] = "";
    if (BUNDLE[i].seed_once) {   /* plugins/<id>/manifest.json */
      const char *p = BUNDLE[i].path + 8, *sl = strchr(p, '/');
      snprintf(id, sizeof id, "%.*s", sl ? (int)(sl - p) : 0, p);
      char dirp[256]; snprintf(dirp, sizeof dirp, DIR_DATA "/plugins/%s", id);
      if (strcmp(id, "amalgam-mm") && seeded(id) && access(dirp, F_OK)) continue;   /* uninstalled by the user */
    }
    char path[512]; snprintf(path, sizeof path, DIR_DATA "/%s", BUNDLE[i].path);
    char dir[512]; snprintf(dir, sizeof dir, "%s", path); char *sl = strrchr(dir, '/'); if (sl) { *sl = 0; mkdir(dir, 0755); }
    if (write_file(path, BUNDLE[i].data)) { logf_("seed: cannot write %s", path); continue; }
    if (id[0] && !seeded(id)) {
      FILE *m = fopen(DIR_DATA "/plugins/.seeded", "a"); if (m) { fprintf(m, "%s\n", id); fclose(m); }
      logf_("installed bundled plugin %s", id);
    }
  }
}

/* ---------- live changes from the UI ---------- */

/* What the host wrote for each fix, so it can switch the fix off later even when the layout has moved on (a fix
 * whose memory the manager places is only laid out while it is active). Deep copies: the contexts get reloaded. */
struct snap { char ref[160]; struct amm_plugin plugin; struct amm_fix fix; };
static struct snap g_snaps[64];
static int g_nsnaps;
static void snap_free(struct snap *sn) {
  for (int x = 0; x < sn->fix.npatches; x++) { free(sn->fix.patches[x].orig); free(sn->fix.patches[x].bytes); }
  for (int x = 0; x < sn->fix.nmems; x++) free(sn->fix.mems[x].bytes);
  free(sn->fix.patches); free(sn->fix.mems); free(sn->fix.label); free(sn->plugin.id);
  memset(sn, 0, sizeof *sn);
}
static struct snap *snap_find(const char *ref) {
  for (int i = 0; i < g_nsnaps; i++) if (!strcmp(g_snaps[i].ref, ref)) return &g_snaps[i];
  return NULL;
}
static void snap_take(const struct amm_fix *F) {   /* only fixes with placed memory need it */
  int placed = 0;
  for (int m = 0; m < F->nmems; m++) if (!F->mems[m].pinned) placed = 1;
  if (!placed) return;
  char ref[160]; snprintf(ref, sizeof ref, "%s/%s", F->plugin->id, F->id);
  struct snap *sn = snap_find(ref);
  if (sn) snap_free(sn); else if (g_nsnaps < 64) sn = &g_snaps[g_nsnaps++]; else return;
  snprintf(sn->ref, sizeof sn->ref, "%s", ref);
  sn->plugin.id = strdup(F->plugin->id);
  sn->fix = *F; sn->fix.plugin = &sn->plugin; sn->fix.label = strdup(F->label);
  sn->fix.patches = calloc((size_t)F->npatches + 1, sizeof *F->patches);
  for (int x = 0; x < F->npatches; x++) {
    struct amm_patch *d = &sn->fix.patches[x]; const struct amm_patch *s = &F->patches[x];
    d->rva = s->rva; d->len = s->len; d->tmpl = NULL;
    d->orig = malloc(s->len); memcpy(d->orig, s->orig, s->len);
    d->bytes = malloc(s->len); memcpy(d->bytes, s->bytes, s->len);
  }
  sn->fix.mems = calloc((size_t)F->nmems + 1, sizeof *F->mems);
  for (int x = 0; x < F->nmems; x++) {
    struct amm_mem *d = &sn->fix.mems[x]; const struct amm_mem *s = &F->mems[x];
    *d = *s; d->name = NULL; d->init = NULL;
    d->bytes = malloc(s->size); memcpy(d->bytes, s->bytes, s->size);
  }
  sn->fix.settings = NULL; sn->fix.nsettings = 0; sn->fix.claims = NULL; sn->fix.nclaims = 0;
  sn->fix.requires = sn->fix.excludes = NULL; sn->fix.nrequires = sn->fix.nexcludes = 0;
}

/* Fixes that need memory the manager places are applied once the game has finished loading, not at launch: data
 * placed in the read-only tail at launch was overwritten during loading (console, 2026-12-04: Amalgam's dark-edge
 * constants, which dulled the image), while the same fix applied in gameplay stayed intact. */
#define DEFER_MS 3000   /* let gameplay begin, then start trying to grab the pool (retried each tick for a free window) */
static char g_deferred[16][160];
static int g_ndeferred;
static struct timespec g_launch_ts;
static int deferrable(const struct amm_fix *F) {
  if (F->apply == AMM_LAUNCH || F->service_elf) return 0;
  for (int m = 0; m < F->nmems; m++) if (!F->mems[m].pinned) return 1;
  return 0;
}

/* ---------- protection: integrity watchdog and learned unsafe memory ----------
 * Every 2 s the data of each fix with placed memory is compared with what the host wrote. If the game (or anything)
 * overwrote it, the fix's code patches are put back to stock at once, so nothing reads the corrupted data; the fix
 * stays off for the rest of the session, and the overwritten range is recorded in avoid.json so the allocator never
 * places plugin data there again. */
#define AVOID_PATH DIR_DATA "/avoid.json"
#define XMEM_SIZE 0x40000ULL         /* 256 KB: the near DirectMemory pool size (fit-check, placeholder, and real alloc) */
#define XMEM_RVA 0x3fc00000ULL       /* rva of near VA 0x40000000: the pool the layout places overflow caves in (clear of gk's 0x20000000 frame pool) */
#define XMEM_SCRATCH_RVA 0x8f69300ULL  /* reserved slack slot below every gk claim (stock-safe) for the allocator cave */
#define XMEM_SCRATCH_LEN 0x200ULL
static char g_tripped[16][160];   /* fixes switched off by the watchdog this session */
static int g_ntripped;
static void avoid_load(struct amm_server *s) {
  FILE *f = fopen(AVOID_PATH, "rb"); if (!f) return;
  char buf[4096]; size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
  char jerr[160]; struct json *j = json_parse(buf, jerr, sizeof jerr), *a = json_get(j, "avoid");
  s->navoid = 0;
  for (struct json *e = a ? a->child : NULL; e && s->navoid < 32; e = e->next) {
    const char *st = json_str(e, "start"), *en = json_str(e, "end");
    if (st && en) { s->avoid[s->navoid].start = strtoull(st, NULL, 0); s->avoid[s->navoid].end = strtoull(en, NULL, 0); s->navoid++; }
  }
  json_free(j);
}
static void avoid_add(struct amm_server *s, uint64_t start, uint64_t end, const char *why) {
  for (int i = 0; i < s->navoid; i++) if (s->avoid[i].start <= start && end <= s->avoid[i].end) return;
  if (s->navoid >= 32) return;
  s->avoid[s->navoid].start = start; s->avoid[s->navoid].end = end; s->navoid++;
  FILE *f = fopen(AVOID_PATH ".tmp", "wb"); if (!f) return;
  fprintf(f, "{\"note\":\"memory ranges the manager never gives to plugins: overwritten while the game ran\",\"avoid\":[");
  for (int i = 0; i < s->navoid; i++) fprintf(f, "%s{\"start\":\"0x%llx\",\"end\":\"0x%llx\"}", i ? "," : "",
                                               (unsigned long long)s->avoid[i].start, (unsigned long long)s->avoid[i].end);
  fprintf(f, "]}\n"); fclose(f); rename(AVOID_PATH ".tmp", AVOID_PATH);
  logf_("learned unsafe memory 0x%llx..0x%llx (%s)", (unsigned long long)start, (unsigned long long)end, why);
}
static int tripped(const char *ref) { for (int i = 0; i < g_ntripped; i++) if (!strcmp(g_tripped[i], ref)) return 1; return 0; }
struct snap;
static void watchdog(void);

static void engine_report(int rc, const char *msg);

/* the last known choice of each fix, so "at the next game start" counts only what just changed */
static struct { char ref[160]; int active; } g_seen[256];
static int g_nseen;
static int choice_changed(const struct amm_fix *F) {
  char ref[160]; snprintf(ref, sizeof ref, "%s/%s", F->plugin->id, F->id);
  for (int i = 0; i < g_nseen; i++) if (!strcmp(g_seen[i].ref, ref)) {
    int ch = g_seen[i].active != F->active; g_seen[i].active = F->active; return ch;
  }
  if (g_nseen < 256) { snprintf(g_seen[g_nseen].ref, sizeof g_seen[0].ref, "%s", ref); g_seen[g_nseen++].active = F->active; }
  return 0;
}

/* called by the server after a change was accepted; switches live fixes in the running game */
static int on_change(struct amm_server *s, char *err) {
  (void)err;
  /* one entry per feature touched by this change: a version switch (old off, new on) counts once; a feature is
   * "next launch" if any part of it waits for the next start, "failed" if any live write failed */
  enum { NOW = 1, LATER = 2, FAILED = 3 };
  struct { const char *feature; int status; char reason[120]; } touched[64]; int nt = 0;
#define TOUCH(f, st) do { int _k = 0; for (; _k < nt && strcmp(touched[_k].feature, (f)); _k++); \
    if (_k == nt && nt < 64) { touched[nt].feature = (f); touched[nt].status = 0; touched[nt].reason[0] = 0; nt++; } \
    if (_k < 64 && touched[_k].status < (st)) touched[_k].status = (st); } while (0)
#define SET_REASON(f, r) do { for (int _k = 0; _k < nt; _k++) if (!strcmp(touched[_k].feature, (f))) snprintf(touched[_k].reason, sizeof touched[_k].reason, "%s", (r)); } while (0)
  pthread_mutex_lock(&g_lock);
  pid_t pid = g_pid;
  struct amm_mem_io io = {&pid, io_read, io_write};
  static int changed_now[64][64];   /* per plugin/fix: did its choice change in this call */
  for (int i = 0; i < s->ctx.nplugins && i < 64; i++)
    for (int k = 0; k < s->ctx.plugins[i].nfixes && k < 64; k++) changed_now[i][k] = choice_changed(&s->ctx.plugins[i].fixes[k]);
  /* two passes: versions being switched off first, then the ones switched on, so a new version that patches the
   * same bytes as the old one finds them stock */
  for (int pass = 0; pass < 2; pass++)
  for (int i = 0; i < s->ctx.nplugins && i < 64; i++)
    for (int k = 0; k < s->ctx.plugins[i].nfixes && k < 64; k++) {
      struct amm_fix *F = &s->ctx.plugins[i].fixes[k];
      int ch = changed_now[i][k];
      if (F->active != pass) continue;   /* pass 0: fixes that should be off; pass 1: fixes that should be on */
      if (pid <= 0 || F->service_elf) { if (ch && pid > 0) TOUCH(F->feature, LATER); continue; }
      char ref[160]; snprintf(ref, sizeof ref, "%s/%s", F->plugin->id, F->id);
      { int held = 0; for (int d = 0; d < g_ndeferred; d++) if (!strcmp(g_deferred[d], ref)) held = 1;
        if (held) continue; }   /* still waiting for the game to load */
      if (tripped(ref)) { if (ch && s->ctx.plugins[i].fixes[k].active) { TOUCH(s->ctx.plugins[i].fixes[k].feature, FAILED);
                            SET_REASON(s->ctx.plugins[i].fixes[k].feature, "it was switched off this session because the game overwrote its data"); } continue; }
      struct snap *sn = snap_find(ref);
      if (!F->active && sn && amm_fix_state(&sn->fix, &io) == 1) F = &sn->fix;   /* off: undo exactly what was written */
      const int want = s->ctx.plugins[i].fixes[k].active;
      int st = amm_fix_state(F, &io);
      if (st == want) { if (want) snap_take(F); continue; }   /* already right (and remembered, for a later "off") */
      if (st < 0) {   /* not stock and not ours as laid out now: never touched, but said */
        if (ch) { TOUCH(s->ctx.plugins[i].fixes[k].feature, FAILED); SET_REASON(s->ctx.plugins[i].fixes[k].feature, "the game code was changed by something else");
                  logf_("live: %s: the game code is neither stock nor this fix as laid out now; left as is", ref); }
        continue;
      }
      if (F->apply == AMM_LAUNCH) { if (ch) TOUCH(F->feature, LATER); continue; }
      char e[AMM_ERR] = "";
      int paused = F->apply == AMM_PAUSED && !kill(pid, SIGSTOP);
      if (paused) usleep(2000);
      int rc = want ? amm_fix_apply(F, &io, e) : amm_fix_revert(F, &io, e);
      if (paused) kill(pid, SIGCONT);
      if (rc) { TOUCH(s->ctx.plugins[i].fixes[k].feature, FAILED); SET_REASON(s->ctx.plugins[i].fixes[k].feature, reason_of(e)); logf_("live: %s", e); }
      else {
        TOUCH(s->ctx.plugins[i].fixes[k].feature, NOW); logf_("live: %s %s", ref, want ? "on" : "off");
        if (want) snap_take(F); else if (sn) snap_free(sn);
      }
    }
#undef TOUCH
#undef SET_REASON
  for (int t = 0; t < nt; t++) {   /* name each feature and its new choice */
    const char *label = touched[t].feature, *choice = "Off";
    for (int f = 0; f < s->ctx.nfeatures; f++) if (!strcmp(s->ctx.features[f], touched[t].feature)) label = s->ctx.feature_labels[f];
    for (int i = 0; i < s->ctx.nplugins; i++) for (int k = 0; k < s->ctx.plugins[i].nfixes; k++) {
      const struct amm_fix *F = &s->ctx.plugins[i].fixes[k];
      if (F->active && !strcmp(F->feature, touched[t].feature)) choice = F->plugin->short_name;
    }
    int r = touched[t].status == NOW ? R_NOW : touched[t].status == LATER ? R_LATER : R_FAILED;
    pend(label, choice, r, r == R_FAILED ? touched[t].reason : NULL);
    char ev[240];
    if (r == R_NOW) snprintf(ev, sizeof ev, "%s: %s, applied", label, choice);
    else if (r == R_LATER) snprintf(ev, sizeof ev, "%s: %s, applies at the next game start", label, choice);
    else snprintf(ev, sizeof ev, "%s: could not switch to %s: %s", label, choice, touched[t].reason);
    amm_server_event(s, r == R_NOW ? AMM_EV_INFO : r == R_LATER ? AMM_EV_LATER : AMM_EV_ERROR, ev);
  }
  pthread_mutex_unlock(&g_lock);
  if (!s->error[0]) { char msg[200]; int rc = engine_sync(&s->ctx, pid > 0, msg, sizeof msg); engine_report(rc, msg); }
  return 0;   /* a live write that fails never undoes the saved choice: it applies at the next launch */
}

/* The pool (dedicated DirectMemory) and the build's verified slack are memory the game itself never writes: the
 * builds.json regions are proven to stay untouched under load, and the pool is private memory only the manager's
 * caves ever reach. Once a cave runs there, a change to its bytes is the cave's OWN runtime state -- a toggle byte,
 * a frame counter, a cached pointer -- not game corruption. The body integrity-check below exists to catch a cave
 * the game clobbered (a placement in unsafe slack); for a cave in a game-safe region it only ever fires on the cave's
 * own legitimate writes, and reverting then puts the hooks back to stock and silently kills a working mod. So skip
 * the body-check for caves in these regions; the check stays as a net for any placement that ever lands elsewhere. */
static int mem_game_safe(uint64_t at, size_t size) {
  uint64_t end = at + size;
  if (at >= XMEM_RVA && end <= XMEM_RVA + XMEM_SIZE) return 1;
  const struct amm_build *B = g_srv.ctx.build;
  for (int r = 0; B && r < B->nregions; r++)
    if (at >= B->regions[r].start && end <= B->regions[r].end) return 1;
  return 0;
}

static void watchdog(void) {
  static struct timespec last;
  struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
  if ((now.tv_sec - last.tv_sec) * 1000L + (now.tv_nsec - last.tv_nsec) / 1000000L < 2000) return;
  last = now;
  pthread_mutex_lock(&g_lock);
  pid_t pid = g_pid;
  for (int i = 0; i < g_nsnaps && pid > 0; i++) {
    struct snap *sn = &g_snaps[i]; struct amm_fix *F = &sn->fix;
    if (!sn->ref[0]) continue;
    int patched = 1;
    for (int x = 0; x < F->npatches; x++) {   /* is the fix still pointing at its data? */
      uint8_t b[64]; size_t n = F->patches[x].len < sizeof b ? F->patches[x].len : sizeof b;
      if (io_read(&pid, F->patches[x].rva, b, n) || memcmp(b, F->patches[x].bytes, n)) patched = 0;
    }
    if (!patched) continue;
    for (int m = 0; m < F->nmems; m++) {
      const struct amm_mem *M = &F->mems[m]; uint8_t *b = malloc(M->size);
      if (!b || io_read(&pid, M->at, b, M->size)) { free(b); continue; }
      if (!memcmp(b, M->bytes, M->size)) { free(b); continue; }
      if (mem_game_safe(M->at, M->size)) { free(b); continue; }  /* game never writes here: a diff is the cave's own runtime state, not corruption */
      /* overwritten: put the code back to stock first, so nothing reads the corrupted data */
      int paused = !kill(pid, SIGSTOP); if (paused) usleep(2000);
      int bad = 0;
      for (int x = 0; x < F->npatches; x++) if (io_write(&pid, F->patches[x].rva, F->patches[x].orig, F->patches[x].len)) bad = 1;
      if (paused) kill(pid, SIGCONT);
      size_t lo = 0, hi = M->size;   /* the bytes that changed */
      while (lo < M->size && b[lo] == M->bytes[lo]) lo++;
      while (hi > lo && b[hi - 1] == M->bytes[hi - 1]) hi--;
      free(b);
      char what[200]; snprintf(what, sizeof what, "%s: its data at 0x%llx was overwritten", sn->ref, (unsigned long long)M->at);
      avoid_add(&g_srv, (M->at + lo) & ~0xfULL, ((M->at + hi) + 0xfULL) & ~0xfULL, what);
      logf_("watchdog: %s; code put back to stock%s", what, bad ? " (write failed)" : "");
      if (g_ntripped < 16) snprintf(g_tripped[g_ntripped++], sizeof g_tripped[0], "%s", sn->ref);
      char ev[240]; snprintf(ev, sizeof ev, "%s was switched off: the game overwrote its data. It stays off until the game restarts; that memory won't be used again.", F->label);
      amm_server_event(&g_srv, AMM_EV_ERROR, ev);
      pend(F->label, "Off", R_FAILED, "the game overwrote its data, so it was switched off");
      sn->ref[0] = 0;
      break;
    }
  }
  pthread_mutex_unlock(&g_lock);
}

/* frame-generation engines: keep them in line with the selection; report only what is new */
static void engine_report(int rc, const char *msg) {
  static char last[200];
  if (!rc || !msg[0] || !strcmp(last, msg)) return;
  snprintf(last, sizeof last, "%s", msg);
  logf_("engine: %s", msg);
  amm_server_event(&g_srv, rc < 0 ? AMM_EV_ERROR : rc == 1 ? AMM_EV_LATER : AMM_EV_INFO, msg);
  char m[240]; snprintf(m, sizeof m, "Amalgam MM: %s", msg); notify(m);
}
static void engine_tick(void) {
  static struct timespec last;
  struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
  if ((now.tv_sec - last.tv_sec) * 1000L + (now.tv_nsec - last.tv_nsec) / 1000000L < 5000) return;
  last = now;
  char msg[200]; amm_server_lock(&g_srv);
  if (g_srv.error[0]) { amm_server_unlock(&g_srv); return; }   /* an invalid setup starts no engine */
  int rc = engine_sync(&g_srv.ctx, find_game() > 0, msg, sizeof msg);
  amm_server_unlock(&g_srv);
  engine_report(rc, msg);
}

/* From the watcher loop: once the game is in gameplay, allocate the near DirectMemory pool and apply the caves held
 * back at launch into it. The pool allocator (a one-shot in-game cave, host/ps5/xmem.c) needs the game RUNNING and a
 * free direct-memory window, so this is tried each tick until it succeeds -- then the deferred caves are written and
 * the game is briefly paused only for that batch. The pool is near (rel32 range), executes, survives the anti-tamper
 * scan and does not collide with the heap; it persists for the session. */
static int g_xmem_done;         /* the session's one DirectMemory pool allocation */
static int g_rebaseline_pending;/* set when a deferred batch changed game code in gameplay: restart a resident FG engine */
static void apply_deferred(void) {
  if (!g_ndeferred) return;
  struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
  long ms = (now.tv_sec - g_launch_ts.tv_sec) * 1000L + (now.tv_nsec - g_launch_ts.tv_nsec) / 1000000L;
  if (ms < DEFER_MS) return;
  pthread_mutex_lock(&g_lock); pid_t pid = g_pid; pthread_mutex_unlock(&g_lock);
  if (pid <= 0) return;
  amm_server_lock(&g_srv);

  /* Harvest the pool the launch-installed cave mapped by itself (no game-code change here -- just read its VA and flip
     it executable). Until it has run (needs a gameplay frame with free direct memory), retry next tick. On success,
     re-lay-out the server ctx onto the real pool: same near placeholder address, so the deferred caves keep their
     addresses. */
  if (!g_xmem_done && g_srv.ctx.build && g_srv.ctx.build->pool) {
    struct amm_region xr; char msg[200] = "";
    if (!xmem_harvest(pid, &xr, msg, sizeof msg)) { amm_server_unlock(&g_srv); return; }
    g_xmem_done = 1;
    g_srv.ctx.nextra = 0; g_srv.ctx.extra[g_srv.ctx.nextra++] = xr;
    char e[AMM_ERR] = "";
    if (amm_layout(&g_srv.ctx, e)) { logf_("extra memory: layout onto the pool failed: %s", e); amm_server_unlock(&g_srv); return; }
    logf_("%s", msg);
  }

  pthread_mutex_lock(&g_lock);
  struct amm_mem_io io = {&pid, io_read, io_write};
  /* One SIGSTOP for the batch: write the caves into the pool with no window where a hook is live before its cave is
     in place. The pool is WRITABLE here (xmem_harvest left it R-W); after the writes we flip it R-X with
     xmem_finalize() so pool-resident caves can execute (PS5 W^X: a writable page cannot also execute). */
  int paused = pid > 0 && !kill(pid, SIGSTOP);
  if (paused) usleep(2000);
  for (int d = 0; d < g_ndeferred && pid > 0; d++)
    for (int i = 0; i < g_srv.ctx.nplugins; i++) for (int k = 0; k < g_srv.ctx.plugins[i].nfixes; k++) {
      struct amm_fix *F = &g_srv.ctx.plugins[i].fixes[k]; char ref[160];
      snprintf(ref, sizeof ref, "%s/%s", F->plugin->id, F->id);
      if (strcmp(ref, g_deferred[d]) || !F->active || tripped(ref)) continue;   /* switched off meanwhile: nothing to do */
      char e[AMM_ERR] = ""; const char *label = F->label;
      for (int f = 0; f < g_srv.ctx.nfeatures; f++) if (!strcmp(g_srv.ctx.features[f], F->feature)) label = g_srv.ctx.feature_labels[f];
      int r = amm_fix_apply(F, &io, e);
      if (r) { logf_("after loading: %s", e); pend(label, F->plugin->short_name, R_FAILED, reason_of(e));
               char ev[240]; snprintf(ev, sizeof ev, "%s: could not switch to %s after loading: %s", label, F->plugin->short_name, reason_of(e)); amm_server_event(&g_srv, AMM_EV_ERROR, ev); }
      else { snap_take(F); logf_("after loading: %s on", ref); pend(label, F->plugin->short_name, R_NOW, NULL);
             char ev[240]; snprintf(ev, sizeof ev, "%s: %s, applied once the game had loaded", label, F->plugin->short_name); amm_server_event(&g_srv, AMM_EV_INFO, ev); }
    }
  /* All pool caves are now written. Flip the pool R-W -> R-X (still paused) so its code can execute under W^X. */
  if (g_xmem_done && g_srv.ctx.nextra > 0 && pid > 0) {
    char fmsg[200] = "";
    xmem_finalize(pid, BASE + g_srv.ctx.extra[0].start, fmsg, sizeof fmsg);
    logf_("%s", fmsg);
  }
  if (paused) kill(pid, SIGCONT);
  g_ndeferred = 0;
  g_rebaseline_pending = 1;   /* the game code just changed in gameplay -> a resident FG engine must re-attach */
  pthread_mutex_unlock(&g_lock);
  amm_server_unlock(&g_srv);
}

/* from the watcher loop: one notification for the changes of the last moments */
static void notify_pending(void) {
  char m[400] = ""; size_t o = 0;
  pthread_mutex_lock(&g_lock);
  struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
  long ms = (now.tv_sec - g_n_last.tv_sec) * 1000L + (now.tv_nsec - g_n_last.tv_nsec) / 1000000L;
  if (!g_npend || ms < 4000) { pthread_mutex_unlock(&g_lock); return; }   /* moving between rows in the game's menu takes a few seconds */
  int nfail = 0;
  for (int i = 0; i < g_npend; i++) if (g_pend[i].result == R_FAILED) nfail++;
  if (g_npend == 1) {
    const struct pend_item *p = &g_pend[0];
    if (p->result == R_FAILED) snprintf(m, sizeof m, "Couldn't switch %s: %s", p->label, p->reason);
    else snprintf(m, sizeof m, "%s %s %s%s", p->label, strcmp(p->choice, "Off") ? "->" : "", strcmp(p->choice, "Off") ? p->choice : "off",
                  p->result == R_LATER ? " (at the next game start)" : "");
  } else {
    o += (size_t)snprintf(m + o, sizeof m - o, "%d changes: ", g_npend);
    int shown = 0;
    for (int i = 0; i < g_npend && shown < 4; i++, shown++) {
      const struct pend_item *p = &g_pend[i];
      o += (size_t)snprintf(m + o, o < sizeof m ? sizeof m - o : 0, "%s%s%s", shown ? ", " : "", p->label,
                            p->result == R_LATER ? " (next start)" : p->result == R_FAILED ? " (failed)" : "");
    }
    if (g_npend > shown && o < sizeof m) o += (size_t)snprintf(m + o, sizeof m - o, " and %d more", g_npend - shown);
    if (nfail && o < sizeof m) snprintf(m + o, sizeof m - o, ". %d could not be applied: see the manager", nfail);
  }
  g_npend = 0;
  pthread_mutex_unlock(&g_lock);
  char full[440]; snprintf(full, sizeof full, "Amalgam MM: %s", m);
  notify(full);
}

static void *serve(void *arg) {
  (void)arg;
  if (amm_server_run(&g_srv, PORT, 1)) { logf_("web: cannot listen on port %d (already running?)", PORT); notify("Amalgam MM: port 6170 is busy; is it already running?"); }
  return NULL;
}

/* ---------- launch ---------- */

static void patch_launch(pid_t pid) {
  struct amm_mem_io io = {&pid, io_read, io_write};
  { char others[256]; foreign_patchers(others, sizeof others);
    if (others[0]) {
      char m[400]; snprintf(m, sizeof m, "%s is running and patches the game too: unload it, or fixes may clash", others);
      logf_("%s", m); amm_server_event(&g_srv, AMM_EV_ERROR, m);
      char nm[440]; snprintf(nm, sizeof nm, "Amalgam MM: %s", m); notify(nm);
    } }
  /* wait until the eboot is mapped (the fingerprint's first site reads back non-zero), then stop the game once */
  uint8_t b[16]; int mapped = 0;
  for (int i = 0; i < 20000 && find_game() == pid; i++) {
    if (!kernel_proc_copyout(pid, (intptr_t)(BASE + 0x1000), b, sizeof b) && (b[0] | b[1] | b[2] | b[3])) { mapped = 1; break; }
    usleep(1000);
  }
  if (!mapped) { logf_("game %d: code never mapped; nothing applied", pid); return; }
  /* Pause the game once (a plain SIGSTOP, as the manager always has -- this is not ptrace and does not freeze it),
   * then do everything while it is stopped: load, lay out, claim extra executable memory if the loadout needs it,
   * and apply. Scanning and writing the extra window while the game is paused means it cannot change under us. */
  if (kill(pid, SIGSTOP)) { logf_("game %d: could not pause it; nothing applied", pid); return; }
  usleep(1000);
  struct amm_ctx c = {0}; char err[AMM_ERR] = ""; int n = 0, rc;
  rc = amm_load_registry(&c, DIR_DATA "/registry", err) || amm_detect_build(&c, &io, err) ||
       amm_load_plugins(&c, DIR_DATA "/plugins", err) || amm_resolve(&c, DIR_DATA "/settings.json", err);
  if (!rc) {
    for (int a = 0; a < g_srv.navoid && a < 32; a++) { c.avoid[a].start = g_srv.avoid[a].start; c.avoid[a].end = g_srv.avoid[a].end; }
    c.navoid = g_srv.navoid < 32 ? g_srv.navoid : 32;
    /* Extra executable cave space beyond the ~11.5 KB .text slack: the near DirectMemory pool the host maps at
     * gameplay (host/ps5/xmem.c). At launch the pool is not mapped yet, so lay out against a placeholder of the same
     * near address and size; its caves are deferred and written once the real pool exists (same addresses). A near,
     * rel32-range pool means ordinary caves run there unchanged. */
    c.nextra = 0;
    if (c.build->pool) { c.extra[c.nextra++] = (struct amm_region){AMM_CODE, XMEM_RVA, XMEM_RVA + XMEM_SIZE, NULL}; }
    rc = amm_layout(&c, err);
    /* Graceful degradation fallback: if it still overflows (more selected than slack + pool holds), drop smallest. */
    while (rc && c.out_of_space) {
      struct amm_fix *drop = NULL; size_t small = (size_t)-1;
      for (int i = 0; i < c.nplugins; i++) for (int k = 0; k < c.plugins[i].nfixes; k++) {
        struct amm_fix *F = &c.plugins[i].fixes[k];
        if (!F->active || (F->service_elf && strcmp(F->service_elf, "builtin"))) continue;
        size_t csz = 0; for (int x = 0; x < F->nmems; x++) if (F->mems[x].kind == AMM_CODE) csz += F->mems[x].size;
        if (csz && csz < small) { small = csz; drop = F; }
      }
      if (!drop) break;
      char m[220]; const char *lbl = drop->label;
      for (int f = 0; f < c.nfeatures; f++) if (!strcmp(c.features[f], drop->feature)) lbl = c.feature_labels[f];
      snprintf(m, sizeof m, "%s (%s) left off this launch: not enough code space for everything selected; turn another fix off to make room for it", lbl, drop->plugin->short_name);
      logf_("%s", m); amm_server_event(&g_srv, AMM_EV_LATER, m);
      drop->active = 0; err[0] = 0; rc = amm_layout(&c, err);
    }
  }
  pthread_mutex_lock(&g_lock); g_ndeferred = 0; pthread_mutex_unlock(&g_lock);
  if (!rc) {   /* hold back fixes with placed memory until the game has loaded */
    for (int i = 0; i < c.nplugins; i++) for (int k = 0; k < c.plugins[i].nfixes; k++) {
      struct amm_fix *F = &c.plugins[i].fixes[k];
      if (F->active && F->service_elf && strcmp(F->service_elf, "builtin")) { F->active = 0; continue; }   /* the engine's own */
      /* A fix with a cave in the DirectMemory pool (rva >= XMEM_RVA) can only be applied once the pool is mapped,
       * which happens in gameplay (the allocator cave needs the pad hook live). Deferred apply writes it then. */
      int has_extra = 0; for (int x = 0; x < F->nmems; x++) if (F->mems[x].at >= XMEM_RVA) has_extra = 1;
      if (F->active && (deferrable(F) || has_extra) && g_ndeferred < 16) {
        snprintf(g_deferred[g_ndeferred++], sizeof g_deferred[0], "%s/%s", F->plugin->id, F->id);
        F->active = 0;
      }
    }
    clock_gettime(CLOCK_MONOTONIC, &g_launch_ts);
    rc = amm_apply(&c, &io, err);
  }
  /* If any caves were deferred into the DirectMemory pool, install the allocator cave NOW, while the game is paused
   * and the mods (incl. freecam's H_PAD hook) are already applied: it chains into H_PAD and maps the pool on the first
   * gameplay frame, so the pad code path is never changed during gameplay -- which is what lets gk's FG coexist. */
  if (!rc && g_ndeferred > 0 && c.build->pool) {
    char xm[200] = ""; if (!xmem_install(pid, xm, sizeof xm)) amm_server_event(&g_srv, AMM_EV_ERROR, xm);
    logf_("%s", xm);
  }
  for (int i = 0; i < c.nplugins; i++) for (int k = 0; k < c.plugins[i].nfixes; k++)
    if (c.plugins[i].fixes[k].active && (!c.plugins[i].fixes[k].service_elf || !strcmp(c.plugins[i].fixes[k].service_elf, "builtin"))) n++;
  int tab_rows = 0; char tab_err[AMM_ERR] = "";
  if (!rc) for (int i = 0; i < c.nplugins; i++) for (int k = 0; k < c.plugins[i].nfixes; k++) {
    const struct amm_fix *F = &c.plugins[i].fixes[k];
    if (F->active && !strcmp(F->feature, "manager.settings_tab")) tab_rows = tab_install(&c, &io, tab_err);
  }
  /* The overflow caves (in the near DirectMemory pool) are applied in the deferred pass: the pool is mapped from the
   * game's own allocator once it is in gameplay, so there is nothing to write here yet. */
  kill(pid, SIGCONT);
  if (tab_rows > 0) {
    logf_("game %d: Mods tab installed in Settings (%d rows)", pid, tab_rows); tab_save(DIR_DATA "/tab_rows.bin", pid);
    if (g_dropped) { char m[200]; snprintf(m, sizeof m, "The Mods tab is full: %d feature%s only in the web UI", g_dropped, g_dropped == 1 ? " is" : "s are"); amm_server_event(&g_srv, AMM_EV_LATER, m); logf_("%s", m); }
  }
  else if (tab_err[0]) {
    logf_("game %d: Mods tab not installed: %s", pid, tab_err);
    char m[300]; snprintf(m, sizeof m, "The Mods tab could not be added to the game's Settings: %s", tab_err); amm_server_event(&g_srv, AMM_EV_ERROR, m);
  }
  if (c.build) {   /* the UI, live changes and the next engine start follow the game that really runs */
    write_file(BUILD_PATH, c.build->id);
    amm_server_lock(&g_srv);
    if (!g_srv.ctx.build || strcmp(g_srv.ctx.build->id, c.build->id)) {
      logf_("game %d is version %s: the manager switches to it", pid, c.build->id);
      use_build(c.build->id); amm_server_reload(&g_srv);
      amm_server_event(&g_srv, AMM_EV_LATER, "A different game version started: the features shown are now the ones for it. Frame generation follows from the next game start");
    }
    amm_server_unlock(&g_srv);
  }
  pthread_mutex_lock(&g_lock);
  g_pid = rc ? 0 : pid;
  if (rc) snprintf(g_srv.game, sizeof g_srv.game, "GTA VI running: nothing applied");
  else snprintf(g_srv.game, sizeof g_srv.game, "GTA VI running: %d fix%s applied", n, n == 1 ? "" : "es");
  pthread_mutex_unlock(&g_lock);
  if (rc) {
    logf_("game %d: %s", pid, err);
    char m[300]; snprintf(m, sizeof m, "Amalgam MM: nothing applied. %s", err); notify(m);
    snprintf(m, sizeof m, "Game started: nothing applied. %s", err); amm_server_event(&g_srv, AMM_EV_ERROR, m);
  }
  else {
    logf_("game %d: build %s, %d fixes applied", pid, c.build->id, n);
    for (int i = 0; i < g_nsnaps; i++) snap_free(&g_snaps[i]);
    g_nsnaps = 0;
    for (int i = 0; i < c.nplugins; i++) for (int k = 0; k < c.plugins[i].nfixes; k++) if (c.plugins[i].fixes[k].active) snap_take(&c.plugins[i].fixes[k]);
    for (int i = 0; i < c.nplugins; i++) for (int k = 0; k < c.plugins[i].nfixes; k++) {
      const struct amm_fix *F = &c.plugins[i].fixes[k];
      if (F->active) logf_("  %s/%s%s", F->plugin->id, F->id, F->service_elf && strcmp(F->service_elf, "builtin") ? " (needs its helper: not started in host v0)" : "");
    }
    for (int d = 0; d < g_ndeferred; d++) logf_("  %s: after the game has loaded", g_deferred[d]);
    {
    }
    char m[160]; snprintf(m, sizeof m, "Amalgam MM: %d fix%s applied", n, n == 1 ? "" : "es"); notify(m);
    snprintf(m, sizeof m, "Game started: %d fix%s applied", n, n == 1 ? "" : "es"); amm_server_event(&g_srv, AMM_EV_INFO, m);
  }
  amm_free(&c);
}

int main(void) {
  sceKernelSetProcessName("AmalgamMM.elf");
  mkdir(DIR_DATA, 0755);
  g_log = fopen(DIR_DATA "/host.log", "a");
  seed();
  engine_seed();
  engine_recover();
  logf_("Amalgam Mod Manager host %s", AMM_VERSION);
  tab_probe = access(DIR_DATA "/tab_probe", F_OK) == 0;
  if (tab_probe) logf_("tab probe on: rows with several versions are list widgets; attribute queries are logged");
  g_srv.registry = DIR_DATA "/registry"; g_srv.plugins = DIR_DATA "/plugins"; g_srv.settings = DIR_DATA "/settings.json";
  g_srv.on_change = on_change;
  avoid_load(&g_srv);
  if (g_srv.navoid) logf_("%d unsafe memory range%s learned earlier: not used for plugins", g_srv.navoid, g_srv.navoid == 1 ? "" : "s");
  pick_build();
  g_srv.xmem_size = XMEM_SIZE;
  g_srv.xmem_proven = 1;   /* extra cave space is a near DirectMemory pool mapped from the game's allocator at gameplay */
  if (!g_build[0] || !strcmp(g_build, "01.002.001")) logf_("extra code space available (%lu KB near DirectMemory pool): big loadouts (frame gen + several big mods) can be selected", (unsigned long)(XMEM_SIZE / 1024));
  snprintf(g_srv.game, sizeof g_srv.game, "Waiting for GTA VI");
  if (amm_server_reload(&g_srv)) logf_("setup: %s", g_srv.error);
  for (int i = 0; i < g_srv.ctx.nplugins; i++) for (int k = 0; k < g_srv.ctx.plugins[i].nfixes; k++) choice_changed(&g_srv.ctx.plugins[i].fixes[k]);
  pthread_t th;
  if (pthread_create(&th, NULL, serve, NULL)) { logf_("cannot start the web thread"); return 1; }
  notify("Amalgam Mod Manager ready: port 6170");
  pid_t last = 0;
  last = find_game(); if (last < 0) last = 0;
  if (last > 0) {   /* started before the manager: launch fixes wait for the next start, live ones work now */
    pthread_mutex_lock(&g_lock); g_pid = last;
    snprintf(g_srv.game, sizeof g_srv.game, "GTA VI running (started before the manager): live changes only");
    pthread_mutex_unlock(&g_lock);
    logf_("game %d already running: adopted for live changes; launch fixes apply at its next start", last);
    { pid_t p2 = last; struct amm_mem_io io = {&p2, io_read, io_write}; int r = tab_reattach(DIR_DATA "/tab_rows.bin", last, &io);
      if (r > 0) logf_("game %d: reconnected to its Mods tab (%d rows)", last, r); else logf_("game %d: its Mods tab (if any) is not connected; restart the game to use it", last);
      for (int i = 0; i < g_srv.ctx.nplugins; i++) for (int k = 0; k < g_srv.ctx.plugins[i].nfixes; k++) {
        const struct amm_fix *F = &g_srv.ctx.plugins[i].fixes[k];
        if (F->active && amm_fix_state(F, &io) == 1) snap_take(F);
      }
      amm_server_event(&g_srv, AMM_EV_INFO, r > 0 ? "Manager restarted: connected to the running game and its Mods tab"
                                                  : "Manager restarted: connected to the running game (restart the game to use the Mods tab)"); }
    notify("Amalgam MM: GTA VI already running. Live changes work now; launch fixes apply next start");
  }
  for (;;) {
    pid_t pid = find_game();
    if (pid > 0 && pid != last) { last = pid; logf_("game %d started", pid); patch_launch(pid); }
    apply_deferred();
    if (g_rebaseline_pending) {   /* a deferred batch just changed game code in gameplay: re-attach a resident FG engine */
      g_rebaseline_pending = 0;
      char msg[200]; amm_server_lock(&g_srv);
      int rc = engine_rebaseline(&g_srv.ctx, msg, sizeof msg);
      amm_server_unlock(&g_srv);
      engine_report(rc, msg);
    }
    engine_tick();
    if (pid > 0) watchdog();
    notify_pending();
    if (pid > 0 && pid == last) {   /* the Mods tab and the manager stay in step */
      pid_t p2 = pid; struct amm_mem_io io = {&p2, io_read, io_write};
      tab_sync(&g_srv, &io);
      if (tab_probe) {   /* research: which attributes the game asks our rows for */
        uint32_t ids[64], callers[64]; int rows[64]; int n = tab_queries(&io, ids, rows, callers, 64);
        static uint64_t seen[256];   /* log each (attribute, caller) once */
        for (int i = 0; i < n; i++) {
          uint64_t key = ((uint64_t)callers[i] << 32) | ids[i]; int dup = 0;
          for (int k = 0; k < 256 && seen[k]; k++) if (seen[k] == key + 1) dup = 1;
          if (dup) continue;
          for (int k = 0; k < 256; k++) if (!seen[k]) { seen[k] = key + 1; break; }
          logf_("tab probe: attribute %#x asked from %#x (row %d)", ids[i], callers[i], rows[i]);
        }
      }
    }
    if (pid <= 0 && last) {
      tab_forget();
      pthread_mutex_lock(&g_lock); g_ndeferred = 0; g_ntripped = 0; pthread_mutex_unlock(&g_lock);
      pthread_mutex_lock(&g_lock); g_pid = 0; snprintf(g_srv.game, sizeof g_srv.game, "Waiting for GTA VI"); pthread_mutex_unlock(&g_lock);
      logf_("game %d closed", last); last = 0; g_xmem_done = 0; g_rebaseline_pending = 0;
    }
    usleep(pid > 0 ? (tab_probe ? 50000 : 500000) : 2000);
  }
}
