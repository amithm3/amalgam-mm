/* The manager's tab in GTA VI's Settings ("Mods"): built at game start from the installed plugins, then kept in step
 * with the manager's settings both ways. Code from tools/mktab_code.py (after Amalgam's Graphics tab). */
#pragma once
#include "../../core/amm.h"
#include "../server.h"

/* Builds the tables from c (the launch selection) and installs the tab while the game is stopped. All or nothing:
 * hooks must be stock and memory free (or already ours). Returns the number of rows, or -1 (reason in err). */
int tab_install(const struct amm_ctx *c, const struct amm_mem_io *io, char *err);
/* research: rows with several versions become list widgets (kind 2), and the game's attribute queries are logged */
extern int tab_probe;
extern int g_dropped;   /* features left out of the last tab because it was full */
/* attribute queries the game made since the last call: {attribute id, row index or -1} pairs; returns the count */
int tab_queries(const struct amm_mem_io *io, uint32_t *ids, int *rows, uint32_t *callers, int max);
/* Once a second while the game runs: a row changed in the game becomes a selection or a setting through the
 * server (so the web UI and live fixes follow); a change made elsewhere is written into the rows. */
void tab_sync(struct amm_server *s, const struct amm_mem_io *io);
void tab_forget(void);   /* the game closed */
/* the row map, saved when the tab is installed, so a restarted host can reconnect to a running game's tab */
void tab_save(const char *path, int pid);
int tab_reattach(const char *path, int pid, const struct amm_mem_io *io);   /* rows, or 0 when it can't */
