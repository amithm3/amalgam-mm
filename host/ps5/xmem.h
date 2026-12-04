/* Extra executable memory for the game: the host maps a page into GTA VI and proves it runs code, so the manager's
 * allocator has room beyond the game's own 11.5 KB of code slack. See host/ps5/xmem.c. */
#pragma once
#include "../../core/amm.h"
#include <sys/types.h>
#include <stddef.h>

/* At the launch pause (the game is stopped at startup, the only window proven safe), map `len` bytes into the game
 * and make them executable, then run a tiny self-test from the page. On success fills `out` (an AMM_CODE region) and
 * writes a one-line note into msg; returns 1. On any failure nothing is left mapped, returns 0 and explains in msg.
 * The page is freed by the game when it exits; the manager re-allocates it at the next launch. */
int xmem_alloc(pid_t pid, size_t len, struct amm_region *out, char *msg, size_t msglen);

/* Map, make executable, run the 0x1234 self-test, then free it again: proves the console and this moment can do it,
 * without keeping anything. Returns 1 if the page executed. Use it at a safe time (game loaded), not early startup. */
int xmem_selftest(pid_t pid, size_t len, char *msg, size_t msglen);
