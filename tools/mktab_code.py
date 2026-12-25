#!/usr/bin/env python3
"""mktab_code.py <out.h>: the code of the manager's tab in GTA VI's Settings, for the PS5 host, for each game build.

The engine mechanism and this assembly come from Amalgam's Graphics tab (source/boot3/mktab.py, GPL-3.0), which
implemented independently the mechanism VI-Patch's tab showed:
(addresses below are 01.002.001's; the BUILDS table has every build's)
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
# The tab's three code caves sit in gaps gk's frame-gen engine leaves free, all below gk's lowest claim (0x8f69500) or
# in the 0x8f6a270..0x8f6a370 gap between gk's two staging blobs (0x8f6a000..0x8f6a270 and 0x8f6a370..0x8f6a600). The
# game does NOT write these at runtime (the watchdog's learned-bad list is 0x8f6a0c0..0x8f6a240 only, never 0x8f6a270).
# CODE_A sits at 0x8f69400, ABOVE the host's one-shot DirectMemory-allocator cave: that cave is 209 B + a 26 B stub
# installed at SCRATCH=0x8f69300 (xmem.c) whenever any cave overflows into the pool, so it runs 0x8f69300..0x8f693eb --
# the old CODE_A at 0x8f69380 overlapped it and the tab failed "0x8f69381 in use" the moment the pool was used.
# builds.json hands out ONLY the 0x8f6b300 tail as cave slack now, so plugin caves overflow into the near DirectMemory
# pool instead of first-fitting up into 0x8f6a270 (which is what made the tab fail "in use" in big loadouts).
# (01.002.001: CODE_A, CODE_B, CODE_C in BUILDS)
# RO sits ABOVE ViceTuner's FrameGen struct. ViceTuner (HSgod 2.1.0) parks a ~2 KB "VTFG" state block at 0xa3eda40 the
# moment its FG engine attaches, and ABORTS FG if that block is not clean -- so the tab must not claim 0xa3eda40 or the
# two collide (tab installs -> FG aborts; FG runs -> tab fails "in use"). ps5debug-NG dump of 01.002.001 in gameplay
# (2026-12-06, under ViceTuner FG) showed ViceTuner uses 0xa3eda40..0xa3ee230 + a pointer at 0xa3ee2e0, then a 7440 B
# all-zero run 0xa3ee2f0..0xa3f0000 before the game's own data begins AT 0xa3f0000. The tab's 6592 B RO fits in that
# window (ends 0xa3efcb0, 848 B clear of the game data). Other engines (gk/LPZ/mvfg) do not touch 0xa3eda40, so moving
# the tab up is safe for them too; 0xa3eda40..0xa3ee2f0 is simply left for ViceTuner's block.
# (01.002.001: RO, RW in BUILDS)
#
# 01.003.001: exactly the areas Amalgam's own Graphics tab uses there (mktab.py in its source; run on the console with
# frame generation, 2026-12-24). The manager starts Amalgam's engine with that tab off, so they are free for this one.
BUILDS = {
    '01.002.001': dict(
        CODE_A=(0x8f69400, 0x8f69480), CODE_B=(0x8f6a270, 0x8f6a330), CODE_C=(0x8f6a330, 0x8f6a370),
        RO=(0xa3ee2f0, 0xa3efcb0), RW=(0xe7c5500, 0xe7c6000),
        H_TEXT=(0x1f6b348, '4155415453'), H_TAB=(0x51d2085, 'ff9080000000'), H_ROWS=(0x52bf075, '418b94241c020000'),
        H_FLAG=(0x52e964a, 'b102', 'b100'),
        F_NEW=0x6b700, F_TABCTOR=0xab31a0, F_ADDTAB=0x21c6600, F_REGISTER=0x52c0010,
        VT_TAB=0xa0dd8c0, MEMBER_TYPE=0xa291370, PROVIDER_FN3=0x1a1c230, TAB_PTR0=0xa0ccf00,
        ATTRS=[0xe799360, 0xe79935c, 0xe799380, 0xe799384, 0xe799350, 0xe556850, 0xe799358, 0xe5606e8, 0xe5606f8, 0xe560708,
               0xe5606c8, 0xe5606d8, 0xe560718, 0xe75a7f0, 0xe75a800, 0xe7c4668, 0xe79938c]),
    '01.003.001': dict(
        CODE_A=(0x8ec9380, 0x8ec9400), CODE_B=(0x8ec9580, 0x8ec9680), CODE_C=(0x8ec9680, 0x8ec96c0),
        RO=(0xa349bc0, 0xa34bf00), RW=(0xe6e1e00, 0xe6e2900),
        H_TEXT=(0x1e19c48, '4155415453'), H_TAB=(0x50b18d4, 'ff9080000000'), H_ROWS=(0x519e175, '418b94241c020000'),
        H_FLAG=(0x51c878a, 'b102', 'b100'),
        F_NEW=0x15666c0, F_TABCTOR=0xaf1fd0, F_ADDTAB=0x1f8e580, F_REGISTER=0x519f100,
        VT_TAB=0xa0392a0, MEMBER_TYPE=0xa1ed460, PROVIDER_FN3=None, TAB_PTR0=0xa0288e0,   # None: our own amm_attr_count
        ATTRS=[0xe6b5a80, 0xe6b5a7c, 0xe6b5aa0, 0xe6b5aa4, 0xe6b5a70, 0xe472f20, 0xe6b5a78, 0xe47cde0, 0xe47cdf0, 0xe47ce00,
               0xe47cdc0, 0xe47cdd0, 0xe47ce10, 0xe676ef8, 0xe676f08, 0xe6e0f28, 0xe6b5aac]),
}
ATTR_OFFS = [0x0, 0x8, 0x10, 0x14, 0x18, 0x20, 0x24, 0x28, 0x2c, 0x30, 0x34, 0x38, 0x3c, 0x40, 0x44, 0x48, 0x4c]
H_COMMON = 0xe4df46d5
MAX_ROWS, MAX_TEXTS = 24, 96

ASM = {
    'A': '''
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
    'C': '''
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
    'C_COUNT': '''
amm_attr_count:                # provider slot 2: how many attributes (the game's own readers answer theirs the same way)
    mov eax, 17
    ret
''',
    'B': '''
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


def assemble(addr, src, syms):
    d = tempfile.mkdtemp()
    open(f'{d}/c.s', 'w').write('.intel_syntax noprefix\n.text\n' + src)
    subprocess.check_call(['clang', '-target', 'x86_64-unknown-none', '-c', f'{d}/c.s', '-o', f'{d}/c.o'])
    subprocess.check_call(['ld.lld', '-m', 'elf_x86_64', '--section-start=.text=%#x' % (B + addr), '-e', '0',
                           *[f'--defsym={k}={B + v:#x}' for k, v in syms.items()], '-o', f'{d}/c.elf', f'{d}/c.o'])
    subprocess.check_call(['llvm-objcopy', '-O', 'binary', '-j', '.text', f'{d}/c.elf', f'{d}/c.bin'])
    nm = subprocess.check_output(['llvm-nm', f'{d}/c.elf']).decode()
    out = {l.split()[2]: int(l.split()[0], 16) - B for l in nm.splitlines() if l.split()[2].startswith('amm_')}
    return open(f'{d}/c.bin', 'rb').read(), out


def layout(name, b):
    """every field of struct tab_layout for one build"""
    ro, ro_end = b['RO']; rw, rw_end = b['RW']
    v = dict(ro=ro, ro_end=ro_end, rw=rw, rw_end=rw_end)
    # fixed table addresses (the host fills them)
    v['text_vt'] = ro                      # 8 slots
    v['provider'] = ro + 0x040             # {attr_has, attr_find, count}
    v['rec'] = ro + 0x060                  # 48 bytes copied into the tab object
    v['attr_tbl'] = ro + 0x090             # 17 {attribute global, offset} + terminator
    v['row_list'] = ro + 0x1c0             # member pointers + 0
    v['text_tbl'] = (v['row_list'] + 8 * (MAX_ROWS + 1) + 15) & ~15
    v['ro_dyn'] = (v['text_tbl'] + 8 + 16 * MAX_TEXTS + 15) & ~15   # objects, strings, row records from here
    v['head'] = rw                         # registry head the rows are registered into
    v['ring'] = rw + 0x40                  # attribute-query log (research): u32 count, pad, then 8 x {u32 id, u32 row record, u32 caller, pad}
    v['rw_dyn'] = rw + 0xd0                # values, members
    syms = dict(RING=v['ring'], TEXT_TBL=v['text_tbl'], TEXT_RESUME=b['H_TEXT'][0] + 5, HEAD=v['head'], ROW_LIST=v['row_list'],
                F_REGISTER=b['F_REGISTER'], F_NEW=b['F_NEW'], F_TABCTOR=b['F_TABCTOR'], VT_TAB=b['VT_TAB'], TAB_REC=v['rec'],
                F_ADDTAB=b['F_ADDTAB'], ATTR_TBL=v['attr_tbl'])
    code, labels = {}, {}
    for part in 'CAB':   # C first: B jumps to amm_attr_find
        a, end = b['CODE_' + part]
        src = ASM[part] + (ASM['C_COUNT'] if part == 'C' and b['PROVIDER_FN3'] is None else '')
        if part == 'B': syms['amm_attr_find'] = labels['amm_attr_find']
        code[part], sy = assemble(a, src, syms); labels.update(sy)
        assert len(code[part]) <= end - a, (name, 'code too big', part)
        v['code_' + part.lower()] = a
    for l in ('text', 'rows', 'tab', 'ret0', 'getstr', 'attr_has', 'attr_find', 'attr_log'): v['l_' + l] = labels['amm_' + l]
    v.update(h_text=b['H_TEXT'][0], h_tab=b['H_TAB'][0], h_rows=b['H_ROWS'][0], h_flag=b['H_FLAG'][0], member_type=b['MEMBER_TYPE'],
             provider_fn3=labels['amm_attr_count'] if b['PROVIDER_FN3'] is None else b['PROVIDER_FN3'], ptr0=b['TAB_PTR0'])
    assert len(b['ATTRS']) == len(ATTR_OFFS)
    return v, code


built = {n: layout(n, b) for n, b in BUILDS.items()}
hexs = lambda b: '{' + ','.join(str(x) for x in b) + '}'
fields = list(next(iter(built.values()))[0])
cmax = {p: max(len(c[p]) for _, c in built.values()) for p in 'ABC'}
with open(sys.argv[1], 'w', newline='\n') as f:
    f.write('/* generated by tools/mktab_code.py: code of the manager tab in GTA VI Settings, per game build. Do not edit. */\n'
            '#pragma once\n#include <stdint.h>\n#include <stddef.h>\n')
    f.write(f'#define TAB_MAX_ROWS {MAX_ROWS}\n#define TAB_MAX_TEXTS {MAX_TEXTS}\n#define TAB_NATTRS {len(ATTR_OFFS)}\n#define TAB_H_COMMON {H_COMMON:#x}ULL\n')
    f.write(f'#define TAB_AREA_MAX {max(v["ro_end"] - v["ro"] for v, _ in built.values()):#x}   /* the largest area of any build */\n')
    f.write('struct tab_layout {\n  const char *build;\n  uint64_t ' + ', '.join(fields) + ';\n'
            + ''.join(f'  size_t code_{p.lower()}_len; uint8_t code_{p.lower()}_bytes[{cmax[p]}];\n' for p in 'ABC')
            + '  uint8_t h_text_orig[5], h_tab_orig[6], h_rows_orig[8], h_flag_orig[2], h_flag_new[2];\n  uint64_t attrs[TAB_NATTRS][2];\n};\n')
    f.write('static const struct tab_layout TAB_LAYOUTS[] = {\n')
    for n, (v, code) in built.items():
        b = BUILDS[n]
        f.write(f'  {{.build = "{n}",\n   ' + ', '.join(f'.{k} = {v[k]:#x}ULL' for k in fields) + ',\n')
        for p in 'ABC': f.write(f'   .code_{p.lower()}_len = {len(code[p])}, .code_{p.lower()}_bytes = {hexs(code[p])},\n')
        for k, h in (('h_text_orig', b['H_TEXT'][1]), ('h_tab_orig', b['H_TAB'][1]), ('h_rows_orig', b['H_ROWS'][1]),
                     ('h_flag_orig', b['H_FLAG'][1]), ('h_flag_new', b['H_FLAG'][2])):
            f.write(f'   .{k} = {hexs(bytes.fromhex(h))},\n')
        f.write('   .attrs = {' + ','.join(f'{{{a:#x},{o:#x}}}' for a, o in zip(b['ATTRS'], ATTR_OFFS)) + '}},\n')
    f.write('};\n#define TAB_NLAYOUTS ((int)(sizeof TAB_LAYOUTS / sizeof *TAB_LAYOUTS))\n')
for n, (v, code) in built.items():
    print(f'tab code {n}: {len(code["A"])}+{len(code["B"])}+{len(code["C"])} B; RO dynamic from {v["ro_dyn"]:#x}', file=sys.stderr)
