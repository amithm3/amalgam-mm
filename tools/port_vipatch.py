#!/usr/bin/env python3
"""Port VI-Patch (ZiZc3, GPL-3.0 by permission: ZiZc3/VI-Patch#156) into an Amalgam Mod Manager manifest.

    port_vipatch.py <VI-Patch/src/PPSA38500.xml> <VI-Patch/src/patches.h> <out manifest.json> <version> [game image]

Every entry of VI-Patch's patch list becomes one fix, byte for byte, credited to the authors VI-Patch names.
Original bytes come from VI-Patch's generated table (patches.h, made from the 01.002.001 dump); lines missing there
are read from the game image if one is given. A line over zero-filled memory inside a known free code region becomes
pinned memory at VI-Patch's address; zero-filled lines elsewhere stay plain patches over zeros."""
import json
import re
import sys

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
}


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
