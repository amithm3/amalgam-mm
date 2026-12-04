/* Amalgam Mod Manager core: plugin manifests, feature selection, memory layout and transactional apply.
 * Platform-free C11: the PS5 host and the offline checker (tools/ammcheck) share it. See SPEC.md. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#define AMM_STANDARD 1
#define AMM_ERR 512

enum amm_apply { AMM_LIVE, AMM_PAUSED, AMM_LAUNCH };
enum amm_kind { AMM_CODE, AMM_RODATA, AMM_DATA };
enum amm_stype { AMM_BOOL, AMM_CHOICE, AMM_RANGE };

struct amm_fix;

struct amm_patch {
  uint64_t rva;
  size_t len;
  uint8_t *orig;            /* stock bytes (len) */
  char *tmpl;               /* new bytes: hex with {placeholders}, resolved by the layout */
  uint8_t *bytes;           /* resolved new bytes (len), after amm_layout */
};

struct amm_mem {             /* memory a fix needs: placed by the host unless pinned */
  char *name;
  enum amm_kind kind;
  size_t size, align;
  int pinned;               /* legacy ports: the address the original mod used */
  uint64_t at;              /* pinned address, or the address the layout chose */
  char *init;               /* optional contents template (hex + placeholders), size bytes once resolved */
  uint8_t *bytes;           /* resolved contents (size), zero-filled when init is shorter or absent */
};

struct amm_setting {
  char *id, *label, *desc;
  enum amm_stype type;
  int nvalues;
  long *values;             /* AMM_CHOICE */
  char **names;             /* AMM_CHOICE display names (optional) */
  long min, max, def, value;/* AMM_RANGE / default / current */
  enum amm_apply apply;
  char *slot;               /* deliver into "<mem>+<off>" as a u32, or NULL */
};

struct amm_fix {
  struct amm_plugin *plugin;
  char *id, *feature, *label, *desc;
  enum amm_apply apply;
  int def;                  /* this provider is the default choice for its feature */
  int npatches, nmems, nsettings, nrequires, nexcludes;
  struct amm_patch *patches;
  struct amm_mem *mems;
  struct amm_setting *settings;
  char **requires, **excludes;  /* feature IDs */
  int active;               /* chosen provider for its feature and enabled */
};

struct amm_plugin {
  char *dir, *id, *name, *author, *license, *version, *credits;
  int nbuilds, nfixes;
  char **builds;
  struct amm_fix *fixes;
};

struct amm_region { enum amm_kind kind; uint64_t start, end; char *note; };
struct amm_build {
  char *id, *title;
  int nfp, nregions;
  struct { uint64_t rva; size_t len; uint8_t *bytes; } *fp;   /* fingerprint: stock bytes nothing patches */
  struct amm_region *regions;                                  /* free memory the allocator may use */
};

struct amm_ctx {
  int nplugins; struct amm_plugin *plugins;
  int nbuilds; struct amm_build *builds;
  const struct amm_build *build;   /* the game build in use */
  char **features; int nfeatures;  /* registry: known feature IDs */
};

/* The game's memory, as the host or a test sees it. Addresses are RVAs (the host adds the base). */
struct amm_mem_io {
  void *user;
  int (*read)(void *user, uint64_t rva, void *buf, size_t n);         /* 0 = ok */
  int (*write)(void *user, uint64_t rva, const void *buf, size_t n);  /* 0 = ok */
};

/* registry/ files: builds.json and features.json */
int amm_load_registry(struct amm_ctx *c, const char *dir, char *err);
/* every <dir>/<plugin>/manifest.json; a bad manifest is an error naming its file */
int amm_load_plugins(struct amm_ctx *c, const char *dir, char *err);
int amm_select_build(struct amm_ctx *c, const char *build_id, char *err);
/* reads the fingerprint through io and picks the matching build */
int amm_detect_build(struct amm_ctx *c, const struct amm_mem_io *io, char *err);

/* Selection: user choices from settings.json ({"select": {feature: "plugin/fix" | "off"},
 * "values": {"plugin/fix/setting": n}}), or the defaults when path is NULL or missing. */
int amm_resolve(struct amm_ctx *c, const char *settings_path, char *err);
/* Places memory and resolves templates for the active fixes; refuses overlaps, naming both fixes. */
int amm_layout(struct amm_ctx *c, char *err);
/* Writes every active fix as one transaction: checks stock bytes and free memory first, verifies each
 * write, rolls everything back on any failure. */
int amm_apply(struct amm_ctx *c, const struct amm_mem_io *io, char *err);
/* Puts every active fix back to stock (patches to orig, memory cleared). */
int amm_revert(struct amm_ctx *c, const struct amm_mem_io *io, char *err);
/* state of one fix in memory: 1 applied, 0 stock, -1 neither (something else changed it) */
int amm_fix_state(const struct amm_fix *f, const struct amm_mem_io *io);

/* fixes providing a feature for the current build, in plugin order */
int amm_providers(const struct amm_ctx *c, const char *feature, struct amm_fix **out, int max);
int amm_supports(const struct amm_plugin *p, const struct amm_build *b);
/* plain hex (spaces allowed) into out; returns the byte count or -1 */
int amm_hex(const char *h, uint8_t *out, size_t max);

void amm_free(struct amm_ctx *c);

const char *amm_kind_name(enum amm_kind k);
const char *amm_apply_name(enum amm_apply a);
