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
  /* Identical writes: another fix (often another mod's port of the same idea) changing the same bytes to the same
   * bytes shares this patch instead of conflicting. Linked by amm_layout into a ring; NULL when not shared. */
  struct amm_patch *twin;
  const struct amm_fix *owner;
};

struct amm_mem {             /* memory a fix needs: placed by the host unless pinned */
  char *name;
  enum amm_kind kind;
  size_t size, align;
  int pinned;               /* legacy ports: the address the original mod used */
  int far;                  /* position-independent code: place in host-mapped module memory (c->extra), not the slack */
  uint64_t at;              /* pinned address, or the address the layout chose */
  char *init;               /* optional contents template (hex + placeholders), size bytes once resolved */
  uint8_t *bytes;           /* resolved contents (size), zero-filled when init is shorter or absent */
};

struct amm_claim {           /* bytes a fix's service writes itself (computed at runtime): reserved, never written by the host */
  uint64_t rva;
  size_t len;
  char *what;
  uint8_t *orig;            /* stock bytes when known: checked before launch; NULL for game variables */
  int rwx;                  /* the service makes these pages executable (e.g. the .eh_frame tail) */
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
  char *service_key;        /* deliver to the fix's service under this name, or NULL */
};

struct amm_fix {
  struct amm_plugin *plugin;
  char *id, *feature, *label, *desc;
  char *author;             /* who made this fix, when not the plugin's author (ports credit each entry) */
  enum amm_apply apply;
  int def;                  /* this provider is the default choice for its feature */
  int npatches, nmems, nsettings, nrequires, nexcludes, nclaims;
  struct amm_patch *patches;
  struct amm_claim *claims;
  char *service_elf, *service_source;   /* a helper process the host starts at launch (frame generation) */
  int service_ready;                    /* its ELF is in the plugin folder */
  struct amm_mem *mems;
  struct amm_setting *settings;
  char **requires, **excludes;  /* feature IDs */
  int unsupported;          /* the plugin supports the game build in use, but this fix has no bytes for it */
  int active;               /* chosen provider for its feature and enabled */
};

struct amm_plugin {
  char *dir, *id, *name, *short_name, *author, *license, *version, *credits;   /* short_name: picker label */
  int enabled;              /* settings.json "plugins": {id: {"enabled": false}} turns a whole plugin off */
  int nbuilds, nfixes;
  char **builds;
  struct amm_fix *fixes;
};

struct amm_region { enum amm_kind kind; uint64_t start, end; char *note; };

/* A 12-byte trampoline the layout plants in the slack so a hook's rel32 can reach a cave placed in a "far" region
 * (a host-mapped pool beyond rel32 of the code, e.g. DirectMemory ~8 GB up): `movabs rax, <target+base>; jmp rax`.
 * One per distinct far target; {rel32:T} to a far T resolves to its thunk instead. Written by amm_apply. */
#define AMM_THUNK_LEN 12
struct amm_thunk { uint64_t target; uint64_t at; };   /* target and thunk addresses, both RVAs */
struct amm_build {
  char *id, *title;
  int nfp, nregions;
  struct { uint64_t rva; size_t len; uint8_t *bytes; } *fp;   /* fingerprint: stock bytes nothing patches */
  struct amm_region *regions;                                  /* free memory the allocator may use */
  int pool;                                                    /* the host can map its extra code pool in this build */
};

struct amm_ctx {
  int nplugins; struct amm_plugin *plugins;
  int nbuilds; struct amm_build *builds;
  const struct amm_build *build;   /* the game build in use */
  char **features; int nfeatures;  /* registry: known feature IDs */
  char **feature_labels, **feature_cats;
  struct { uint64_t start, end; } avoid[32];   /* ranges never given to plugins (learned: overwritten at runtime) */
  int navoid;
  /* extra free regions the host maps into the game at launch (executable memory it allocated and proved runnable),
   * beyond the fixed slack in the build. Lets the allocator place more code than the game's own slack holds. */
  struct amm_region extra[4]; int nextra;
  int out_of_space;   /* amm_layout sets this when a code block would not fit: the host can map more and retry */
  /* trampolines the layout planted in the slack to reach caves in far regions (see struct amm_thunk) */
  struct amm_thunk thunks[64]; int nthunks;
};

/* The byte image of a thunk that jumps to target (an RVA): movabs rax, target+base; jmp rax. Writes AMM_THUNK_LEN. */
void amm_thunk_bytes(uint64_t target, uint8_t out[AMM_THUNK_LEN]);

/* The game's memory, as the host or a test sees it. Addresses are RVAs (the host adds the base). */
struct amm_mem_io {
  void *user;
  int (*read)(void *user, uint64_t rva, void *buf, size_t n);         /* 0 = ok */
  int (*write)(void *user, uint64_t rva, const void *buf, size_t n);  /* 0 = ok */
};

/* registry/ files: builds.json and features.json */
int amm_load_registry(struct amm_ctx *c, const char *dir, char *err);
/* every <dir>/<plugin>/manifest.json; a bad manifest is an error naming its file. The game build must be selected
 * first: a fix may carry different bytes per build ("builds" in the fix, SPEC.md section 3.1) */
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
/* one fix on its own (live toggles), with the same checks and rollback */
int amm_fix_apply(const struct amm_fix *f, const struct amm_mem_io *io, char *err);
int amm_fix_revert(const struct amm_fix *f, const struct amm_mem_io *io, char *err);
/* state of one fix in memory: 1 applied, 0 stock, -1 neither (something else changed it) */
int amm_fix_state(const struct amm_fix *f, const struct amm_mem_io *io);

/* fixes providing a feature for the current build, in plugin order */
int amm_providers(const struct amm_ctx *c, const char *feature, struct amm_fix **out, int max);
int amm_supports(const struct amm_plugin *p, const struct amm_build *b);
int amm_fix_supported(const struct amm_fix *f, const struct amm_build *b);
/* plain hex (spaces allowed) into out; returns the byte count or -1 */
int amm_hex(const char *h, uint8_t *out, size_t max);

/* The whole state for a UI: build, features with their providers and settings, plugins. malloc'd JSON. */
char *amm_state_json(const struct amm_ctx *c);

/* Plugin library on disk (dir = the plugins folder). Install validates the manifest text and writes
 * <dir>/<id>/manifest.json, replacing an older version; uninstall removes the folder. The caller reloads and,
 * if the reload fails, restores with amm_lib_restore. */
int amm_lib_install(const char *dir, const char *manifest_text, char *id_out, size_t id_len, char *err);
int amm_lib_uninstall(const char *dir, const char *id, char *err);
void amm_lib_restore(const char *dir, const char *id);   /* undo the last install/uninstall of id */
void amm_lib_commit(const char *dir, const char *id);    /* drop the backup kept for restore */

void amm_free(struct amm_ctx *c);

const char *amm_kind_name(enum amm_kind k);
const char *amm_apply_name(enum amm_apply a);
