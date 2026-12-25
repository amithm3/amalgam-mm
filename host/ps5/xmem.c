/* Extra executable memory for the game: a DirectMemory pool mapped at a NEAR (rel32-range) VA, from the game's own
 * allocator via a tiny in-game cave. The cave is installed AT LAUNCH (game paused) and chained into the per-frame
 * pad-update call (H_PAD): each frame it tries the allocation once, then always jumps to CHAIN (freecam's cave when
 * freecam is active, else a stock passthrough). Installing at launch -- never modifying the pad code path during
 * gameplay -- is what lets gk's frame-generation coexist: gk tolerates a launch-time hook (as it always did with
 * freecam) but aborts FG if game code changes under it mid-gameplay. The host harvests the mapped VA once the cave
 * has run (xmem_harvest), with no further game-code changes. The pool
 *   - executes and SURVIVES the anti-tamper scan (kernel-tracked direct memory, unlike anon mmap), and
 *   - lands in rel32 range (0x40000000, clear of gk's 0x20000000 frame pool), so ordinary caves run there, and
 *   - is a firm reservation the heap routes around.
 * All addresses are for GTA VI 01.002.001 (eboot at a fixed base, no ASLR). */
#include "xmem.h"
#include "caveblob_xmem.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <ps5/kernel.h>

#define B 0x400000ULL
#define H_PAD    (B + 0x840F873ULL)
#define RET_PAD  (B + 0x840F87AULL)
#define PAD_NEXT (B + 0xE064D48ULL)
#define DMSIZE   (B + 0x8f66a00ULL)
#define ALLOC    (B + 0x8f669f0ULL)
#define MAP      (B + 0x8f66a10ULL)
#define STATE    (B + 0xE7C6800ULL)    /* free bss gap, clear of gk's state page and the manager's tab data */
#define SCRATCH  (B + 0x8f69300ULL)    /* slack slot below every gk claim; holds the cave + (if needed) a stub */
#define POOL_LEN 0x40000ULL            /* 256 KB; must match the len baked into cave_launch.s */
#define NEAR_MAX (B + 0x80000000ULL)   /* an absolute VA below this is within rel32 of the game code */

static void patch(unsigned char *b, int n, uint64_t f, uint64_t r) {
  for (int i = 0; i + 8 <= n; i++) { uint64_t v; memcpy(&v, b + i, 8); if (v == f) memcpy(b + i, &r, 8); }
}
static void wr64p(unsigned char *b, uint64_t v) { for (int i = 0; i < 8; i++) b[i] = (uint8_t)(v >> (8 * i)); }

/* Install the one-shot allocator cave at SCRATCH and chain H_PAD into it. Call once at launch, AFTER the mods are
 * applied (so freecam's H_PAD hook, if any, is read and chained). Returns 1 on success, 0 with a reason in msg. */
int xmem_install(pid_t pid, char *msg, size_t msglen) {
  unsigned char hpad[7];
  if (kernel_proc_copyout(pid, (intptr_t)H_PAD, hpad, 7)) { snprintf(msg, msglen, "extra memory: cannot read H_PAD; using the slack only"); return 0; }

  uint64_t chain;
  unsigned char stub[26]; int have_stub = 0;
  if (hpad[0] == 0xe9) {                 /* a mod (freecam) already hooks H_PAD: chain to its cave */
    int32_t rel; memcpy(&rel, hpad + 1, 4);
    chain = H_PAD + 5 + (uint64_t)(int64_t)rel;
  } else {                               /* stock H_PAD: chain to a stub that does the displaced load + returns */
    /* movabs rax,PAD_NEXT ; mov rdi,[rax] ; movabs r11,RET_PAD ; jmp r11 */
    stub[0] = 0x48; stub[1] = 0xb8; wr64p(stub + 2, PAD_NEXT);
    stub[10] = 0x48; stub[11] = 0x8b; stub[12] = 0x38;
    stub[13] = 0x49; stub[14] = 0xbb; wr64p(stub + 15, RET_PAD);
    stub[23] = 0x41; stub[24] = 0xff; stub[25] = 0xe3;
    chain = SCRATCH + XMEM_CAVE_LEN;     /* stub sits right after the cave in the scratch slot */
    have_stub = 1;
  }

  unsigned char cave[XMEM_CAVE_LEN]; memcpy(cave, XMEM_CAVE, XMEM_CAVE_LEN);
  patch(cave, XMEM_CAVE_LEN, 0xAAAAAAAAAAAAAAAAULL, STATE);
  patch(cave, XMEM_CAVE_LEN, 0xB1B1B1B1B1B1B1B1ULL, DMSIZE);
  patch(cave, XMEM_CAVE_LEN, 0xB2B2B2B2B2B2B2B2ULL, ALLOC);
  patch(cave, XMEM_CAVE_LEN, 0xB3B3B3B3B3B3B3B3ULL, MAP);
  patch(cave, XMEM_CAVE_LEN, 0xCACACACACACACACAULL, chain);

  unsigned char z[0x20] = {0};
  if (kernel_proc_copyin(pid, z, (intptr_t)STATE, sizeof z)
      || kernel_proc_copyin(pid, cave, (intptr_t)SCRATCH, XMEM_CAVE_LEN)
      || (have_stub && kernel_proc_copyin(pid, stub, (intptr_t)(SCRATCH + XMEM_CAVE_LEN), sizeof stub))) {
    snprintf(msg, msglen, "extra memory: cannot stage the allocator; using the slack only"); return 0;
  }
  int32_t rel = (int32_t)((int64_t)SCRATCH - (int64_t)(H_PAD + 5));
  unsigned char hook[7] = {0xe9, (unsigned char)rel, (unsigned char)(rel >> 8), (unsigned char)(rel >> 16), (unsigned char)(rel >> 24), 0x90, 0x90};
  if (kernel_proc_copyin(pid, hook, (intptr_t)H_PAD, 7)) { snprintf(msg, msglen, "extra memory: cannot install the allocator hook; using the slack only"); return 0; }
  snprintf(msg, msglen, "extra memory: allocator armed at launch (chain %#lx); pool maps itself in gameplay", (unsigned long)chain);
  return 1;
}

/* In gameplay: has the launch-installed cave mapped the pool yet? If so, flip it R-X-W and return it (as a near RVA
 * region). Returns 1 when the pool is ready, 0 while still waiting (the host retries each tick). No game-code change. */
int xmem_harvest(pid_t pid, struct amm_region *out, char *msg, size_t msglen) {
  uint32_t done = 0; kernel_proc_copyout(pid, (intptr_t)(STATE), &done, 4);
  if (!done) return 0;
  uint64_t va = 0; kernel_proc_copyout(pid, (intptr_t)(STATE + 8), &va, 8);
  if (!va || va >= NEAR_MAX) {
    int32_t arc = 0, mrc = 0; kernel_proc_copyout(pid, (intptr_t)(STATE + 0x10), &arc, 4); kernel_proc_copyout(pid, (intptr_t)(STATE + 0x14), &mrc, 4);
    snprintf(msg, msglen, "extra memory: pool VA %#lx not near (alloc rc=%#x map rc=%#x); using the slack only", (unsigned long)va, arc, mrc);
    return 0;
  }
  /* Keep the pool WRITABLE here so the host can write caves into it. We cannot make it executable yet: PS5 enforces
     W^X, so a page that is writable cannot also execute (an mprotect to R-W-X sets the prot field -- the verify below
     would pass -- but the MMU drops execute while write is set, and running code from it faults). The pool is flipped
     to R-X by xmem_finalize() AFTER all caves are written. We still mprotect R-W here to confirm the mapping accepts
     an explicit prot (its max-protection must allow execute for the later R-X to take). */
  if (kernel_mprotect(pid, (intptr_t)va, POOL_LEN, PROT_READ | PROT_WRITE)
      || (kernel_get_vmem_protection(pid, (intptr_t)va, 0x1000) & PROT_WRITE) == 0) {
    snprintf(msg, msglen, "extra memory: the firmware would not map the pool writable; using the slack only"); return 0;
  }
  out->kind = AMM_CODE; out->start = va - B; out->end = va + POOL_LEN - B; out->note = NULL;
  snprintf(msg, msglen, "extra memory: %llu KB of DirectMemory at 0x%llx (near, survives, persists); made executable after caves are written", (unsigned long long)(POOL_LEN / 1024), (unsigned long long)va);
  return 1;
}

/* After all caves are written into the pool, flip it from R-W to R-X: with write cleared, the W^X rule lets execute
 * take, so pool-resident cave code actually runs. Returns 1 if the pool is now executable, 0 (with a reason) if not.
 * Later writes to the pool (live mod switches, the watchdog) go through io_write's slow path, which momentarily flips
 * R-W-X -> writes -> restores this R-X, so the pool is executable again as soon as the write returns. */
int xmem_finalize(pid_t pid, uint64_t va, char *msg, size_t msglen) {
  if (kernel_mprotect(pid, (intptr_t)va, POOL_LEN, PROT_READ | PROT_EXEC)
      || (kernel_get_vmem_protection(pid, (intptr_t)va, 0x1000) & PROT_EXEC) == 0) {
    snprintf(msg, msglen, "extra memory: the firmware would not make the pool executable (R-X); pool caves will not run"); return 0;
  }
  snprintf(msg, msglen, "extra memory: pool at 0x%llx is now executable (R-X)", (unsigned long long)va);
  return 1;
}
