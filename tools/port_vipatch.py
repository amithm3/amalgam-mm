#!/usr/bin/env python3
"""Port VI-Patch (ZiZc3, GPL-3.0 by permission: ZiZc3/VI-Patch#156) into an Amalgam Mod Manager manifest.

    port_vipatch.py <VI-Patch/src/patches.h> <out manifest.json>

Reads VI-Patch's generated patch table and writes one fix per ported group, byte for byte. A group whose first line
fills zero-filled memory (a code cave) becomes pinned memory at VI-Patch's own address; the rest become patches.
Groups that need VI-Patch's payload logic (shared sites switched by its own code, gyro, radio, tabs) are not ported."""
import json
import re
import sys

LINE = re.compile(r'\{\s*(0x[0-9a-fA-F]+)\s*,\s*(\d+)\s*,\s*"([0-9a-fA-F]+)"\s*,\s*"([0-9a-fA-F]+)"\s*\}')

# group -> (fix id, feature, label, apply, default, description)
PORT = {
    'g3':  ('no-vignette', 'postfx.no_vignette', 'No vignette', 'live', True,
            "Removes the dark vignette around the screen (one-byte jne -> jno per site, safe while playing)."),
    'gD':  ('no-dark-edges', 'postfx.no_dark_edges', 'No dark edges', 'paused', True,
            "Removes the dynamic dark gradient at the screen edges (POSTFX)."),
    'g4':  ('no-dof', 'postfx.no_dof', 'No depth of field', 'live', False, "Turns off the background blur."),
    'gL':  ('no-lens-flare', 'postfx.no_lens_flare', 'No lens flare', 'launch', False,
            "Applies PhotoMode_LensFlaresMin through the performance-mode timecycle slot."),
    'gMB': ('no-motion-blur', 'postfx.no_motion_blur', 'No motion blur', 'paused', False,
            "Motion blur strength 0 in third and first person."),
    'g5':  ('skip-intro', 'boot.skip_intro', 'Skip intro logos', 'launch', True,
            "Skips the Rockstar logo movie at startup."),
    'g6':  ('weather', 'world.weather.dynamic', 'Weather fix', 'launch', False,
            "VI-Patch's weather fix: a cave routine replaces the broken 01.002.001 forecast lookup."),
    'gW':  ('weather-classic', 'world.weather.dynamic', 'Weather fix Classic', 'launch', False,
            "The weather cycle picks from all 181 of the game's cycles instead of the region's sunny list."),
}


def groups(src):
    out, name, lines = {}, None, []
    for raw in src.splitlines():
        m = re.match(r'static const struct pline (\w+)\[\]', raw)
        if m:
            name, lines = m.group(1), []
            continue
        if name:
            for g in LINE.finditer(raw):
                lines.append((int(g.group(1), 16), int(g.group(2)), g.group(3).lower(), g.group(4).lower()))
            if raw.strip().startswith('};'):
                out[name], name = lines, None
    return out


def main():
    src = open(sys.argv[1]).read()
    table = groups(src)
    fixes = []
    for g, (fid, feature, label, apply, default, desc) in PORT.items():
        lines = table.get(g)
        if not lines:
            sys.exit(f'group {g} not found in {sys.argv[1]}')
        fix = {'id': fid, 'feature': feature, 'label': label, 'description': desc, 'apply': apply,
               'default': default, 'patches': []}
        for rva, n, orig, new in lines:
            if len(orig) != 2 * n or len(new) != 2 * n:
                sys.exit(f'{g}: line {rva:#x} length mismatch')
            if set(orig) == {'0'} and n >= 32:          # a code cave: VI-Patch's own fixed address
                fix.setdefault('memory', []).append({'name': f'cave_{rva:x}', 'kind': 'code', 'size': n,
                                                     'at': f'{rva:#x}', 'init': new})
            else:
                fix['patches'].append({'rva': f'{rva:#x}', 'orig': orig, 'new': new})
        fixes.append(fix)
    manifest = {
        'standard': 1, 'id': 'vi-patch', 'name': 'VI-Patch', 'short': 'VI-Patch', 'author': 'ZiZc3', 'license': 'GPL-3.0',
        'version': sys.argv[3] if len(sys.argv) > 3 else 'main',
        'credits': "ZiZc3 and the researchers VI-Patch credits; used under GPL-3.0 with credit by ZiZc3's "
                   "permission (https://github.com/ZiZc3/VI-Patch/issues/156)",
        'builds': ['01.002.001'], 'fixes': fixes,
    }
    with open(sys.argv[2], 'w') as f:
        json.dump(manifest, f, indent=2)
        f.write('\n')


if __name__ == '__main__':
    main()
