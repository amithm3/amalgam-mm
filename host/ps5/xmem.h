/* Extra executable memory for the game: a DirectMemory pool mapped at a NEAR (rel32-range) VA, from the game's own
 * allocator via a tiny in-game cave (no ptrace). It executes, survives the anti-tamper scan, and does not collide
 * with the heap; being near, ordinary caves run there unchanged. See host/ps5/xmem.c. */
#pragma once
#include "../../core/amm.h"
#include <sys/types.h>
#include <stddef.h>

/* Install the one-shot allocator cave at launch (game paused), chained into H_PAD after any existing hook (freecam).
 * Call once per launch, AFTER the mods are applied. Returns 1 on success, 0 with a reason in msg. The cave allocates
 * the pool by itself on the first gameplay frame that has free direct memory -- no game-code change during gameplay. */
int xmem_install(pid_t pid, char *msg, size_t msglen);

/* In gameplay: if the installed cave has mapped the pool, confirm it maps WRITABLE and return it as a near AMM_CODE
 * region (RVA). Returns 1 when ready, 0 while still waiting; the caller retries each tick. The pool is left writable so
 * caves can be written into it; it is not executable until xmem_finalize(). The pool persists for the session. */
int xmem_harvest(pid_t pid, struct amm_region *out, char *msg, size_t msglen);

/* After every cave has been written into the pool, flip it R-W -> R-X so pool-resident cave code can execute (PS5
 * enforces W^X: a writable page cannot execute). va is the pool's absolute VA. Returns 1 if now executable, else 0. */
int xmem_finalize(pid_t pid, uint64_t va, char *msg, size_t msglen);
