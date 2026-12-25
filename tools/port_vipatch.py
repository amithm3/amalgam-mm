#!/usr/bin/env python3
"""Port VI-Patch (ZiZc3, GPL-3.0 by permission: ZiZc3/VI-Patch#156) into an Amalgam Mod Manager manifest.

    port_vipatch.py <VI-Patch/src/PPSA38500.xml> <VI-Patch/src/patches.h> <out manifest.json> <version> [game image]

Every entry of VI-Patch's patch list becomes one fix, byte for byte, credited to the authors VI-Patch names.
Original bytes come from VI-Patch's generated table (patches.h, made from the 01.002.001 dump); lines missing there
are read from the game image if one is given. A line over zero-filled memory inside a known free code region becomes
pinned memory at VI-Patch's address; zero-filled lines elsewhere stay plain patches over zeros."""
import json
import re
import struct
import subprocess
import sys
import tempfile

BASE = 0x400000
CODE_REGION = (0x8f692e0, 0x8f6c000)

# VI-Patch entry name -> (fix id, feature, label, apply, default)
MAP = {
    'Unlock FPS':              ('fps-unlock', 'timing.fps_cap', 'Unlocked frame rate', 'launch', False),
    '60 FPS':                  ('fps-60', 'timing.fps_cap', '60 FPS', 'launch', False),
    '40 FPS':                  ('fps-40', 'timing.fps_cap', '40 FPS', 'launch', False),
    '1080p':                   ('res-1080p', 'render.scale', '1080p render', 'launch', False),
    '720p':                    ('res-720p', 'render.scale', '720p render', 'launch', False),
    'No Motion Blur':          ('no-motion-blur', 'postfx.no_motion_blur', 'No motion blur', 'paused', False),
    'No Bloom':                ('no-bloom', 'postfx.no_bloom', 'No bloom', 'launch', False),
    'No Vignette':             ('no-vignette', 'postfx.no_vignette', 'No vignette', 'live', True),
    'No Dark Edges':           ('no-dark-edges', 'postfx.no_dark_edges', 'No dark edges', 'paused', True),
    'No depth of field':       ('no-dof', 'postfx.no_dof', 'No depth of field', 'live', False),
    'No lens flare':           ('no-lens-flare', 'postfx.no_lens_flare', 'No lens flare', 'launch', False),
    'Skip intro logos':        ('skip-intro', 'boot.skip_intro', 'Skip intro logos', 'launch', True),
    'Close game fix':          ('close-fix', 'system.close_fix', 'Close-game fix (mount read-only)', 'launch', False),
    'Weather fix':             ('weather', 'world.weather.dynamic', 'Weather fix', 'launch', False),
    'Weather fix Classic':     ('weather-classic', 'world.weather.dynamic', 'Weather fix Classic', 'launch', False),
    'First person':            ('first-person', 'camera.first_person', 'First person', 'launch', False),
    'No clothing':             ('no-clothing', 'character.no_clothing', 'No clothing', 'launch', False),
    'Mandy replaces Lucia':    ('mandy', 'character.lucia_replacement', 'Mandy replaces Lucia', 'launch', False),
    'Vicky replaces Lucia':    ('vicky', 'character.lucia_replacement', 'Vicky replaces Lucia', 'launch', False),
    'PS5 preset on PS5 Pro with PSSR': ('pro-preset-pssr', 'render.pro_preset', 'PS5 preset on Pro (PSSR)', 'launch', False),
    'PS5 Preset on PS5 Pro with TAA':  ('pro-preset-taa', 'render.pro_preset', 'PS5 preset on Pro (TAA)', 'launch', False),
    'Uncensored':              ('uncensored', 'content.uncensored', 'Uncensored', 'launch', False),
    'Ultrawide 21:9':          ('ultrawide-21-9', 'display.aspect', 'Ultrawide 21:9', 'launch', False),
    'Ultrawide 32:9':          ('ultrawide-32-9', 'display.aspect', 'Ultrawide 32:9', 'launch', False),
    'Freecam':                 ('freecam', 'camera.freecam', 'Freecam (R3 + D-pad Left)', 'launch', False),
    'No Camera Shake':         ('no-camera-shake', 'camera.no_shake', 'No camera shake', 'launch', False),
    'Gyro aim':                ('gyro-aim', 'camera.gyro_aim', 'Gyro aim', 'launch', False),
    'Gore dead bodies':        ('gore-bodies', 'content.gore', 'Gore on dead bodies', 'launch', False),
    'Dismemberment 25%':       ('dismember-25', 'content.dismemberment', 'Dismemberment 25%', 'launch', False),
    'Dismemberment 50%':       ('dismember-50', 'content.dismemberment', 'Dismemberment 50%', 'launch', False),
    'Dismemberment 100%':      ('dismember-100', 'content.dismemberment', 'Dismemberment 100%', 'launch', False),
    'No criminal profile':     ('no-criminal-profile', 'game.no_criminal_profile', 'No criminal profile', 'launch', False),
}


def disasm(code, base):
    """(addr, length, branch-or-rip target or None) for each instruction, via llvm-objdump"""
    d = tempfile.mkdtemp()
    open(f'{d}/c.bin', 'wb').write(code)
    subprocess.check_call(['llvm-objcopy', '-I', 'binary', '-O', 'elf64-x86-64', '--rename-section=.data=.text,code',
                           f'{d}/c.bin', f'{d}/c.o'])
    out = subprocess.check_output(['llvm-objdump', '-d', '-M', 'intel', f'{d}/c.o']).decode()   # 0-based: base added below
    ins = []
    for line in out.splitlines():
        m = re.match(r'\s*([0-9a-f]+):\s+([0-9a-f]{2}(?: [0-9a-f]{2})*)\s*\t(.*)', line)   # bytes, then a tab
        if not m:
            continue
        addr, raw, text = base + int(m.group(1), 16), bytes(int(x, 16) for x in m.group(2).split()), m.group(3)
        end, tgt = addr + len(raw), None
        # targets from the raw bytes (objdump's own comments use the wrong base for RIP operands)
        r = re.search(r'\[rip ([+-]) 0x([0-9a-f]+)\]', text)
        if r:
            tgt = end + (int(r.group(2), 16) * (1 if r.group(1) == '+' else -1))
        elif raw[0] in (0xe8, 0xe9) and len(raw) == 5:
            tgt = end + struct.unpack_from('<i', raw, 1)[0]
        elif raw[0] == 0x0f and 0x80 <= raw[1] <= 0x8f and len(raw) == 6:
            tgt = end + struct.unpack_from('<i', raw, 2)[0]
        elif raw[0] in (0xeb,) or 0x70 <= raw[0] <= 0x7f:     # short jumps
            tgt = end + struct.unpack_from('<b', raw, 1)[0]
        ins.append((addr, len(raw), tgt, text))
    return ins


def disp_at(raw, addr, tgt):
    """offset and trailing byte count of the 32-bit displacement in one instruction that reaches tgt"""
    end = addr + len(raw)
    if raw[0] in (0xe8, 0xe9) and len(raw) == 5:
        return 1, 0
    if raw[0] == 0x0f and 0x80 <= raw[1] <= 0x8f and len(raw) == 6:
        return 2, 0
    hits = [k for k in range(len(raw) - 3) if struct.unpack_from('<i', raw, k)[0] == tgt - end]
    return (hits[0], len(raw) - hits[0] - 4) if len(hits) == 1 else (None, None)


def template(code, base, caves, own):
    """code at base as a template: references out of the block become {rel32:...} placeholders aimed at the same
    target (game code/data, or one of this fix's caves by name). Raises ValueError when it can't be done safely."""
    ins = disasm(code, base)
    starts = {i[0] for i in ins}
    if sum(i[1] for i in ins) != len(code) or any('(bad)' in i[3] for i in ins):
        raise ValueError('does not disassemble cleanly')
    out, last = [], 0
    for addr, n, tgt, text in ins:
        if tgt is None:
            continue
        if own and own[0] <= tgt < own[1]:
            if tgt not in starts and not re.search(r'\[rip', text):
                raise ValueError(f'internal jump into the middle of an instruction at {addr:#x}')
            continue
        raw = code[addr - base:addr - base + n]
        if (raw[0] == 0xeb or 0x70 <= raw[0] <= 0x7f) and len(raw) == 2:
            raise ValueError(f'short jump out of the block at {addr:#x}')
        k, tail = disp_at(raw, addr, tgt)
        if k is None:
            raise ValueError(f'no unique displacement in {text!r} at {addr:#x}')
        name = next((c['name'] + f'+{tgt - c["_at"]:#x}' for c in caves if c['_at'] <= tgt <= c['_at'] + c['size']), None)
        if name is None:
            name = f'game+{tgt:#x}'
        o = addr - base + k
        out.append(code[last:o].hex()); out.append('{rel32:' + name + (f',+{tail}' if tail else '') + '}'); last = o + 4
    out.append(code[last:].hex())
    return ''.join(out)


def resolve_py(tmpl, at, caves):
    """the manager's resolver, enough of it to check templates (rel32 only)"""
    out, p = bytearray(), 0
    for m in re.finditer(r'\{rel32:([^,}]+)(?:,\+(\d+))?\}', tmpl):
        out += bytes.fromhex(tmpl[p:m.start()]); field = at + len(out)
        nm, _, off = m.group(1).partition('+'); off = int(off, 0) if off else 0
        t = off if nm == 'game' else next(c['_at'] for c in caves if c['name'] == nm) + off
        out += struct.pack('<i', t - (field + 4 + int(m.group(2) or 0))); p = m.end()
    return bytes(out + bytes.fromhex(tmpl[p:]))


def make_placed(fix):
    """VI-Patch's caves sit at fixed addresses; frame-generation engines use fixed parts of the same region. As placed
    memory the manager puts them wherever is free for the fixes that are on. Every check must pass, or they stay pinned."""
    caves = fix.get('memory', [])
    if not caves:
        return
    for c in caves:
        c['_at'] = int(c['at'], 16)
    try:
        tm = {}
        for c in caves:
            if c.get('kind') in ('data', 'rodata'):  # data/rodata tables are read by caves, not disassembled
                continue
            code = bytes.fromhex(c['init'])
            tm[c['name']] = template(code, c['_at'], caves, (c['_at'], c['_at'] + c['size']))
        pt = []
        for p in fix['patches']:
            rva, new = int(p['rva'], 16), bytes.fromhex(p['new'])
            refs = [i for i in disasm(new, rva) if i[2] is not None and any(c['_at'] <= i[2] <= c['_at'] + c['size'] for c in caves)]
            pt.append(template(new, rva, caves, None) if refs else p['new'])
        # 1. resolved at VI-Patch's own addresses, every template gives back VI-Patch's bytes
        for c in caves:
            if c.get('kind') in ('data', 'rodata'):
                continue
            if resolve_py(tm[c['name']], c['_at'], caves) != bytes.fromhex(c['init']):
                raise ValueError(f'{c["name"]}: template does not round-trip')
        for p, t in zip(fix['patches'], pt):
            if resolve_py(t, int(p['rva'], 16), caves) != bytes.fromhex(p['new']):
                raise ValueError(f'patch {p["rva"]}: template does not round-trip')
        # 2. resolved somewhere else, no 32-bit value may still point at a cave's old address (a missed reference)
        moved = [dict(c, _at=c['_at'] + 0x100000) for c in caves]
        olds = [(c['_at'], c['_at'] + c['size']) for c in caves]
        for nm, t, at in [(c['name'], tm[c['name']], m['_at']) for c, m in zip(caves, moved) if c.get('kind') not in ('data', 'rodata')] + \
                         [(p['rva'], t, int(p['rva'], 16)) for p, t in zip(fix['patches'], pt)]:
            b = resolve_py(t, at, moved)
            for k in range(len(b) - 3):
                d = struct.unpack_from('<i', b, k)[0]
                for tail in range(5):
                    if any(lo <= at + k + 4 + tail + d < hi for lo, hi in olds) and abs(d) > 0x80:
                        raise ValueError(f'{nm}: +{k:#x} may still reference an old cave address')
    except ValueError as e:
        print(f'{fix["id"]}: caves stay pinned ({e})', file=sys.stderr)
        for c in caves:
            del c['_at']
        return
    for c in caves:
        at = c.pop('_at'); del c['at']
        if c.get('kind') not in ('data', 'rodata'):  # data/rodata tables keep their raw bytes; only code is templated
            c['init'] = tm[c['name']]
        c['align'] = min(64, at & -at)
    for p, t in zip(fix['patches'], pt):
        p['new'] = t
    print(f'{fix["id"]}: {len(caves)} caves placed by the manager', file=sys.stderr)


def entries(xml):
    for m in re.finditer(r'<Metadata([^>]*)>(.*?)</Metadata>', xml, re.S):
        a = dict(re.findall(r'(\w+)="([^"]*)"', m.group(1)))
        lines = [(int(ad, 16) - BASE, v.lower()) for ad, v in
                 re.findall(r'<Line[^>]*Address="(0x[0-9a-fA-F]+)"[^>]*Value="([0-9a-fA-F]+)"', m.group(2))]
        yield a, lines


def table(src):   # patches.h: {rva, len, "orig", "new"}
    t = {}
    for rva, n, o, nw in re.findall(r'\{\s*(0x[0-9a-fA-F]+)\s*,\s*(\d+)\s*,\s*"([0-9a-fA-F]+)"\s*,\s*"([0-9a-fA-F]+)"', src):
        t[(int(rva, 16), nw.lower())] = o.lower()
    return t


def main():
    xml, ph, out, version = sys.argv[1:5]
    image = open(sys.argv[5], 'rb') if len(sys.argv) > 5 else None
    orig = table(open(ph).read())
    fixes, missing = [], []
    for a, lines in entries(open(xml).read()):
        name = a.get('Name', '')
        if name not in MAP:
            missing.append(name)
            continue
        fid, feature, label, apply, default = MAP[name]
        fix = {'id': fid, 'feature': feature, 'label': label, 'author': a.get('Author', 'ZiZc3'),
               'description': a.get('Note', label), 'apply': apply, 'default': default, 'patches': []}
        for rva, new in lines:
            o = orig.get((rva, new))
            if o is None and image:
                image.seek(rva)
                o = image.read(len(new) // 2).hex()
            if o is None:
                sys.exit(f'{name}: no original bytes for {rva:#x} (give the game image)')
            if len(o) != len(new):
                sys.exit(f'{name}: {rva:#x} length mismatch')
            if set(o) == {'0'} and len(new) >= 64 and CODE_REGION[0] <= rva < CODE_REGION[1]:
                fix.setdefault('memory', []).append({'name': f'cave_{rva:x}', 'kind': 'code', 'size': len(new) // 2,
                                                     'at': f'{rva:#x}', 'init': new})
            else:
                fix['patches'].append({'rva': f'{rva:#x}', 'orig': o, 'new': new})
        make_placed(fix)
        fixes.append(fix)
    if missing:
        sys.exit('entries without a mapping (add them to MAP): ' + ', '.join(missing))
    manifest = {
        'standard': 1, 'id': 'vi-patch', 'name': 'VI-Patch', 'short': 'VI-Patch', 'author': 'ZiZc3', 'license': 'GPL-3.0',
        'version': version,
        'credits': "ZiZc3 and the researchers VI-Patch credits (per fix); used under GPL-3.0 with credit by ZiZc3's "
                   "permission (https://github.com/ZiZc3/VI-Patch/issues/156)",
        'builds': ['01.002.001'], 'fixes': fixes,
    }
    with open(out, 'w') as f:
        json.dump(manifest, f, indent=2, ensure_ascii=False)
        f.write('\n')
    print(f'{len(fixes)} fixes', file=sys.stderr)


if __name__ == '__main__':
    main()
