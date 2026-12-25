# Amalgam Mod Manager: plugin standard (draft 0.1)

GTA VI only (01.002.001 and 01.003.001). One host payload owns the game process; every mod is a plugin that **declares** what it
changes. The host checks the declarations against each other and against the game, places them in memory, applies
them, and builds the settings page from them. No plugin writes game memory on its own.

## 1. Terms

| Term | Meaning |
| --- | --- |
| **Host** | The resident manager payload. The only process that attaches to the game. |
| **Plugin** | A package from one author: a manifest plus optional code. Provides one or more fixes. |
| **Fix** | One independently switchable unit (e.g. HSgod's dynamic weather). Enabled, disabled and applied on its own. |
| **Feature** | What a fix does, as a shared ID (e.g. `world.weather.dynamic`). Fixes with the same feature are alternatives. |
| **Game build** | The exact eboot, identified by a fingerprint: stock bytes at code sites no fix touches (`registry/builds.json`). Every plugin names the builds it supports. |

## 2. Plugin package

A plugin is a folder in `/data/amalgam/plugins/<plugin-id>/`:

```
manifest.json      required: identity, fixes, settings
code.bin           optional: position-independent code for code fixes (section 5)
service.elf        optional: a helper process, e.g. a frame generator (section 6)
```

A plugin that ships as a single ELF can carry the same manifest in an ELF section named `.amalgam.manifest`. The
host reads it from the file without running it.

```json
{
  "standard": 1,
  "id": "hsgod.unlocker",
  "name": "GTA VI FPS Unlocker",
  "author": "HSgod",
  "license": "GPL-3.0",
  "version": "1.32",
  "builds": ["01.002.001:9f3c…"],
  "fixes": [ … ]
}
```

## 3. Fixes and feature grouping

```json
{
  "id": "weather",
  "feature": "world.weather.dynamic",
  "label": "Dynamic weather",
  "description": "Skips the broken calendar forecast; the cycle picks from all 181 weather cycles.",
  "apply": "launch",
  "default": false,
  "patches": [ { "rva": "0x53bb0f0", "orig": "554157", "new": "31c0c3" } ],
  "requires": [], "excludes": []
}
```

- **Feature IDs** come from a shared registry (`features.json`, maintained with the standard): `world.weather.dynamic`,
  `postfx.no_vignette`, `postfx.no_dark_edges`, `postfx.no_dof`, `postfx.no_lens_flare`, `boot.skip_intro`,
  `system.close_fix`, `timing.fps_cap`, `display.hdmi_120`, `render.scale`, `framegen`, … A new feature is a
  registry addition, so two authors' versions of the same thing land in the same group.
- **One fix per feature is active.** The settings page shows each feature once, with a choice of provider
  (e.g. Weather: Off / HSgod / VI-Patch Classic) plus that provider's own settings.
- **`apply`** says when the fix may change state: `live` (safe on a running game; one-byte or same-length
  instruction edits), `paused` (the game is stopped for the write), or `launch` (only while the game is starting).
- **`requires` / `excludes`** name other features (e.g. `framegen` requires `display.hdmi_120` or the 60 Hz path).

### 3.1 One fix, several game builds

Addresses move between game versions, so a fix can carry its bytes per build:

```json
"patches": [ { "rva": "0x65742c0", "orig": "488d9d54feffff", "new": "31dbe949040000" } ],
"builds": { "01.003.001": { "patches": [ { "rva": "0x64884e0", "orig": "488d9d54feffff", "new": "31dbe949040000" } ] } }
```

An entry replaces the fix's own `patches`, `memory` and `claims` (and its `service`, when the entry has one). The fix's own
bytes count for the first build in the plugin's `builds`; for any other build without an entry the fix is not offered.
The same goes for a fix without `builds`. An entry may carry its own `default` (say, off until the fix was tested there). A saved choice for a fix the running game
version doesn't have is kept, and the feature stays off there.

A build in `registry/builds.json` says with `"pool": true` that the host may map its extra code memory there.

## 4. Memory coordination

Every patch and every byte of borrowed memory is declared, so the host can prove there is no overlap before writing.

**4.1 Patch sites.** Each patch lists its RVA, original bytes and new bytes. The host rejects a set of enabled fixes
when two fixes touch overlapping bytes, unless they belong to the same feature (then only one can be active anyway).
At apply time every site must hold `orig` (to switch on) or `new` (to switch off); anything else is left alone and
reported with the plugin's name.

**4.2 Regions instead of fixed caves.** A fix asks for memory by size and kind, never by address:

```json
"memory": [ { "name": "consts", "kind": "rodata", "size": 64, "align": 16 },
            { "name": "state",  "kind": "data",   "size": 256 },
            { "name": "hook",   "kind": "code",   "size": 512 } ]
```

The host keeps a **reservation table** of the free regions it knows in each game build (`registry/builds.json`:
text slack, RELRO slack, bss slack) and hands out slices, first fit. Running out of space is a clear refusal before
anything is written. Memory may carry contents (`init`, hex with placeholders); the host writes it before the patches
that jump into it.

**Pinned memory (legacy ports).** A ported mod whose code was written for a fixed address keeps it with `"at"`. The
host accepts a pin only inside the build's free regions of the same kind, and reserves it before placing anything
else, so a pinned cave and an allocated block can never overlap.

**Placeholders** in `new` and `init` are resolved once every address is known:

| Placeholder | Bytes |
| --- | --- |
| `{rel32:T}` | `T - (field + 4)`: a jmp/call target or a RIP displacement that ends its instruction |
| `{rel32:T,+N}` | the same when N more bytes (an immediate) follow the displacement |
| `{abs64:T}` | the absolute address of `T` |
| `{u8:S}`, `{u32:S}` | the current value of this fix's setting `S` |

`T` is `<memory>[+offset]` of the same fix, or `game+0x<rva>`.

**Claims (service-written bytes).** A service plugin (section 6) writes bytes the host can't know in advance: code
with addresses, pool sizes, an import-slot hook. It declares them as `claims`:

```json
"claims": [ { "rva": "0x852213b", "orig": "e8d070a400", "what": "flip call (frame-gen hook)" },
            { "rva": "0x9aa87f0", "len": 6400, "what": ".eh_frame tail: frame-gen code", "protect": "rwx" },
            { "rva": "0xe3be220", "len": 4, "what": "target frame time" } ]
```

The host reserves every claim like a patch: other fixes and allocations can't overlap it, and a conflict names both
fixes. Claims with `orig` must hold those stock bytes at launch, or the service is not started. The host never writes
a claim; the service does. Claims may lie outside the free regions (game variables, import slots), and a fix's own
ranges may overlap each other.

**4.3 Shared hooks.** A hook point (a function entry, an import slot, a call site) has exactly one owner: the host.
A fix asks for a callback:

```json
"hooks": [ { "point": "videoout.flip", "entry": "on_flip", "order": 50 } ]
```

The host installs one trampoline per point and calls the registered entries in `order`. The registry of hook points
(`hooks.json`) names the game location for each build: `videoout.flip` (today's `0x852213b`), `videoout.open`
(the import slot HSgod and gk both replace), `settings.build` (the Settings tab builder), `text.lookup`, …

**4.4 Claims page (interop).** The host writes a table of every range it placed into one known game page, tagged
with a magic value. Tools outside the manager that adopt the standard check it before writing; tools that don't are
detected by the byte checks in 4.1.

## 5. Code fixes

`code.bin` is position-independent x86-64 with a relocation table. The host loads it into a `code` allocation,
resolves relocations to its allocations, settings slots and game addresses, then installs the hooks. The host
provides a small versioned API through a table pointer passed to every entry: game base, setting slots, log ring,
and selected game functions from the hook registry.

## 6. Service plugins

Some mods need a process of their own (frame generation, a web server). A fix names it with
`"service": {"elf": "<file in the plugin folder>", "source": "<url>"}` and declares every byte it writes as claims
(4.2). The host checks the claims, applies the fix's other patches, then starts the service with its allocations,
settings (`"deliver": {"service": "<key>"}`) and the game's PID; the service may write only what it claimed. Frame
generation is the first case: `amalgam/framegen` and `lpz-framegen/framegen` are two providers of `framegen`.

## 7. Settings: generated, never hand-built

Each fix declares its settings; the host builds the Graphics tab, the web UI and the overlay menu from them.

```json
"settings": [
  { "id": "target", "label": "Target", "type": "choice", "values": [30, 40], "names": ["30 → 60", "40 → 80"],
    "default": 40, "apply": "live", "deliver": { "slot": "state+0" } },
  { "id": "sharp", "label": "Sharpness", "type": "range", "min": 0, "max": 6, "default": 4, "apply": "live",
    "deliver": { "slot": "state+4" } }
]
```

`deliver` says how a value reaches the fix: written as a u32 into one of its memory slots (`"slot": "state+4"`),
substituted into its patch bytes (`{u32:target}`), or sent to its service process. The user's choices live in
`/data/amalgam/settings.json`:

```json
{ "select": { "world.weather.dynamic": "vicetuner/weather", "postfx.no_dof": "off" },
  "values": { "amalgam/framegen/target": 30 } }
```

A feature with no entry uses the first provider marked `"default": true`, or stays off. Settings-tab rules learned in
Amalgam (sort numbers >= 983, 0-based sliders) live in the host, not in plugins.

## 8. Lifecycle

1. **Before launch:** load manifests, keep only fixes whose `builds` match, resolve features (one provider each),
   check requires/excludes, lay out memory, check patch overlaps. Any error: show it, change nothing.
2. **Launch:** stop the game once, apply all `launch` fixes as one transaction (verify each write; roll back
   everything on a failure), install hooks, resume.
3. **Running:** toggle `live` and `paused` fixes on request; push live setting values.
4. **Close:** services stop; the host re-arms for the next launch.

## 9. Porting and testing

| Source | Licence | Port as |
| --- | --- | --- |
| Amalgam / gk / LPZ Framegen | GPL-3.0 | first plugins: visual fixes, timing, 120 Hz, settings tab host code, frame-gen service |
| HSgod GTA VI FPS Unlocker | GPL-3.0 | timing, resolution, close fix, weather, 120 Hz, graphics tweaks |
| VI-Patch (ZiZc3) | GPL-3.0 by permission (#156) | visual fixes, skip intro, its other patches |
| ps5-mvfg | GPL-3.0 | its own patches (credited per author) |
| True-GTA | GPL-3.0 | gameplay patches |
| ViceTuner, Eizovoid, OpenLeonidaLoader, vice-mod-menu | none stated | only with the author's permission |

Every ported fix gets: an offline check against the stock eboot (orig bytes, overlaps, layout), then a console
test of switching it on and off on its own and together with the other providers' fixes.

## 10. Open research

- Fresh executable memory inside the game (kernel-assisted mapping) would remove the free-region limit in 4.2.
- Trampoline cost on per-frame hooks (`videoout.flip`) must stay negligible.
- Whether `live` toggles of multi-site fixes need the game paused (Amalgam pauses for dark edges today).
