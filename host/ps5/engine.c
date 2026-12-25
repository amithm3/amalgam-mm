/* Frame-generation engines run as manager services.
 *
 * Each engine is a provider's own released launcher (GPL-3.0), bundled with the host, started through the local loader
 * before the game launches, and driven through its own settings file so that it does frame generation only: the
 * manager's plugins provide every other fix.
 *   amalgam/framegen       Amalgam v0.10.6's engine (gk-lzp-lsfg based); /data/lpz/gk.txt, re-read every second (live)
 *                          (01.003.001 has its own build of it: patches/amalgam-01.003.001.patch)
 *   lpz-framegen/framegen  LPZ Framegen v1.3.3; /data/lpz/config.txt, read at game launch
 *   ps5-mvfg/framegen      ps5-mvfg v0.8 (auto-baseps5.elf, 22 MB: not bundled, loaded from its plugin folder);
 *                          /data/ps5-fg-* flag files, frame-gen flags read live
 * gk and LPZ stamp /data/lpz/auto.pid (pid, boot time, time) and refuse a second launcher; ps5-mvfg locks
 * /data/ps5-fg-auto.pid. One engine runs at a time; the host records which one it started in /data/amalgam-mm/plugins/<plugin>/engine.txt. */
#include "engine.h"
#ifndef DATA_ROOT
#define DATA_ROOT ""
#endif
#define D(p) DATA_ROOT p
#include <arpa/inet.h>
#include <dirent.h>
#ifndef ENGINE_TEST
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#endif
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
extern const unsigned char amalgam3_engine_elf[], amalgam3_engine_elf_end[];
extern const unsigned char lpz_engine_elf[], lpz_engine_elf_end[];
extern const unsigned char vicetuner_engine_elf[], vicetuner_engine_elf_end[];


#define AUTO_PID D("/data/lpz/auto.pid")
#define ENGINE_TXT D("/data/amalgam-mm/engine.txt")  /* which engine the host started this session (one at a time) */

static long setting(const struct amm_fix *F, const char *id, long def) {
  for (int s = 0; F && s < F->nsettings; s++) if (!strcmp(F->settings[s].id, id)) return F->settings[s].value;
  return def;
}
static int write_if_changed(const char *path, const char *t) {
  char old[2048] = ""; FILE *f = fopen(path, "r");
  if (f) { size_t n = fread(old, 1, sizeof old - 1, f); old[n] = 0; fclose(f); }
  if (!strcmp(old, t)) return 0;   /* unchanged: the engine would re-read it for nothing */
  char dir[256]; snprintf(dir, sizeof dir, "%s", path);   /* make the config's own directory */
  char *sl = strrchr(dir, '/'); if (sl) { *sl = 0; mkdir(dir, 0777); }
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
           "fps_counter=%ld\nmenu_combo=0\nfg_combo=1\ngame_menu=0\nmulti_session=1\n",
           on, setting(F, "target", 40), setting(F, "drs_min", 55), setting(F, "drs_max", 65), setting(F, "sharp", 4),
           setting(F, "fps_counter", 0));
  return write_if_changed(D("/data/lpz/gk.txt"), t);
}

/* LPZ: merge our keys into config.txt, keeping LPZ's own (mode, presets, internal state) */
static int cfg_lpz(int on, const struct amm_fix *F) {
  struct { const char *k; long v; } ours[] = {
    {"frame_gen", on}, {"res_pct", setting(F, "scale", 60)}, {"nitidez", setting(F, "sharp", 4)},
    {"motion_blur", setting(F, "mblur", 0)},
    {"gfx_leve", 0}, {"no_vignette", 0}, {"weather_fix", 0}, {"network", setting(F, "network", 0)},
  };
  const int n = (int)(sizeof ours / sizeof *ours);
  char out[2048] = ""; size_t o = 0; int seen[16] = {0};
  FILE *f = fopen(D("/data/lpz/config.txt"), "r");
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
  return write_if_changed(D("/data/lpz/config.txt"), out);
}

/* ps5-mvfg: settings are flag files in /data (their existence counts) */
static void flag(const char *name, int on) {
  char p[512]; snprintf(p, sizeof p, D("/data/ps5-fg-%s"), name);
  if (on) { if (access(p, F_OK)) { FILE *f = fopen(p, "w"); if (f) fclose(f); } }
  else remove(p);
}
static int cfg_mvfg(int on, const struct amm_fix *F) {
  long mode = setting(F, "mode", 30), gen = setting(F, "gen", 0), sharp = setting(F, "sharp", 0);
  flag("off", !on);
  flag("patch-120hz", on && mode == 40);
  /* v0.9 generators: MOTION (gen 0, native, no flag), FSR3 (gen 1), LSFG (gen 2). HYBRID and the old MVFG flag are gone. */
  flag("fsr3", on && gen == 1);
  flag("lsfg", on && gen == 2);
  static const char *const RCAS[] = {"rcas-low", "rcas-med", "rcas-high"};
  for (int r = 0; r < 3; r++) flag(RCAS[r], on && sharp == r + 1);
  long output = setting(F, "output", 0), render = setting(F, "render", 0);
  flag("output-4k", on && output == 1);
  flag("render-1080", on && render == 1080);
  flag("render-720", on && render == 720);
  flag("stats", on && setting(F, "stats", 0));
  flag("upscaler-taa", on && setting(F, "upscaler", 0) == 1);
  long color = setting(F, "color", 0);
  flag("color-subtle", on && color == 1);
  flag("color-vivid", on && color == 2);
  flag("color-cinema", on && color == 3);
  flag("lodbias-auto", on && setting(F, "texture", 0));
  /* its other patches stay off: the manager's plugins provide those */
  flag("patch-closefix-off", 1); flag("keep-pssr", 1);
  static const char *const MINE[] = {"patch-fps-unlock", "patch-fps-40", "patch-fps-full"};
  for (int i = 0; i < 3; i++) flag(MINE[i], 0);
  return 0;
}

/* ViceTuner: config.txt with frame generation only (its own fps/FG; every other ViceTuner patch off, since the
 * manager's plugins own weather, close fix, no-vignette, lighter graphics, etc.). It re-reads this at each launch. */
static int cfg_vicetuner(int on, const struct amm_fix *F) {
  long ad = setting(F, "anti_downgrade", 0), hr = setting(F, "highres", 0);
  char t[760];
  snprintf(t, sizeof t,
           "fps=%ld\nfg=%d\nres_pct=%ld\nrefresh_hz=auto\noutput_res=0\nmotion_blur=0\ndrs=%ld\n"
           "low_shadows=0\nlow_reflections=0\nlow_volumetric=0\nlow_bvh=0\nlod_scale=0\n"
           "sky_fix=%ld\nlod_lock=%ld\nquality_lock=%ld\nno_vignette=0\nno_grain=%ld\nno_ca=%ld\nweather_fix=0\nclose_fix=0\n"
           "pro_highres=%ld\nbase_highres=%ld\npro_rt_half=0\npro_taa2u=0\nlfc=%ld\npreset=%ld\nweb_port=6160\n",
           setting(F, "fps", 40), on, setting(F, "scale", 55), setting(F, "drs", 0),
           ad, ad, ad, setting(F, "no_grain", 0), setting(F, "no_ca", 0), hr, hr, setting(F, "lfc", 0),
           setting(F, "preset", 0));
  return write_if_changed(D("/data/vicetuner/config.txt"), t);
}

/* ---------- containers ----------
 * An engine's namespace (the files it reads and writes) is parked before it starts, so it sees only what the manager
 * writes; when it stops, what it wrote goes to its run folder and the parked files come back exactly as they were. */
struct ns { const char *dir, *prefix; const char *const *keep; const char *const *extra; };
static const char *const KEEP_LPZ[] = {"lossless.pack", "lossless.pack.lpz-guard-backup", NULL};
static const char *const NONE[] = {NULL};
static const char *const EXTRA_MVFG[] = {D("/data/user/patches/xml_prospero/PPSA38500.xml"), NULL};   /* PS Patch System: ps5-mvfg applies it */
static const struct ns NS_LPZ = {D("/data/lpz"), "", KEEP_LPZ, NONE};
static const struct ns NS_MVFG = {D("/data"), "ps5-fg-", NONE, EXTRA_MVFG};
static const struct ns NS_VICETUNER = {D("/data/vicetuner"), "", NONE, NONE};

static int rm_rf(const char *path) {   /* a file, or a folder and everything in it */
  struct stat st;
  if (lstat(path, &st)) return 0;
  if (S_ISDIR(st.st_mode)) {
    DIR *d = opendir(path); struct dirent *e;
    if (d) {
      while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char p[512]; snprintf(p, sizeof p, "%s/%s", path, e->d_name); rm_rf(p);
      }
      closedir(d);
    }
    return rmdir(path);
  }
  return unlink(path);
}
static int kept(const struct ns *n, const char *name) {
  for (int i = 0; n->keep[i]; i++) if (!strcmp(n->keep[i], name)) return 1;
  return 0;
}
/* moves every entry of the namespace into to/ (replacing what is there); extras go to to/extra-<n> */
static int move_ns(const struct ns *n, const char *to) {
  mkdir(to, 0755);
  int moved = 0;
  DIR *d = opendir(n->dir); struct dirent *e;
  if (d) {
    while ((e = readdir(d))) {
      if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
      if (strncmp(e->d_name, n->prefix, strlen(n->prefix)) || kept(n, e->d_name)) continue;
      char src[512], dst[512];
      snprintf(src, sizeof src, "%s/%s", n->dir, e->d_name); snprintf(dst, sizeof dst, "%s/%s", to, e->d_name);
      rm_rf(dst);
      if (!rename(src, dst)) moved++;
    }
    closedir(d);
  }
  for (int i = 0; n->extra[i]; i++) {
    char dst[512]; snprintf(dst, sizeof dst, "%s/extra-%d", to, i);
    if (!access(n->extra[i], F_OK)) { rm_rf(dst); if (!rename(n->extra[i], dst)) moved++; }
  }
  return moved;
}
/* puts back what move_ns parked */
static int restore_ns(const struct ns *n, const char *from) {
  int moved = 0;
  DIR *d = opendir(from); struct dirent *e;
  if (!d) return 0;
  while ((e = readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    char src[512], dst[512]; snprintf(src, sizeof src, "%s/%s", from, e->d_name);
    if (!strncmp(e->d_name, "extra-", 6)) { int i = atoi(e->d_name + 6); int k = 0; while (n->extra[k]) k++;
      if (i < 0 || i >= k) continue; snprintf(dst, sizeof dst, "%s", n->extra[i]); }
    else snprintf(dst, sizeof dst, "%s/%s", n->dir, e->d_name);
    rm_rf(dst);
    if (!rename(src, dst)) moved++;
  }
  closedir(d);
  return moved;
}

struct engine {
  const char *id;        /* names this engine in engine.txt: its fix, and the game build when a fix has one engine per build */
  const char *ref, *file, *name;
  const unsigned char *elf, *end;
  int (*cfg)(int on, const struct amm_fix *F);
  int live;    /* re-reads its settings while the game runs */
  const char *pidfile;   /* its launcher's lock */
  int heartbeat;         /* the lock carries a time that must be fresh (gk, LPZ); else the pid must just be alive */
  const struct ns *ns;   /* its container */
  const char *const *helpers;   /* process names of its own helpers (unique names only: never a shared payload.elf) */
  int rebaseline;        /* a third-party resident patcher that captures a baseline of game code when it attaches and
                            crashes the game if that code changes afterwards (ViceTuner's anti-conflict check). For such
                            an engine the manager restarts it AFTER the deferred caves are applied, so it re-attaches to
                            the already-modified game. gk/LPZ/mvfg do not need this (gk is the manager's own, coordinated). */
};
static const char *const HELP_GK[] = {"Amalgam-boot.elf", "Amalgam-fg.elf", NULL};
static const char *const HELP_MVFG[] = {"ps5-mvfg.elf", NULL};
static const char *const HELP_VICETUNER[] = {"ViceTuner.elf", NULL};
static const char *const HELP_NONE[] = {NULL};   /* LPZ's helpers run as the generic payload.elf: not stopped by name */
static const struct engine ENGINES[] = {
  {"amalgam/framegen", "amalgam/framegen", D("/data/amalgam-mm/plugins/amalgam/amalgam-engine.elf"), "gk", amalgam_engine_elf, amalgam_engine_elf_end, cfg_amalgam, 1, AUTO_PID, 1, &NS_LPZ, HELP_GK, 0},
  {"lpz-framegen/framegen", "lpz-framegen/framegen", D("/data/amalgam-mm/plugins/lpz-framegen/lpz-engine.elf"), "LPZ", lpz_engine_elf, lpz_engine_elf_end, cfg_lpz, 0, AUTO_PID, 1, &NS_LPZ, HELP_NONE, 0},
  {"ps5-mvfg/framegen", "ps5-mvfg/framegen", D("/data/amalgam-mm/plugins/ps5-mvfg/mvfg-engine.elf"), "mvfg", NULL, NULL, cfg_mvfg, 1, D("/data/ps5-fg-auto.pid"), 0, &NS_MVFG, HELP_MVFG, 0},
  {"vicetuner/framegen", "vicetuner/framegen", D("/data/amalgam-mm/plugins/vicetuner/vicetuner-engine.elf"), "vicetuner", vicetuner_engine_elf, vicetuner_engine_elf_end, cfg_vicetuner, 1, D("/system_tmp/gtavi-unlockfps.pid"), 0, &NS_VICETUNER, HELP_VICETUNER, 1},
  {"amalgam/framegen@01.003.001", "amalgam/framegen", D("/data/amalgam-mm/plugins/amalgam/amalgam-engine-01.003.001.elf"), "gk", amalgam3_engine_elf, amalgam3_engine_elf_end, cfg_amalgam, 1, AUTO_PID, 1, &NS_LPZ, HELP_GK, 0},
};
#define NENGINES ((int)(sizeof ENGINES / sizeof *ENGINES))

static int pid_of(const struct engine *e);
static void cdir(const struct engine *e, const char *sub, char *out, size_t n);
static int unpark(const struct engine *e);
void engine_recover(void) {
  int any = 0;
  for (int e = 0; e < NENGINES; e++) if (pid_of(&ENGINES[e])) any = 1;
  if (any) return;   /* one runs: leave its container as it is */
  for (int e = 0; e < NENGINES; e++) {
    char p[512]; cdir(&ENGINES[e], "parked", p, sizeof p);
    DIR *d = opendir(p); int n = 0; struct dirent *x;
    if (d) { while ((x = readdir(d))) if (x->d_name[0] != '.') n++; closedir(d); }
    if (n) unpark(&ENGINES[e]);
  }
  remove(ENGINE_TXT);
}

void engine_seed(void) {
  for (int e = 0; e < NENGINES; e++) {
    if (!ENGINES[e].elf) continue;   /* not bundled: installed into its plugin folder */
    size_t n = (size_t)(ENGINES[e].end - ENGINES[e].elf);
    struct stat st;
    if (!stat(ENGINES[e].file, &st) && (size_t)st.st_size == n) continue;
    char dir[512]; snprintf(dir, sizeof dir, "%s", ENGINES[e].file); char *sl = strrchr(dir, '/'); if (sl) *sl = 0;
    mkdir(dir, 0755);
    char tmp[600]; snprintf(tmp, sizeof tmp, "%s.tmp", ENGINES[e].file);
    FILE *f = fopen(tmp, "wb"); if (!f) continue;
    int bad = fwrite(ENGINES[e].elf, 1, n, f) != n;
    if (fclose(f)) bad = 1;
    if (!bad) rename(tmp, ENGINES[e].file); else remove(tmp);
  }
}

/* <data>/amalgam-mm/plugins/<plugin>/<sub>, creating each level (the engine's container dir within its own plugin) */
static void cdir(const struct engine *e, const char *sub, char *out, size_t n) {
  char pid[64]; const char *sl = strchr(e->ref, '/');   /* plugin id is the part of the ref before "/fix" */
  size_t pl = sl ? (size_t)(sl - e->ref) : strlen(e->ref);
  if (pl >= sizeof pid) pl = sizeof pid - 1;
  memcpy(pid, e->ref, pl); pid[pl] = 0;
  mkdir(D("/data/amalgam-mm"), 0755); mkdir(D("/data/amalgam-mm/plugins"), 0755);
  char base[400]; snprintf(base, sizeof base, D("/data/amalgam-mm/plugins/%s"), pid); mkdir(base, 0755);
  snprintf(out, n, "%s/%s", base, sub); mkdir(out, 0755);
}
static int entries(const char *dir) {
  DIR *d = opendir(dir); int n = 0; struct dirent *x;
  if (d) { while ((x = readdir(d))) if (strcmp(x->d_name, ".") && strcmp(x->d_name, "..")) n++; closedir(d); }
  return n;
}
static int park(const struct engine *e) {        /* before it starts: its namespace is emptied into parked/ */
  char p[512]; cdir(e, "parked", p, sizeof p);
  if (entries(p)) {   /* the user's files are parked already: what lies here now is an earlier engine's, never put it over them */
    char r[512]; cdir(e, "run", r, sizeof r);
    move_ns(e->ns, r);
    return 0;
  }
  return move_ns(e->ns, p);
}
static int unpark(const struct engine *e) {      /* after it stopped: its output to run/, the parked files back */
  char p[512], r[512]; cdir(e, "parked", p, sizeof p); cdir(e, "run", r, sizeof r);
  rm_rf(r); move_ns(e->ns, r);
  return restore_ns(e->ns, p);
}

/* Rest mode freezes the engine and the manager alike: on waking, the engine's stamp is as old as the rest was long, though
   the engine is alive. Judged by that stamp alone it was started a second time. After a gap in the manager's own time,
   its stamp gets WAKE_S to be renewed before it counts as gone. */
#define WAKE_S 30
#ifdef ENGINE_TEST
long engine_test_skew;
#define wall() ((long)time(NULL) + engine_test_skew)
#else
#define wall() ((long)time(NULL))
#endif
static long g_woke;
static void note_time(void) {   /* called every few seconds (engine_tick) */
  static long last; long now = wall();
  if (last && (now - last > 15 || now < last)) g_woke = now;
  last = now;
}
static int pid_of(const struct engine *e) {
  int pid = 0, n = 0; long x = 0, t = 0;
  for (int i = 0; i < 3; i++) {   /* the stamp is rewritten in place: caught between truncate and write it reads short */
    FILE *f = fopen(e->pidfile, "r");
    if (!f) return 0;
    n = fscanf(f, "%d %ld %ld", &pid, &x, &t);
    fclose(f);
    if (n >= (e->heartbeat ? 3 : 1)) break;
    usleep(20000);
  }
  if (n < 1 || pid <= 0 || kill(pid, 0)) return 0;
  if (e->heartbeat) {
    long now = wall();
    if (n < 3) return 0;
    if ((now - t < 0 || now - t >= 15) && !(g_woke && now - g_woke >= 0 && now - g_woke < WAKE_S)) return 0;
  }
  return pid;
}
int engine_pid(void) {
  for (int e = 0; e < NENGINES; e++) { int p = pid_of(&ENGINES[e]); if (p) return p; }
  return 0;
}
/* stops every process with one of these exact names (the engine's own helpers waiting for the next launch) */
static int kill_named(const char *const *names) {
#ifdef ENGINE_TEST
  (void)names; return 0;   /* desktop test build: no PS5 process list */
#else
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0}; size_t sz = 0; int n = 0;
  if (!names[0] || sysctl(mib, 4, NULL, &sz, NULL, 0)) return 0;
  void *buf = malloc(sz);
  if (!buf || sysctl(mib, 4, buf, &sz, NULL, 0)) { free(buf); return 0; }
  for (char *p = buf; p < (char *)buf + sz;) {
    struct kinfo_proc *ki = (struct kinfo_proc *)p; p += ki->ki_structsize;
    for (int i = 0; names[i]; i++) if (!strcmp(ki->ki_comm, names[i]) && !kill(ki->ki_pid, SIGKILL)) n++;
  }
  free(buf);
  return n;
#endif
}
static int running_is(const char *id);
static void stop(const struct engine *e, int pid) {
  int ours = running_is(e->id);   /* one the user started works on the user's own files: they stay where they are */
  kill(pid, SIGKILL); remove(e->pidfile);
  kill_named(e->helpers);
  if (!strcmp(e->name, "mvfg")) {   /* its armed payload and arm marker too */
    FILE *f = fopen(D("/data/ps5-fg-armed.pid"), "r"); int ap = 0;
    if (f) { if (fscanf(f, "%d", &ap) != 1) ap = 0; fclose(f); }
    if (ap > 0) kill(ap, SIGKILL);
    remove(D("/data/ps5-fg-armed.pid")); remove(D("/data/ps5-fg-autoarm"));
  }
  usleep(300000);   /* let it go before its files move */
  if (ours) unpark(e);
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
static void running_set(const char *id) {
  FILE *f = fopen(ENGINE_TXT, "w"); if (f) { fprintf(f, "%s contained\n", id); fclose(f); }
}
static int running_is(const char *id) {
  char l[160] = ""; FILE *f = fopen(ENGINE_TXT, "r");
  if (f) { if (!fgets(l, sizeof l, f)) l[0] = 0; fclose(f); }
  l[strcspn(l, "\r\n")] = 0;
  char want[180]; snprintf(want, sizeof want, "%s contained", id);
  return !strcmp(l, want);   /* an engine started before containers counts as foreign: restarted cleanly */
}

/* Park the engine's files, write its settings and launch it through the loader (port 9021). Shared by engine_sync
   (before the game) and engine_rebaseline (after the deferred caves). */
#define START_MS 20000   /* an engine writes its lock a moment after it was launched: until then it is "starting" */
static const struct engine *g_started;
static struct timespec g_started_at;
static int starting(void) {
  struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
  return g_started && (now.tv_sec - g_started_at.tv_sec) * 1000L + (now.tv_nsec - g_started_at.tv_nsec) / 1000000L < START_MS;
}
static int start_engine(const struct engine *want, const struct amm_fix *WF, char *msg, size_t msglen) {
  for (int e = 0; e < NENGINES; e++) kill_named(ENGINES[e].helpers);   /* orphans of an engine stopped earlier */
  int parked = park(want);
  if (want->cfg(1, WF)) { unpark(want); snprintf(msg, msglen, "could not write the %s engine's settings", want->name); return -1; }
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
  if (lrc) { unpark(want); snprintf(msg, msglen, "could not start the %s frame-generation engine (loader on port 9021)", want->name); return -1; }
  running_set(want->id);
  g_started = want; clock_gettime(CLOCK_MONOTONIC, &g_started_at);
  if (parked) snprintf(msg, msglen, "Frame generation (%s): engine started in its own space (%d earlier file%s set aside), ready for the next game launch", want->name, parked, parked == 1 ? "" : "s");
  else snprintf(msg, msglen, "Frame generation (%s): engine started, ready for the next game launch", want->name);
  return 2;
}

int engine_sync(const struct amm_ctx *c, int game_running, char *msg, size_t msglen) {
  msg[0] = 0;
  note_time();
  const struct engine *want = NULL; const struct amm_fix *WF = NULL;
  for (int e = 0; e < NENGINES; e++) {
    const struct amm_fix *F = find(c, ENGINES[e].ref);
    if (F && F->active && F->plugin->enabled && F->service_ready && !strcmp(strrchr(ENGINES[e].file, '/') + 1, F->service_elf)) { want = &ENGINES[e]; WF = F; }
  }
  int pid = 0; const struct engine *have = NULL, *any = NULL;
  for (int e = 0; e < NENGINES; e++) {
    int p = pid_of(&ENGINES[e]);
    if (!p) continue;
    if (!any) { any = &ENGINES[e]; pid = p; }
    if (running_is(ENGINES[e].id)) { have = &ENGINES[e]; pid = p; }
  }
  if (pid) g_started = NULL;   /* it is up */
  else if (starting()) {       /* launched a moment ago: a second start would run two of them. Decide once it is up */
    if (want == g_started && want->cfg(1, WF)) { snprintf(msg, msglen, "could not write the %s engine's settings", want->name); return -1; }
    return 0;
  }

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
  /* its settings are written by start_engine, after the user's own files were set aside */
  if (game_running) { snprintf(msg, msglen, "Frame generation (%s) starts with the next game launch", want->name); return 1; }
  return start_engine(want, WF, msg, msglen);
}

/* A resident third-party FG engine (ViceTuner) captures a baseline of the game's code when it attaches and crashes the
   game if that code changes afterwards. The manager applies the deferred caves (those that overflow into the in-game
   DirectMemory pool) a few seconds into gameplay -- after such an engine has already attached -- so the engine must be
   restarted then, to re-attach to the now-fully-modified game and baseline afresh. Called once, right after the
   deferred batch. gk/LPZ/mvfg have rebaseline=0 and are untouched (gk is the manager's own, already coordinated). */
int engine_rebaseline(const struct amm_ctx *c, char *msg, size_t msglen) {
  msg[0] = 0;
  for (int e = 0; e < NENGINES; e++) {
    if (!ENGINES[e].rebaseline) continue;
    int p = pid_of(&ENGINES[e]);
    if (!p || !running_is(ENGINES[e].id)) continue;   /* only the engine the manager started and that is actually up */
    const struct amm_fix *WF = find(c, ENGINES[e].ref);
    if (!WF || !WF->active) continue;
    stop(&ENGINES[e], p);
    int rc = start_engine(&ENGINES[e], WF, msg, msglen);
    if (rc == 2) snprintf(msg, msglen, "Frame generation (%s): re-attached after the game's mods were applied", ENGINES[e].name);
    return rc;
  }
  return 0;
}

#ifdef ENGINE_TEST
int engine_test_park(int e) { return park(&ENGINES[e]); }
int engine_test_unpark(int e) { return unpark(&ENGINES[e]); }
int engine_test_cfg(int e, int on) { return ENGINES[e].cfg(on, NULL); }
#endif

/* the process names of the engine the manager started, so it isn't reported as another patcher */
const char *engine_own_names(void) {
  for (int e = 0; e < NENGINES; e++)
    if (pid_of(&ENGINES[e]) && running_is(ENGINES[e].id))
      return !strcmp(ENGINES[e].name, "gk") ? "Amalgam" : !strcmp(ENGINES[e].name, "mvfg") ? "mvfg" : "";
  return NULL;
}
