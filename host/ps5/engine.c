/* Frame-generation engines run as manager services.
 *
 * Each engine is a provider's own released launcher (GPL-3.0), bundled with the host, started through the local loader
 * before the game launches, and driven through its own settings file so that it does frame generation only: the
 * manager's plugins provide every other fix.
 *   gk-lsfg/framegen       Amalgam v0.10.6's engine (gk-lzp-lsfg based); /data/lpz/gk.txt, re-read every second (live)
 *   lpz-framegen/framegen  LPZ Framegen v1.3.3; /data/lpz/config.txt, read at game launch
 *   ps5-mvfg/framegen      ps5-mvfg v0.8 (auto-baseps5.elf, 22 MB: not bundled, loaded from its plugin folder);
 *                          /data/ps5-fg-* flag files, frame-gen flags read live
 * gk and LPZ stamp /data/lpz/auto.pid (pid, boot time, time) and refuse a second launcher; ps5-mvfg locks
 * /data/ps5-fg-auto.pid. One engine runs at a time; the host records which one it started in /data/amalgam/engine.txt. */
#include "engine.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern const unsigned char amalgam_engine_elf[], amalgam_engine_elf_end[];
extern const unsigned char lpz_engine_elf[], lpz_engine_elf_end[];


#define AUTO_PID "/data/lpz/auto.pid"
#define ENGINE_TXT "/data/amalgam/engine.txt"

static long setting(const struct amm_fix *F, const char *id, long def) {
  for (int s = 0; F && s < F->nsettings; s++) if (!strcmp(F->settings[s].id, id)) return F->settings[s].value;
  return def;
}
static int write_if_changed(const char *path, const char *t) {
  char old[2048] = ""; FILE *f = fopen(path, "r");
  if (f) { size_t n = fread(old, 1, sizeof old - 1, f); old[n] = 0; fclose(f); }
  if (!strcmp(old, t)) return 0;   /* unchanged: the engine would re-read it for nothing */
  mkdir("/data/lpz", 0777);
  char tmp[256]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
  f = fopen(tmp, "w"); if (!f) return -1;
  fputs(t, f); fclose(f);
  return rename(tmp, path);
}

/* Amalgam engine: gk.txt with frame generation only (every other Amalgam feature off) */
static int cfg_amalgam(int on, const struct amm_fix *F) {
  char t[700];
  snprintf(t, sizeof t,
           "fg=%d\nfps_target=%ld\ndrs_min=%ld\ndrs_max=%ld\nsharp=%ld\nfila=3\n"
           "no_vignette=0\nno_dof=0\nno_dark_edges=0\nno_lens_flare=0\nskip_intro=0\n"
           "low_shadows=0\nlow_volumetric=0\nlow_reflections=0\nlow_bvh=0\nmotion_blur=1\nweather_fix=0\nclose_fix=0\n"
           "fps_counter=0\nmenu_combo=0\nfg_combo=1\ngame_menu=0\nmulti_session=1\n",
           on, setting(F, "target", 40), setting(F, "drs_min", 55), setting(F, "drs_max", 65), setting(F, "sharp", 4));
  return write_if_changed("/data/lpz/gk.txt", t);
}

/* LPZ: merge our keys into config.txt, keeping LPZ's own (mode, presets, internal state) */
static int cfg_lpz(int on, const struct amm_fix *F) {
  struct { const char *k; long v; } ours[] = {
    {"frame_gen", on}, {"res_pct", setting(F, "scale", 60)}, {"nitidez", setting(F, "sharp", 4)},
    {"gfx_leve", 0}, {"no_vignette", 0}, {"weather_fix", 0}, {"network", 0},
  };
  const int n = (int)(sizeof ours / sizeof *ours);
  char out[2048] = ""; size_t o = 0; int seen[8] = {0};
  FILE *f = fopen("/data/lpz/config.txt", "r");
  if (f) {
    char l[160];
    while (fgets(l, sizeof l, f) && o < sizeof out - 160) {
      int mine = -1;
      for (int i = 0; i < n; i++) { size_t kl = strlen(ours[i].k); if (!strncmp(l, ours[i].k, kl) && l[kl] == '=') mine = i; }
      if (mine >= 0) { o += (size_t)snprintf(out + o, sizeof out - o, "%s=%ld\n", ours[mine].k, ours[mine].v); seen[mine] = 1; }
      else o += (size_t)snprintf(out + o, sizeof out - o, "%s", l);
    }
    fclose(f);
  }
  for (int i = 0; i < n && o < sizeof out - 64; i++) if (!seen[i]) o += (size_t)snprintf(out + o, sizeof out - o, "%s=%ld\n", ours[i].k, ours[i].v);
  return write_if_changed("/data/lpz/config.txt", out);
}

/* ps5-mvfg: settings are flag files in /data (their existence counts) */
static void flag(const char *name, int on) {
  char p[96]; snprintf(p, sizeof p, "/data/ps5-fg-%s", name);
  if (on) { if (access(p, F_OK)) { FILE *f = fopen(p, "w"); if (f) fclose(f); } }
  else remove(p);
}
static int cfg_mvfg(int on, const struct amm_fix *F) {
  long mode = setting(F, "mode", 30), gen = setting(F, "gen", 0), sharp = setting(F, "sharp", 0);
  flag("off", !on);
  flag("patch-120hz", on && mode == 40);
  static const char *const GEN[] = {"lsfg", "fsr3", "hybrid", "mvfg"};
  for (int g = 0; g < 4; g++) flag(GEN[g], on && gen == g);
  static const char *const RCAS[] = {"rcas-low", "rcas-med", "rcas-high"};
  for (int r = 0; r < 3; r++) flag(RCAS[r], on && sharp == r + 1);
  /* its other patches stay off: the manager's plugins provide those */
  flag("patch-closefix-off", 1); flag("keep-pssr", 1);
  static const char *const MINE[] = {"patch-fps-unlock", "patch-fps-40", "patch-fps-full", "patch-noblur", "patch-fpscounter", "patch-skipintro"};
  for (int i = 0; i < 6; i++) flag(MINE[i], 0);
  return 0;
}

struct engine {
  const char *ref, *file, *name;
  const unsigned char *elf, *end;
  int (*cfg)(int on, const struct amm_fix *F);
  int live;    /* re-reads its settings while the game runs */
  const char *pidfile;   /* its launcher's lock */
  int heartbeat;         /* the lock carries a time that must be fresh (gk, LPZ); else the pid must just be alive */
};
static const struct engine ENGINES[] = {
  {"gk-lsfg/framegen", "/data/amalgam/plugins/gk-lsfg/amalgam-engine.elf", "gk", amalgam_engine_elf, amalgam_engine_elf_end, cfg_amalgam, 1, AUTO_PID, 1},
  {"lpz-framegen/framegen", "/data/amalgam/plugins/lpz-framegen/lpz-engine.elf", "LPZ", lpz_engine_elf, lpz_engine_elf_end, cfg_lpz, 0, AUTO_PID, 1},
  {"ps5-mvfg/framegen", "/data/amalgam/plugins/ps5-mvfg/mvfg-engine.elf", "mvfg", NULL, NULL, cfg_mvfg, 1, "/data/ps5-fg-auto.pid", 0},
};
#define NENGINES ((int)(sizeof ENGINES / sizeof *ENGINES))

void engine_seed(void) {
  for (int e = 0; e < NENGINES; e++) {
    if (!ENGINES[e].elf) continue;   /* not bundled: installed into its plugin folder */
    size_t n = (size_t)(ENGINES[e].end - ENGINES[e].elf);
    struct stat st;
    if (!stat(ENGINES[e].file, &st) && (size_t)st.st_size == n) continue;
    char dir[256]; snprintf(dir, sizeof dir, "%s", ENGINES[e].file); char *sl = strrchr(dir, '/'); if (sl) *sl = 0;
    mkdir(dir, 0755);
    char tmp[300]; snprintf(tmp, sizeof tmp, "%s.tmp", ENGINES[e].file);
    FILE *f = fopen(tmp, "wb"); if (!f) continue;
    int bad = fwrite(ENGINES[e].elf, 1, n, f) != n;
    if (fclose(f)) bad = 1;
    if (!bad) rename(tmp, ENGINES[e].file); else remove(tmp);
  }
}

static int pid_of(const struct engine *e) {
  FILE *f = fopen(e->pidfile, "r"); int pid = 0; long x = 0, t = 0;
  if (!f) return 0;
  int n = fscanf(f, "%d %ld %ld", &pid, &x, &t);
  fclose(f);
  if (n < 1 || pid <= 0 || kill(pid, 0)) return 0;
  if (e->heartbeat) { long now = (long)time(NULL); if (n < 3 || now - t < 0 || now - t >= 15) return 0; }
  return pid;
}
int engine_pid(void) {
  for (int e = 0; e < NENGINES; e++) { int p = pid_of(&ENGINES[e]); if (p) return p; }
  return 0;
}
static void stop(const struct engine *e, int pid) {
  kill(pid, SIGKILL); remove(e->pidfile);
  if (!strcmp(e->name, "mvfg")) {   /* its armed payload and arm marker too */
    FILE *f = fopen("/data/ps5-fg-armed.pid", "r"); int ap = 0;
    if (f) { if (fscanf(f, "%d", &ap) != 1) ap = 0; fclose(f); }
    if (ap > 0) kill(ap, SIGKILL);
    remove("/data/ps5-fg-armed.pid"); remove("/data/ps5-fg-autoarm");
  }
  remove(ENGINE_TXT);
}

static int launch(const unsigned char *p, const unsigned char *end) {
  int s = socket(AF_INET, SOCK_STREAM, 0); if (s < 0) return -1;
  struct sockaddr_in a; memset(&a, 0, sizeof a);
  a.sin_family = AF_INET; a.sin_port = htons(9021); a.sin_addr.s_addr = htonl(0x7f000001);
  if (connect(s, (struct sockaddr *)&a, sizeof a)) { close(s); return -1; }
  int rc = 0;
  while (p < end) { size_t n = (size_t)(end - p) > 65536 ? 65536 : (size_t)(end - p); ssize_t w = write(s, p, n); if (w <= 0) { rc = -1; break; } p += w; }
  close(s);
  return rc;
}

static const struct amm_fix *find(const struct amm_ctx *c, const char *ref) {
  for (int i = 0; i < c->nplugins; i++) for (int k = 0; k < c->plugins[i].nfixes; k++) {
    char r[160]; snprintf(r, sizeof r, "%s/%s", c->plugins[i].id, c->plugins[i].fixes[k].id);
    if (!strcmp(r, ref)) return &c->plugins[i].fixes[k];
  }
  return NULL;
}
static void running_set(const char *ref) {
  FILE *f = fopen(ENGINE_TXT, "w"); if (f) { fprintf(f, "%s\n", ref); fclose(f); }
}
static int running_is(const char *ref) {
  char l[160] = ""; FILE *f = fopen(ENGINE_TXT, "r");
  if (f) { if (!fgets(l, sizeof l, f)) l[0] = 0; fclose(f); }
  l[strcspn(l, "\r\n")] = 0;
  return !strcmp(l, ref);
}

int engine_sync(const struct amm_ctx *c, int game_running, char *msg, size_t msglen) {
  msg[0] = 0;
  const struct engine *want = NULL; const struct amm_fix *WF = NULL;
  for (int e = 0; e < NENGINES; e++) {
    const struct amm_fix *F = find(c, ENGINES[e].ref);
    if (F && F->active && F->plugin->enabled && F->service_ready) { want = &ENGINES[e]; WF = F; }
  }
  int pid = 0; const struct engine *have = NULL, *any = NULL;
  for (int e = 0; e < NENGINES; e++) {
    int p = pid_of(&ENGINES[e]);
    if (!p) continue;
    if (!any) { any = &ENGINES[e]; pid = p; }
    if (running_is(ENGINES[e].ref)) { have = &ENGINES[e]; pid = p; }
  }
  if (!have) have = NULL;

  if (want && have == want) {   /* running: keep its settings in line */
    if (want->cfg(1, WF)) { snprintf(msg, msglen, "could not write the %s engine's settings", want->name); return -1; }
    return 0;
  }
  if (pid && have != want) {    /* another engine (or one the host didn't start) holds the slot */
    if (have) have->cfg(0, find(c, have->ref));
    if (game_running) {
      if (want) { snprintf(msg, msglen, "Frame generation (%s) starts with the next game launch", want->name); return 1; }
      snprintf(msg, msglen, "Frame generation off; its engine stops when the game closes");
      return 1;
    }
    stop(have ? have : any, pid);
    if (!want) { snprintf(msg, msglen, "Frame generation off: engine stopped"); return 3; }
    pid = 0;
  }
  if (!want) return 0;
  if (want->cfg(1, WF)) { snprintf(msg, msglen, "could not write the %s engine's settings", want->name); return -1; }
  if (game_running) { snprintf(msg, msglen, "Frame generation (%s) starts with the next game launch", want->name); return 1; }
  int lrc;
  if (want->elf) lrc = launch(want->elf, want->end);
  else {   /* read the plugin's ELF from disk */
    FILE *f = fopen(want->file, "rb"); unsigned char *b = NULL; long n = 0;
    if (f && !fseek(f, 0, SEEK_END) && (n = ftell(f)) > 0 && !fseek(f, 0, SEEK_SET) && (b = malloc((size_t)n)) && fread(b, 1, (size_t)n, f) == (size_t)n)
      lrc = launch(b, b + n);
    else lrc = -1;
    if (f) fclose(f);
    free(b);
  }
  if (lrc) { snprintf(msg, msglen, "could not start the %s frame-generation engine (loader on port 9021)", want->name); return -1; }
  running_set(want->ref);
  snprintf(msg, msglen, "Frame generation (%s): engine started, ready for the next game launch", want->name);
  return 2;
}
