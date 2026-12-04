#!/usr/bin/env python3
"""mktab_code.py <out.h>: the code of the manager's tab in GTA VI's Settings (01.002.001), for the PS5 host.

The engine mechanism and this assembly come from Amalgam's Graphics tab (source/boot3/mktab.py, GPL-3.0), which
implemented independently the mechanism VI-Patch's tab showed:
  * text: the game's text lookup (0x1f6b340) is hooked one instruction in (0x1f6b348) and answers our joaat hashes;
  * tab:  the tab bar builder's virtual add (0x51d2085) first appends our tab object (game vtable 0xa0dd8c0);
  * rows: after the settings registry is built (0x52bf075) our member descriptors are registered with 0x52c0010.
Here the code is fixed: every table it reads sits at a fixed address, and the host fills the tables at game start
from the installed plugins (host/ps5/tab.c). Addresses are Amalgam's, proven on the console; they are declared as
claims of the built-in fix amalgam-mm/settings-tab, so the memory coordinator keeps plugins clear of them."""
import os
import struct
import subprocess
import sys
import tempfile

B = 0x400000
# in the two gaps nobody else uses: VI-Patch's caves fill most of the page (first person below 0x8f6937c, no clothing
# from 0x8f69580 and at 0x8f6a39e, ultrawide up to 0x8f6a26c), ps5-mvfg's FPS counter sits at 0x8f69480, gk's 120 Hz
# wrapper at 0x8f69500
CODE_A, CODE_A_END = 0x8f69380, 0x8f69400
CODE_B, CODE_B_END = 0x8f6a270, 0x8f6a330
CODE_C, CODE_C_END = 0x8f6a330, 0x8f6a370
RO, RO_END = 0xa3eda40, 0xa3ef400   # 0xa3ef400..0xa3ef800 is left to plugins; from 0xa3ef800 the game writes its own data at runtime
RW, RW_END = 0xe7c5500, 0xe7c6000
MAX_ROWS, MAX_TEXTS = 24, 96

# fixed table addresses (the host fills them)
TEXT_VT = RO + 0x000          # 8 slots
PROVIDER = RO + 0x040         # {attr_has, attr_find, game fn}
TAB_REC = RO + 0x060          # 48 bytes copied into the tab object
ATTR_TBL = RO + 0x090         # 17 {attribute global, offset} + terminator
ROW_LIST = RO + 0x1c0         # member pointers + 0
TEXT_TBL = ROW_LIST + 8 * (MAX_ROWS + 1)
TEXT_TBL = (TEXT_TBL + 15) & ~15
RO_DYN = (TEXT_TBL + 8 + 16 * MAX_TEXTS + 15) & ~15   # objects, strings, row records from here
HEAD = RW                      # registry head the rows are registered into
RING = RW + 0x40               # attribute-query log (research): u32 count, pad, then 8 x {u32 id, u32 row record, u32 caller, pad}
RW_DYN = RW + 0xd0             # values, members

H_TEXT, H_TEXT_ORIG, TEXT_RESUME = 0x1f6b348, '4155415453', 0x1f6b34d
H_TAB, H_TAB_ORIG = 0x51d2085, 'ff9080000000'
H_ROWS, H_ROWS_ORIG = 0x52bf075, '418b94241c020000'
H_FLAG, H_FLAG_ORIG, H_FLAG_NEW = 0x52e964a, 'b102', 'b100'
F_NEW, F_TABCTOR, F_ADDTAB, F_REGISTER = 0x6b700, 0xab31a0, 0x21c6600, 0x52c0010
VT_TAB, MEMBER_TYPE, PROVIDER_FN3, TAB_PTR0 = 0xa0dd8c0, 0xa291370, 0x1a1c230, 0xa0ccf00
H_COMMON = 0xe4df46d5
ATTRS = [(0xe799360, 0x0), (0xe79935c, 0x8), (0xe799380, 0x10), (0xe799384, 0x14), (0xe799350, 0x18), (0xe556850, 0x20),
         (0xe799358, 0x24), (0xe5606e8, 0x28), (0xe5606f8, 0x2c), (0xe560708, 0x30), (0xe5606c8, 0x34), (0xe5606d8, 0x38),
         (0xe560718, 0x3c), (0xe75a7f0, 0x40), (0xe75a800, 0x44), (0xe7c4668, 0x48), (0xe79938c, 0x4c)]

ASM = {
    CODE_A: '''
amm_text:
    lea r10, [rip + TEXT_TBL]
    mov r11d, dword ptr [r10]
    add r10, 8
1:  test r11d, r11d
    je 3f
    cmp esi, dword ptr [r10]
    je 2f
    add r10, 16
    dec r11d
    jmp 1b
2:  mov rax, qword ptr [r10 + 8]
    pop r14
    pop r15
    pop rbp
    ret
3:  push r13
    push r12
    push rbx
    jmp TEXT_RESUME
amm_rows:
    push rbx
    mov eax, dword ptr [r12 + 0x22c]
    mov dword ptr [rip + HEAD + 0x10], eax
    mov qword ptr [rip + HEAD + 0x18], r12
    lea rbx, [rip + ROW_LIST]
4:  mov rsi, qword ptr [rbx]
    test rsi, rsi
    je 5f
    lea rdi, [rip + HEAD]
    call F_REGISTER
    add rbx, 8
    jmp 4b
5:  pop rbx
    mov edx, dword ptr [r12 + 0x21c]
    ret
''',
    CODE_C: '''
amm_attr_has:
    call amm_attr_find
    test rax, rax
    setne al
    ret
amm_attr_find:
    mov rax, qword ptr [rdi + 8]
    lea rcx, [rip + ATTR_TBL]
7:  mov rdx, qword ptr [rcx]
    test rdx, rdx
    je 8f
    cmp esi, dword ptr [rdx]
    je 9f
    add rcx, 16
    jmp 7b
9:  add rax, qword ptr [rcx + 8]
    ret
8:  xor eax, eax
    ret
''',
    CODE_B: '''
amm_attr_log:                  # provider slot 1: note the attribute id and the row asked, then answer as before
    lea rcx, [rip + RING]
    mov eax, dword ptr [rcx]
    inc dword ptr [rcx]
    and eax, 7
    shl eax, 4
    add rcx, rax
    mov dword ptr [rcx + 16], esi
    mov rdx, qword ptr [rdi + 8]
    mov dword ptr [rcx + 20], edx
    mov rdx, qword ptr [rsp]
    mov dword ptr [rcx + 24], edx
    jmp amm_attr_find
amm_ret0:
    xor eax, eax
    ret
amm_getstr:
    mov rax, qword ptr [rdi + 8]
    mov qword ptr [rdx + 0x18], rax
    mov eax, 1
    ret
amm_tab:
    push rbx
    push r12
    push r15
    mov r15d, dword ptr [r13 + 0x1c]
    mov rax, qword ptr [rbp - 0x58]
    mov ebx, dword ptr [rax]
    mov edi, 0x40
    call F_NEW
    test rax, rax
    je 6f
    mov r12, rax
    and qword ptr [rax + 8], 0
    mov rdi, rax
    call F_TABCTOR
    lea rax, [rip + VT_TAB]
    mov qword ptr [r12], rax
    vmovups ymm0, ymmword ptr [rip + TAB_REC]
    vmovups ymmword ptr [r12 + 0x10], ymm0
    vmovups xmm0, xmmword ptr [rip + TAB_REC + 0x20]
    vmovups xmmword ptr [r12 + 0x30], xmm0
    vzeroupper
    cmp ebx, r15d
    sete byte ptr [r12 + 0x38]
    mov rdi, r13
    mov rsi, r12
    call F_ADDTAB
6:  pop r15
    pop r12
    pop rbx
    mov rax, qword ptr [r13]
    mov rdi, r13
    jmp qword ptr [rax + 0x80]
''',
}
SYMS = dict(RING=RING, TEXT_TBL=TEXT_TBL, TEXT_RESUME=TEXT_RESUME, HEAD=HEAD, ROW_LIST=ROW_LIST, F_REGISTER=F_REGISTER,
            F_NEW=F_NEW, F_TABCTOR=F_TABCTOR, VT_TAB=VT_TAB, TAB_REC=TAB_REC, F_ADDTAB=F_ADDTAB, ATTR_TBL=ATTR_TBL)


def assemble(addr, src):
    d = tempfile.mkdtemp()
    open(f'{d}/c.s', 'w').write('.intel_syntax noprefix\n.text\n' + src)
    subprocess.check_call(['clang', '-target', 'x86_64-unknown-none', '-c', f'{d}/c.s', '-o', f'{d}/c.o'])
    subprocess.check_call(['ld.lld', '-m', 'elf_x86_64', '--section-start=.text=%#x' % (B + addr), '-e', '0',
                           *[f'--defsym={k}={B + v:#x}' for k, v in SYMS.items()], '-o', f'{d}/c.elf', f'{d}/c.o'])
    subprocess.check_call(['llvm-objcopy', '-O', 'binary', '-j', '.text', f'{d}/c.elf', f'{d}/c.bin'])
    nm = subprocess.check_output(['llvm-nm', f'{d}/c.elf']).decode()
    syms = {l.split()[2]: int(l.split()[0], 16) - B for l in nm.splitlines() if l.split()[2].startswith('amm_')}
    return open(f'{d}/c.bin', 'rb').read(), syms


code, labels = {}, {}
for addr in (CODE_C, CODE_A, CODE_B):   # C first: B jumps to amm_attr_find
    if addr == CODE_B: SYMS['amm_attr_find'] = labels['amm_attr_find']
    b, sy = assemble(addr, ASM[addr])
    code[addr] = b
    labels.update(sy)
for a, e in ((CODE_A, CODE_A_END), (CODE_B, CODE_B_END), (CODE_C, CODE_C_END)):
    assert len(code[a]) <= e - a, ('code too big', hex(a))

arr = lambda name, b: f'static const uint8_t {name}[{len(b)}] = {{{",".join(str(x) for x in b)}}};\n'
with open(sys.argv[1], 'w', newline='\n') as f:
    f.write('/* generated by tools/mktab_code.py: code of the manager tab in GTA VI Settings. Do not edit. */\n'
            '#pragma once\n#include <stdint.h>\n')
    for n, v in dict(TAB_CODE_A=CODE_A, TAB_CODE_B=CODE_B, TAB_CODE_C=CODE_C, TAB_RO=RO, TAB_RO_END=RO_END, TAB_RW=RW,
                     TAB_RW_END=RW_END, TAB_TEXT_VT=TEXT_VT, TAB_PROVIDER=PROVIDER, TAB_REC=TAB_REC, TAB_ATTR_TBL=ATTR_TBL,
                     TAB_ROW_LIST=ROW_LIST, TAB_TEXT_TBL=TEXT_TBL, TAB_RO_DYN=RO_DYN, TAB_HEAD=HEAD, TAB_RW_DYN=RW_DYN,
                     TAB_H_TEXT=H_TEXT, TAB_H_TAB=H_TAB, TAB_H_ROWS=H_ROWS, TAB_H_FLAG=H_FLAG, TAB_MEMBER_TYPE=MEMBER_TYPE,
                     TAB_PROVIDER_FN3=PROVIDER_FN3, TAB_PTR0=TAB_PTR0, TAB_H_COMMON=H_COMMON,
                     TAB_L_TEXT=labels['amm_text'], TAB_L_ROWS=labels['amm_rows'], TAB_L_TAB=labels['amm_tab'],
                     TAB_L_RET0=labels['amm_ret0'], TAB_L_GETSTR=labels['amm_getstr'],
                     TAB_L_ATTR_HAS=labels['amm_attr_has'], TAB_L_ATTR_FIND=labels['amm_attr_find'], TAB_L_ATTR_LOG=labels['amm_attr_log'], TAB_RING=RING).items():
        f.write(f'#define {n} {v:#x}ULL\n')
    f.write(f'#define TAB_MAX_ROWS {MAX_ROWS}\n#define TAB_MAX_TEXTS {MAX_TEXTS}\n')
    f.write(arr('TAB_CODE_A_BYTES', code[CODE_A]) + arr('TAB_CODE_B_BYTES', code[CODE_B]) + arr('TAB_CODE_C_BYTES', code[CODE_C]))
    for n, h in (('TAB_H_TEXT_ORIG', H_TEXT_ORIG), ('TAB_H_TAB_ORIG', H_TAB_ORIG), ('TAB_H_ROWS_ORIG', H_ROWS_ORIG),
                 ('TAB_H_FLAG_ORIG', H_FLAG_ORIG), ('TAB_H_FLAG_NEW', H_FLAG_NEW)):
        f.write(arr(n, bytes.fromhex(h)))
    f.write('static const uint64_t TAB_ATTRS[][2] = {' + ','.join(f'{{{a:#x},{o:#x}}}' for a, o in ATTRS) + '};\n')
    f.write(f'#define TAB_NATTRS {len(ATTRS)}\n')
print(f'tab code: {len(code[CODE_A])}+{len(code[CODE_B])}+{len(code[CODE_C])} B; RO dynamic from {RO_DYN:#x}', file=sys.stderr)
