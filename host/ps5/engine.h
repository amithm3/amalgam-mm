/* Frame-generation engines run as manager services (host/ps5/engine.c). */
#pragma once
#include "../../core/amm.h"
#include <stddef.h>

void engine_seed(void);        /* writes the bundled engine into its plugin folder (so the plugin shows it as ready) */
int engine_pid(void);          /* the running engine's pid, or 0 */
/* Brings the engine in line with the selection: start, configure, or stop it. Returns 0 nothing to report,
 * 1/2/3 a message for the user in msg (later / started / stopped), -1 an error in msg. */
int engine_sync(const struct amm_ctx *c, int game_running, char *msg, size_t msglen);
