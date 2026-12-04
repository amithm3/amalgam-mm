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
static void seed(void) {
  mkdir(DIR_DATA, 0755); mkdir(DIR_DATA "/registry", 0755); mkdir(DIR_DATA "/plugins", 0755);
  int first = access(DIR_DATA "/plugins/.seeded", F_OK) != 0;
  for (int i = 0; i < BUNDLE_N; i++) {
    if (BUNDLE[i].seed_once && !first) continue;
    char path[512]; snprintf(path, sizeof path, DIR_DATA "/%s", BUNDLE[i].path);
    char dir[512]; snprintf(dir, sizeof dir, "%s", path); char *sl = strrchr(dir, '/'); if (sl) { *sl = 0; mkdir(dir, 0755); }
    if (write_file(path, BUNDLE[i].data)) logf_("seed: cannot write %s", path);
  }
  if (first) { FILE *m = fopen(DIR_DATA "/plugins/.seeded", "w"); if (m) fclose(m); logf_("first start: bundled plugins installed"); }
}

/* ---------- live changes from the UI ---------- */

/* called by the server after a change was accepted; switches live fixes in the running game */
static int on_change(struct amm_server *s, char *err) {
  (void)err;
  pthread_mutex_lock(&g_lock);
  pid_t pid = g_pid;
  int changed = 0, later = 0, failed = 0;
  if (pid > 0) {
    struct amm_mem_io io = {&pid, io_read, io_write};
    for (int i = 0; i < s->ctx.nplugins; i++)
      for (int k = 0; k < s->ctx.plugins[i].nfixes; k++) {
        struct amm_fix *F = &s->ctx.plugins[i].fixes[k];
        if (F->service_elf) continue;
        int st = amm_fix_state(F, &io);
        if (st < 0 || st == F->active) continue;   /* already right, or not ours to touch */
        int movable = 0;
        for (int m = 0; m < F->nmems; m++) if (!F->mems[m].pinned) movable = 1;
        if (F->apply == AMM_LAUNCH || movable) { later++; continue; }
        char e[AMM_ERR] = "";
        int paused = F->apply == AMM_PAUSED && !kill(pid, SIGSTOP);
        if (paused) usleep(2000);
        int rc = F->active ? amm_fix_apply(F, &io, e) : amm_fix_revert(F, &io, e);
        if (paused) kill(pid, SIGCONT);
        if (rc) { failed++; logf_("live: %s", e); } else { changed++; logf_("live: %s/%s %s", F->plugin->id, F->id, F->active ? "on" : "off"); }
      }
    if (changed || later || failed) {
      char m[200]; snprintf(m, sizeof m, "Amalgam MM: %d change%s applied now%s%s", changed, changed == 1 ? "" : "s",
                            later ? ", the rest at the next game launch" : "", failed ? " (some failed, see host.log)" : "");
      notify(m);
    }
  }
  pthread_mutex_unlock(&g_lock);
  return 0;   /* a live write that fails never undoes the saved choice: it applies at the next launch */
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
    if (c.plugins[i].fixes[k].active && !c.plugins[i].fixes[k].service_elf) n++;
  kill(pid, SIGCONT);
  pthread_mutex_lock(&g_lock);
  g_pid = rc ? 0 : pid;
  if (rc) snprintf(g_srv.game, sizeof g_srv.game, "GTA VI running: nothing applied");
  else snprintf(g_srv.game, sizeof g_srv.game, "GTA VI running: %d fix%s applied", n, n == 1 ? "" : "es");
  pthread_mutex_unlock(&g_lock);
  if (rc) { logf_("game %d: %s", pid, err); char m[300]; snprintf(m, sizeof m, "Amalgam MM: nothing applied. %s", err); notify(m); }
  else {
    logf_("game %d: build %s, %d fixes applied", pid, c.build->id, n);
    for (int i = 0; i < c.nplugins; i++) for (int k = 0; k < c.plugins[i].nfixes; k++) {
      const struct amm_fix *F = &c.plugins[i].fixes[k];
      if (F->active) logf_("  %s/%s%s", F->plugin->id, F->id, F->service_elf ? " (needs its helper: not started in host v0)" : "");
    }
    char m[160]; snprintf(m, sizeof m, "Amalgam MM: %d fix%s applied", n, n == 1 ? "" : "es"); notify(m);
  }
  amm_free(&c);
}

int main(void) {
  sceKernelSetProcessName("AmalgamMM.elf");
  mkdir(DIR_DATA, 0755);
  g_log = fopen(DIR_DATA "/host.log", "a");
  seed();
  logf_("Amalgam Mod Manager host %s", AMM_VERSION);
  g_srv.registry = DIR_DATA "/registry"; g_srv.plugins = DIR_DATA "/plugins"; g_srv.settings = DIR_DATA "/settings.json";
  g_srv.on_change = on_change;
  snprintf(g_srv.game, sizeof g_srv.game, "Waiting for GTA VI");
  if (amm_server_reload(&g_srv)) logf_("setup: %s", g_srv.error);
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
    notify("Amalgam MM: GTA VI already running. Live changes work now; launch fixes apply next start");
  }
  for (;;) {
    pid_t pid = find_game();
    if (pid > 0 && pid != last) { last = pid; logf_("game %d started", pid); patch_launch(pid); }
    if (pid <= 0 && last) {
      pthread_mutex_lock(&g_lock); g_pid = 0; snprintf(g_srv.game, sizeof g_srv.game, "Waiting for GTA VI"); pthread_mutex_unlock(&g_lock);
      logf_("game %d closed", last); last = 0;
    }
    usleep(pid > 0 ? 500000 : 2000);
  }
}
