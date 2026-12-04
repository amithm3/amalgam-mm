/* Amalgam Mod Manager host for the PS5 (v0: byte fixes; services come later).
 *
 * - Seeds /data/amalgam/ with the registry (every start) and the bundled plugins (first start only, so an uninstall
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
#define DIR_DATA "/data/amalgam"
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
  return 0;   /* a live write that fails never undoes the saved choice: it applies at the next launch */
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
  /* wait until the eboot is mapped (the fingerprint's first site reads back non-zero), then stop the game once */
  uint8_t b[16]; int mapped = 0;
  for (int i = 0; i < 20000 && find_game() == pid; i++) {
    if (!kernel_proc_copyout(pid, (intptr_t)(BASE + 0x1000), b, sizeof b) && (b[0] | b[1] | b[2] | b[3])) { mapped = 1; break; }
    usleep(1000);
  }
  if (!mapped) { logf_("game %d: code never mapped; nothing applied", pid); return; }
  if (kill(pid, SIGSTOP)) { logf_("game %d: could not pause it; nothing applied", pid); return; }
  usleep(1000);
  struct amm_ctx c = {0}; char err[AMM_ERR] = ""; int n = 0, rc;
  rc = amm_load_registry(&c, DIR_DATA "/registry", err) || amm_load_plugins(&c, DIR_DATA "/plugins", err) ||
       amm_detect_build(&c, &io, err) || amm_resolve(&c, DIR_DATA "/settings.json", err) || amm_layout(&c, err) ||
       amm_apply(&c, &io, err);
  for (int i = 0; i < c.nplugins; i++) for (int k = 0; k < c.plugins[i].nfixes; k++)
    if (c.plugins[i].fixes[k].active && (!c.plugins[i].fixes[k].service_elf || !strcmp(c.plugins[i].fixes[k].service_elf, "builtin"))) n++;
  int tab_rows = 0; char tab_err[AMM_ERR] = "";
  if (!rc) for (int i = 0; i < c.nplugins; i++) for (int k = 0; k < c.plugins[i].nfixes; k++) {
    const struct amm_fix *F = &c.plugins[i].fixes[k];
    if (F->active && !strcmp(F->feature, "manager.settings_tab")) tab_rows = tab_install(&c, &io, tab_err);
  }
  kill(pid, SIGCONT);
  if (tab_rows > 0) { logf_("game %d: Mods tab installed in Settings (%d rows)", pid, tab_rows); tab_save(DIR_DATA "/tab_rows.bin", pid); }
  else if (tab_err[0]) {
    logf_("game %d: Mods tab not installed: %s", pid, tab_err);
    char m[300]; snprintf(m, sizeof m, "The Mods tab could not be added to the game's Settings: %s", tab_err); amm_server_event(&g_srv, AMM_EV_ERROR, m);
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
  logf_("Amalgam Mod Manager host %s", AMM_VERSION);
  tab_probe = access(DIR_DATA "/tab_probe", F_OK) == 0;
  if (tab_probe) logf_("tab probe on: rows with several versions are list widgets; attribute queries are logged");
  g_srv.registry = DIR_DATA "/registry"; g_srv.plugins = DIR_DATA "/plugins"; g_srv.settings = DIR_DATA "/settings.json";
  g_srv.on_change = on_change;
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
      pthread_mutex_lock(&g_lock); g_pid = 0; snprintf(g_srv.game, sizeof g_srv.game, "Waiting for GTA VI"); pthread_mutex_unlock(&g_lock);
      logf_("game %d closed", last); last = 0;
    }
    usleep(pid > 0 ? (tab_probe ? 50000 : 500000) : 2000);
  }
}
