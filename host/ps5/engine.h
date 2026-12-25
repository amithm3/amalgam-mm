/* Frame-generation engines run as manager services (host/ps5/engine.c). */
#pragma once
#include "../../core/amm.h"
#include <stddef.h>

void engine_seed(void);        /* writes the bundled engines into their plugin folders (so the plugins show them as ready) */
void engine_recover(void);     /* after a crash: no engine runs but files are still parked -> put them back */
int engine_pid(void);
const char *engine_own_names(void);   /* part of the process names of the engine the manager runs, or NULL */          /* the running engine's pid, or 0 */
/* Brings the engine in line with the selection: start, configure, or stop it. Returns 0 nothing to report,
 * 1/2/3 a message for the user in msg (later / started / stopped), -1 an error in msg. */
int engine_sync(const struct amm_ctx *c, int game_running, char *msg, size_t msglen);
/* Restart a resident third-party FG engine (ViceTuner) after the manager applied deferred caves in gameplay, so it
 * re-attaches to the already-modified game and re-captures its baseline. Returns like engine_sync; 0 if none needs it. */
int engine_rebaseline(const struct amm_ctx *c, char *msg, size_t msglen);
