/* The manager's HTTP server: the UI page and a JSON API over the plugin library and settings.
 * Portable POSIX sockets: the same code serves the PS5 host and the desktop preview (tools/ammserve). */
#pragma once
#include "../core/amm.h"

struct amm_server {
  const char *registry, *plugins, *settings, *build;   /* paths, and the game build to use */
  struct amm_ctx ctx;
  char error[AMM_ERR];      /* why the current setup can't be applied, or "" */
  int loaded;               /* ctx holds a full load (registry + plugins) */
  char game[160];           /* the host's word on the game ("GTA VI running: 9 fixes applied"), shown by the UI */
  int (*on_change)(struct amm_server *s, char *err);   /* host hook: apply a changed selection to a running game */
  struct { uint64_t start, end; } avoid[32];   /* copied into every load: memory the allocator must not use */
  int navoid;
  /* set once the host has proven it can map executable memory into this game on this firmware: the selection checks
   * then count on that extra space, so a big loadout can be chosen before launch (the host maps it for real then). */
  int xmem_proven; uint64_t xmem_size;
};

/* (Re)loads everything; s->error says what is wrong, if anything. 0 when the setup can be applied. */
int amm_server_reload(struct amm_server *s);
/* Activity shown by the UI: what was applied, what waits for the next start, what failed and why. Any thread. */
enum { AMM_EV_INFO, AMM_EV_LATER, AMM_EV_ERROR };
void amm_server_event(struct amm_server *s, int level, const char *text);

/* The same checked changes the API makes, for the host (the in-game tab). Each takes the server lock. */
int amm_server_select(struct amm_server *s, const char *feature, const char *ref, char *err);
int amm_server_value(struct amm_server *s, const char *ref, long value, char *err);
/* the lock that guards s->ctx and settings.json (held while a request is handled) */
void amm_server_lock(struct amm_server *s);
void amm_server_unlock(struct amm_server *s);
/* Serves forever on port (bind_any: every interface, else 127.0.0.1). */
int amm_server_run(struct amm_server *s, int port, int bind_any);
