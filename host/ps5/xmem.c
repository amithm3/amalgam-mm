/* Extra executable memory for GTA VI.
 *
 * The game has only ~11.5 KB of zero-filled code slack, so a big loadout (a frame generator plus several code mods)
 * can run out of room. To lift that, the host asks the game for a fresh page and makes it executable:
 *
 *   1. one mmap in the game (PROT_READ|WRITE, anonymous)        -- the only call that runs game code
 *   2. kernel_mprotect that page to RWX                         -- kernel side; userland mprotect leaves X stripped
 *   3. write a 6-byte self-test, run it once, check the result  -- proves the page actually executes on this fw
 *
 * Confirmed on FW 13.60 (returns 0x1234). This is done ONLY at the launch pause, with every game thread stopped --
 * the window that was proven safe. Doing it on a live, rendering game destabilised it, so we never do that.
 *
 * It is all-or-nothing and self-cleaning: on any failure nothing stays mapped and the caller falls back to the
 * game's own slack, i.e. today's behaviour. The page is anonymous, so the game reclaims it on exit; the manager
 * allocates a fresh one each launch.
 *
 * Running a call in a stopped process means one controlled PT_CONTINUE: set the registers so the thread calls our
 * target and returns to address 0, continue, then catch the fault at 0. One such cycle per step, three in all
 * (mmap, self-test, munmap-on-failure) -- the crashed probe did about fifty on a live game. */
#include "xmem.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <signal.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/syscall.h>
#include <machine/reg.h>
#include <ps5/kernel.h>

#define BASE 0x400000ULL
#define TEXT_END (BASE + 0x8f6c000ULL)   /* end of the game's code; the page must be within a 32-bit jump of this */

static int pt(int req, pid_t pid, void *addr, int data) { return (int)__syscall(SYS_ptrace, req, pid, (uintptr_t)addr, data); }

/* fn(a..f) on the stopped main thread, returning to RIP 0 (a catchable fault). saved holds the real registers.
 * Six integer arguments (System V: rdi, rsi, rdx, rcx, r8, r9) so mmap's fd and offset are passed correctly. */
static int call(pid_t pid, const struct reg *saved, uint64_t fn,
                uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f, uint64_t *ret) {
  struct reg r = *saved; int st = -1; uint64_t zero = 0;
  r.r_rip = (int64_t)fn; r.r_rdi = (int64_t)a; r.r_rsi = (int64_t)b; r.r_rdx = (int64_t)c; r.r_rcx = (int64_t)d;
  r.r_r8 = (int64_t)e; r.r_r9 = (int64_t)f; r.r_rax = 0;
  r.r_rsp = (int64_t)(((uint64_t)saved->r_rsp - 0x800) & ~0xfULL) - 8;   /* a scratch frame well below the live stack */
  if (kernel_proc_copyin(pid, &zero, (intptr_t)r.r_rsp, 8)) return -1;   /* return address 0 */
  if (pt(PT_SETREGS, pid, &r, 0)) return -1;
  if (pt(PT_CONTINUE, pid, (void *)1, 0)) return -1;
  for (int i = 0; i < 500; i++) { if (waitpid(pid, &st, WNOHANG) == pid) break; usleep(5000); st = -1; }
  if (st == -1) return -1;   /* did not come back in 2.5 s */
  struct reg o; if (pt(PT_GETREGS, pid, &o, 0)) return -1;
  if (ret) *ret = (uint64_t)o.r_rax;
  return o.r_rip == 0 ? 0 : -1;   /* came back through our trap, not a fault elsewhere */
}

/* keep: 1 leaves the proven page mapped and returns it in out; 0 frees it (a self-test of the console/timing only) */
static int xmem_core(pid_t pid, size_t len, struct amm_region *out, char *msg, size_t msglen, int keep) {
  uint32_t h = 0; int fh = -1;
  const char *names[] = {"libkernel.sprx", "libkernel_web.sprx", "libkernel_sys.sprx"};
  for (int i = 0; i < 3 && fh; i++) fh = kernel_dynlib_handle(pid, names[i], &h);
  uint64_t f_mmap = fh ? 0 : (uint64_t)kernel_dynlib_dlsym(pid, h, "mmap");
  uint64_t f_munmap = fh ? 0 : (uint64_t)kernel_dynlib_dlsym(pid, h, "munmap");
  if (!f_mmap || !f_munmap) { snprintf(msg, msglen, "extra memory: libkernel mmap not found; using the game's slack only"); return 0; }

  uint64_t my = kernel_get_ucred_authid(getpid());
  if (kernel_set_ucred_authid(getpid(), 0x4800000000010003l)) { snprintf(msg, msglen, "extra memory: could not raise own authid; using the game's slack only"); return 0; }
  int st = 0, ok = 0; uint64_t addr = 0; struct reg saved;
  if (pt(PT_ATTACH, pid, 0, 0)) { snprintf(msg, msglen, "extra memory: could not attach to the game; using the game's slack only"); goto restore; }
  waitpid(pid, &st, 0);
  if (pt(PT_GETREGS, pid, &saved, 0)) { snprintf(msg, msglen, "extra memory: could not read the game's registers; using the game's slack only"); goto detach; }

  /* 1. a read/write page */
  if (call(pid, &saved, f_mmap, 0x20000000, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, (uint64_t)-1, 0, &addr) || !addr || addr == (uint64_t)-1) {
    snprintf(msg, msglen, "extra memory: the game refused a new page; using the game's slack only"); addr = 0; goto detach;
  }
  { int64_t d = (int64_t)(addr - TEXT_END); if (d < 0) d = -d;
    if (d >= 0x7f000000) { snprintf(msg, msglen, "extra memory: the page landed out of jump range; using the game's slack only"); goto free_detach; } }

  /* 2. make it executable (kernel side) */
  if (kernel_mprotect(pid, (intptr_t)addr, len, PROT_READ | PROT_WRITE | PROT_EXEC) ||
      kernel_get_vmem_protection(pid, (intptr_t)addr, 0x1000) != (PROT_READ | PROT_WRITE | PROT_EXEC)) {
    snprintf(msg, msglen, "extra memory: the firmware would not make the page executable; using the game's slack only"); goto free_detach;
  }

  /* 3. prove it runs: mov eax, 0x1234 ; ret */
  { const uint8_t tc[] = {0xb8, 0x34, 0x12, 0, 0, 0xc3}; uint64_t r = 0;
    if (kernel_proc_copyin(pid, tc, (intptr_t)addr, sizeof tc)) { snprintf(msg, msglen, "extra memory: could not write the self-test; using the game's slack only"); goto free_detach; }
    if (call(pid, &saved, addr, 0, 0, 0, 0, 0, 0, &r) || (r & 0xffffffff) != 0x1234) {
      snprintf(msg, msglen, "extra memory: the page did not execute the self-test; using the game's slack only"); goto free_detach;
    }
  }

  /* the self-test passed */
  ok = 1;
  if (!keep) {   /* timing/console check only: give the page back */
    snprintf(msg, msglen, "extra memory self-test passed: %zu KB ran at 0x%llx, released", len / 1024, (unsigned long long)addr);
    goto free_detach;   /* ok stays 1 */
  }
  /* clear the self-test so the page starts blank for the allocator */
  { uint8_t z[64] = {0}; for (size_t o = 0; o < len; o += sizeof z) kernel_proc_copyin(pid, z, (intptr_t)(addr + o), len - o < sizeof z ? len - o : sizeof z); }
  out->kind = AMM_CODE; out->start = addr; out->end = addr + len; out->note = NULL;
  snprintf(msg, msglen, "extra memory: %zu KB of executable space at 0x%llx (in jump range)", len / 1024, (unsigned long long)addr);
  goto restore_regs;

free_detach:
  { uint64_t z; call(pid, &saved, f_munmap, addr, len, 0, 0, 0, 0, &z); }
restore_regs:
  pt(PT_SETREGS, pid, &saved, 0);
detach:
  pt(PT_DETACH, pid, (void *)1, 0);   /* resume the game */
restore:
  kernel_set_ucred_authid(getpid(), my);
  return ok;
}

int xmem_alloc(pid_t pid, size_t len, struct amm_region *out, char *msg, size_t msglen) {
  return xmem_core(pid, len, out, msg, msglen, 1);
}
int xmem_selftest(pid_t pid, size_t len, char *msg, size_t msglen) {
  struct amm_region tmp;
  return xmem_core(pid, len, &tmp, msg, msglen, 0);
}
