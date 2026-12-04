/* Plugin library on disk: install, update and uninstall, each with a one-step backup so a change that breaks the
 * whole set (the caller reloads and checks) can be undone. Plugins are folders: <dir>/<id>/manifest.json. */
#include "amm.h"
#include "json.h"
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define E(...) (snprintf(err, AMM_ERR, __VA_ARGS__), -1)

static int ident_ok(const char *s) {
  if (!s || !*s || *s == '.' || strlen(s) > 64) return 0;
  for (; *s; s++) if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9') || *s == '.' || *s == '-' || *s == '_')) return 0;
  return 1;
}

/* removes a plugin folder: its files, then the folder (plugins hold files only, no subfolders) */
static int rm_dir(const char *path) {
  DIR *d = opendir(path);
  if (!d) return errno == ENOENT ? 0 : -1;
  struct dirent *e; char p[1024]; int rc = 0;
  while ((e = readdir(d))) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    snprintf(p, sizeof p, "%s/%s", path, e->d_name);
    if (unlink(p)) rc = -1;
  }
  closedir(d);
  return rmdir(path) || rc ? -1 : 0;
}
static void paths(const char *dir, const char *id, char *live, char *bak, size_t n) {
  snprintf(live, n, "%s/%s", dir, id);
  snprintf(bak, n, "%s/.%s.bak", dir, id);   /* hidden: the loader skips dot folders */
}

int amm_lib_install(const char *dir, const char *text, char *id_out, size_t id_len, char *err) {
  char jerr[160]; struct json *j = json_parse(text, jerr, sizeof jerr);
  if (!j) return E("not a plugin manifest: %s", jerr);
  const char *id = json_str(j, "id");
  struct json *st = json_get(j, "standard");
  if (!st || st->num != AMM_STANDARD) { json_free(j); return E("not a plugin manifest for standard %d", AMM_STANDARD); }
  if (!ident_ok(id)) { json_free(j); return E("the manifest's id is missing or invalid"); }
  snprintf(id_out, id_len, "%s", id);
  json_free(j);

  char live[1024], bak[1024], tmp[1100], file[1200];
  paths(dir, id_out, live, bak, sizeof live);
  rm_dir(bak);
  if (!access(live, F_OK) && rename(live, bak)) return E("%s: cannot move the installed version aside", live);
  if (mkdir(live, 0755)) { rename(bak, live); return E("%s: cannot create", live); }
  snprintf(tmp, sizeof tmp, "%s/manifest.json.tmp", live);
  snprintf(file, sizeof file, "%s/manifest.json", live);
  FILE *f = fopen(tmp, "wb");
  size_t n = strlen(text);
  int bad = !f || fwrite(text, 1, n, f) != n;
  if (f && fclose(f)) bad = 1;
  if (bad || rename(tmp, file)) { rm_dir(live); rename(bak, live); return E("%s: write failed", file); }
  return 0;
}

int amm_lib_uninstall(const char *dir, const char *id, char *err) {
  if (!ident_ok(id)) return E("invalid plugin id");
  char live[1024], bak[1024];
  paths(dir, id, live, bak, sizeof live);
  if (access(live, F_OK)) return E("plugin %s is not installed", id);
  rm_dir(bak);
  if (rename(live, bak)) return E("%s: cannot remove", live);
  return 0;
}

void amm_lib_restore(const char *dir, const char *id) {
  char live[1024], bak[1024];
  paths(dir, id, live, bak, sizeof live);
  rm_dir(live);
  if (!access(bak, F_OK)) rename(bak, live);
}

void amm_lib_commit(const char *dir, const char *id) {
  char live[1024], bak[1024];
  paths(dir, id, live, bak, sizeof live);
  rm_dir(bak);
}
