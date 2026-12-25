# Engine → manifest extraction: make engines frame-gen ONLY

## 2026-12-07 — collision checker + ported 4 byte-patchable non-FG features

**Collision model is sound; added a verifier.** `tools/check_collisions.py` proves no invalid
loadout can be *applied*: (1) fixes sharing a `feature` are one-pick (UI), (2) two fixes may share
an RVA only if identical bytes, (3) requires/excludes name real features. Run after any manifest
edit. Asymmetric engine `excludes` advisory CLEARED: `host/server.c` `select_locked` now sweeps both
directions (turns off features the new provider excludes AND active features whose rule excludes the
new one), so `excludes` is effectively symmetric and the picker auto-resolves either way. Checker no
longer warns about one-directional excludes.

**Ported 4 of 5 requested byte-patchable features** (upstream tables, no eboot re-verify per user):
- vicetuner: **lod-lock** (graphics.lod_lock, 13 sites), **quality-lock** (graphics.quality_lock,
  23 sites), **sky-fix** (OverkillLabs3 anti-downgrade, 5 sites). Source: `vt_antidowngrade.c`.
  Pure RIP-rel disp32 retargets to existing game constants → no cave relocation.
- vi-patch: **no-criminal-profile** (game.no_criminal_profile). Via port_vipatch.py (added to MAP);
  26-byte pinned cave at 0x8f6aba0 + 3 patches, all orig bytes from patches.h.
- **sky-fix collided with amalgam/no-dark-edges** (different bytes, same 5 RVAs 0x64b7466..) — the
  checker caught it; sky-fix is a 3rd *provider* of `postfx.no_dark_edges`, not a new feature.
- **FOV NOT ported — genuinely needs-engine.** VI-Patch FOV writes the % into .bss `0xe7c7f80`,
  which the game itself resets; the resident payload rewrites it every second. A one-shot static
  write gets clobbered (same class as the ViceTuner 0xdc86700 dark-picture bug). Not a reliable
  static byte-patch.

Tests: 4 pre-existing failures (exact-address snapshot asserts, from session-start host/tests edits);
my edits took failures 6→4 (added none). Nothing committed.


**Goal:** Each frame-gen engine ELF should do *only* frame generation. Every non-FG tweak it
currently applies internally must instead come from a standardized manifest byte-patch (the
robust path: unlimited near-DirectMemory pool + standardized patches). This isolates frame-gen
so "FG + mod" crashes can be debugged with FG as the only engine-side variable.

## Key finding (catalog, 2026-12-07)
In the manifests, the **only** engine-backed feature per plugin is `framegen`. Every other feature
is ALREADY a pure manifest byte-patch or cave:
- vicetuner: framegen=ENGINE; fps-cap, render-scale, output-res, pro-rt-half, pro-taa2u,
  low-shadows-1/2/3, low-reflections, low-volumetrics, low-bvh, lod-scale, no-motion-blur,
  close-fix, weather — all patches.
- lpz-framegen: framegen=ENGINE; close-fix, weather, no-motion-blur, no-vignette, low-shadows,
  low-volumetrics — all patches.
- ps5-mvfg: framegen=ENGINE; fps-60, fps-full, fps-counter, no-motion-blur, fps-40, skip-intro,
  close-fix — all patches.
- amalgam: framegen=ENGINE; no-vignette, no-dark-edges, close-fix, weather, no-motion-blur,
  low-shadows, low-volumetrics, low-reflections, low-bvh — all patches.
- vi-patch: NO engine; 31 pure patch/cave fixes.

So extraction into the manifest is largely **done**. The open question the RE must answer:

## The real question
When Amalgam launches an engine ELF for `framegen`, does that engine *also* write non-FG game
patches internally (fps cap, render scale, weather, motion blur, …)? If yes → those duplicate or
fight the manifest patches = "features buried in the engine." The work is then to make each engine
apply ONLY its frame-gen hooks.

## Engines (engines/*.elf, fetched from upstream releases)
| engine | size | FG for | upstream |
|---|---|---|---|
| amalgam-engine.elf | 4.2 MB | gk-lsfg (Amalgam's own, runs LSFG) | amithm3/amalgam |
| vicetuner-engine.elf | 473 KB | ViceTuner | HSgod/ps5-fpsunlocker-gta6 |
| lpz-engine.elf | 4.9 MB | LPZ | Lilpez/LPZ-Framegen |
| mvfg-engine.elf | 23 MB | ps5-mvfg | Swordpdf/ps5-mvfg |

## Method (per engine)
1. Enumerate every game-memory write the engine performs (target RVA + bytes). PS5 engines patch
   the game via kernel copyin / ptrace; the target RVAs + replacement bytes live in the engine's
   code/data.
2. Cross-reference those RVAs against the plugin's manifest patch RVAs.
   - RVA present in manifest already → confirms it's extracted; must be DISABLED in the engine.
   - RVA NOT in manifest → genuinely buried; EXTRACT it into the manifest as a new patch.
3. Classify each engine write: frame-gen (keep in engine) vs non-FG tweak (move to manifest).
4. Determine the mechanism to make the engine FG-only: a config/flag the engine reads, or a
   byte-patch to the engine ELF that skips its non-FG writes.

## Findings
(filled in by the RE loop; newest first)

### *** FG-ONLY ENGINE BUILT (from source) *** (2026-12-07)
Rebuilt amalgam-engine from source as a **purely frame-gen engine** — staged at
`engines/amalgam-engine-fgonly.elf` (4226736 B, `v0.10.6-fgonly`, NOT committed, does not overwrite
the stock `amalgam-engine.elf`).
- **Source:** cloned `amithm3/amalgam` (HEAD ≈ v0.10.6). Build: ps5-payload-sdk v0.50 +
  Homebrew llvm@18 + the SDK's `prospero-lld`. `build_amalgam.sh` with `EXTRA_DIAG=-DGK_FG_ONLY`.
- **New compile flag `GK_FG_ONLY`** (my edits, in the cloned source only):
  - `source/boot3/main.c`: wrapped the non-FG launch applications (close_fix, weather, motion_blur,
    low_shadows/volumetric/reflections/bvh, `gk_qol_boot` = vignette/dof/dark-edges/lens-flare/intro,
    and the Settings Graphics tab) in `#ifndef GK_FG_ONLY`. KEPT all FG machinery: `build_res_fix`
    (TAA2U render-scale), DRS40, third-buffer hook, force120.
  - `source/auto/web.h`: `live_patches()` returns early under GK_FG_ONLY (no live visual toggles).
- **Verified:** the non-FG patch RVAs (close-fix/weather/motion-blur/low-*) are GONE (0 occurrences,
  were 1 each); build warns every non-FG fix table + `gk_qol_boot` are unused; FG RVAs
  (TAA2U 0x62eadc0, fps-cap 0x3f73e51/0x40d2be1) and FG strings all intact. Resolves the
  motion_blur polarity question entirely — the engine no longer touches motion blur.
- **Fully purged (no residual):** also guarded LIVE_GROUPS/cfg_want/status-loop in web.h under
  GK_FG_ONLY, so vignette/dof/dark-edges/lens-flare/intro byte-arrays are gone too. Verified ALL 14
  non-FG RVAs = 0 occurrences in the final ELF (close-fix/weather/motion-blur/low-* were 1→0;
  vignette/dof/dark-edges/lens-flare/intro were 2→0); FG RVAs (TAA2U/fps) survive. sha256
  c7a11541b06ebb93cd005c9d0fac1688cfdf0dd9547082b0ce229b392a857290.
- **To try it:** swap `engines/amalgam-engine.elf` → the fgonly build and rebuild amalgam-mm (the
  host embeds the engine via engine.S). Drop-in compatible with the existing `cfg_amalgam` gk.txt.
- **Radio:** NOT ported to manifest and CANNOT be — "Custom radio" is resident audio-streaming code
  in lpz-engine.elf (`build_stream`, `libSceVideoStreamingEngine_sys.sprx`), not a byte-patch. It
  inherently needs a resident engine; stays an engine feature.

### *** MAJOR: FG-only is ALREADY IMPLEMENTED in the dev working tree *** (2026-12-07)
`host/ps5/engine.c` already drives every engine frame-gen-only via a per-engine config writer, plus
namespace "parking" (`move_ns`/`restore_ns`) so an engine sees only the files the manager writes.
File header (line 4): *"driven through its own settings file so that it does frame generation only."*
- `cfg_amalgam` (gk/LSFG, `/data/lpz/gk.txt`, re-read live each second): writes ALL 23 gk.txt keys;
  every non-FG key = 0 (no_vignette, no_dof, no_dark_edges, no_lens_flare, skip_intro, low_shadows,
  low_volumetric, low_reflections, low_bvh, weather_fix, close_fix, game_menu) **except
  `motion_blur=1`**. FG keys from the fix's settings (target/drs_min/drs_max/sharp/fila=3/fps_counter/
  fg_combo=1/multi_session=1).
- `cfg_vicetuner` (`/data/vicetuner/config.txt`, read each launch): fps/fg + all extras 0
  (motion_blur=0, low_*=0, weather_fix=0, close_fix=0, pro_*=0, no_vignette=0).
- `cfg_lpz` (`/data/lpz/config.txt`, merges our keys into LPZ's own): frame_gen/res_pct/nitidez/
  motion_blur + gfx_leve=0, no_vignette=0, weather_fix=0.
- `cfg_mvfg` (flag files in /data, existence = on): only FG-related flags; non-FG patches explicitly
  off (`patch-fps-unlock/40/full`=0, `patch-closefix-off`=1, `keep-pssr`=1).
- **Implication:** the user's request ("make engines FG-only, strip extras to manifest") is DONE in
  dev — UNCOMMITTED. The v0.2.0 STABLE the user is playing on predates this and does NOT configure
  engines FG-only → that is why they saw the "full ViceTuner load." The dev `bin/amalgam-mm.elf` is
  the "new engine to try." No new engine ELF needed; engines stay upstream, driven FG-only by config.

### *** AUDIT COMPLETE — all four engines have a verified FG-only path *** (2026-12-07)
| engine | mechanism | non-FG tweaks | verdict |
|---|---|---|---|
| amalgam (gk/LSFG) | `gk.txt` all 23 keys | all 0 **except motion_blur=1** | FG-only ✓ (one caveat ↓) |
| vicetuner | `config.txt` | all extras 0 (motion_blur=0) | FG-only ✓ |
| lpz | `config.txt` merge | gfx_leve/no_vignette/weather_fix=0 (its only game-visual keys); motion_blur=0 | FG-only ✓ |
| ps5-mvfg | flag files + namespace parking | fps/close-fix explicitly off; weather/res/preset-taa parked-absent | FG-only ✓ |

- **No buried patches need NEW manifest extraction.** Every non-FG game patch each engine can apply
  already has a manifest equivalent, and each engine's FG-only config/flags force those off (or the
  namespace parking makes them absent). The manifest is the single source of truth for non-FG.
- **gk patch-table structure (RE'd):** flat table at va 0x2ce60, 16 entries × 0x30 bytes =
  `{rva(4), len(1), orig[], patch[]}`. motion-blur entries 0x2d010/0x2d040 patch game RVAs
  0x4067792/0x64bbf36 with `30 c0 90 90 90 90` (xor al,al;nop…) = zero the MB enable byte. No
  per-entry gate; the apply loop gates by config. Table base reached via a relocated/GOT pointer
  (no static lea/const xref), so the gate branch can't be pinned statically; ptrace is blocked (EPERM).
- **ONE residual (LOW severity): gk `motion_blur=1` polarity.** The key is named `motion_blur`
  (opposite polarity to the `no_*` keys), and LPZ+ViceTuner both use `0` as their off value, making
  gk's `1` the outlier. Could not resolve statically (indirect table access) and ptrace is blocked.
  **Severity is low:** the gk motion-blur patch is byte-identical/idempotent with the manifest
  `no-motion-blur` patch (same bytes, same site) → even if gk does strip blur it cannot cause a
  conflict or crash; worst case is motion blur always off when the gk engine runs (a purity nit, not
  a stability risk — does not affect the Phase1/Phase2 isolation goal).
  **Resolution plan (no guessing):** on the next dev-build test, read game RVA 0x4067792 via
  ps5debug PROC_READ — `30 c0…` = gk stripped blur (flip cfg_amalgam to motion_blur=0); `8a 80…`
  = blur present (motion_blur=1 is correct, leave as is). One read, no ptrace, no disturbance.
- **mvfg caveat (minor):** color-grade / lod-bias / sharpness are engine-only FG-output options
  (not in the ps5-mvfg manifest), applied only if the user sets them in the framegen fix's settings;
  all default off, so default mvfg FG is pure. Optional future extraction if pure-FG is wanted there.

### (superseded) Remaining = AUDIT the existing FG-only configs for completeness/correctness
1. **motion_blur semantics (FLAG):** `cfg_amalgam` sets `motion_blur=1`, `cfg_vicetuner` sets
   `motion_blur=0` — opposite values for the same-named key. Disassemble each engine's gk.txt/config.txt
   parser to learn what the value does (1 vs 0 = keep stock blur vs engine-applies-no-MB). One of them
   may still be applying motion-blur removal = a non-FG tweak NOT fully stripped. FG-only wants the
   engine to LEAVE motion blur to the manifest's no-motion-blur patch.
2. Audit `cfg_lpz` keys vs lpz-engine.elf's full config schema — any non-FG key it writes/ignores?
3. Audit `cfg_mvfg` flags vs mvfg-engine.elf's full flag set — any non-FG flag left on / missing-off?
4. Confirm each engine's config covers EVERY non-FG toggle the engine supports (unlisted key =
   engine default, which may be ON).

### vicetuner-engine.elf (473 KB) — in progress
- **Burial CONFIRMED.** 30/37 of the vicetuner manifest patch RVAs appear as address constants
  inside the engine binary, i.e. the engine applies these non-FG tweaks itself when it runs:
  fps-cap(4/4), render-scale(2/2), output-res(3/3), pro-rt-half(4/4), pro-taa2u(1/1),
  low-shadows-1/2/3, low-reflections, low-volumetrics, low-bvh, lod-scale, no-motion-blur(2/2),
  close-fix(1/1), weather(1/8 — only the 0x53bb0f0 calendar-skip; engine's cycle edit differs
  from the manifest's 7-patch version, re-check).
- Implication: running vicetuner-engine.elf for FG is NOT frame-gen-only; it reapplies the whole
  non-FG set, duplicating/fighting the manifest patches. This is the "full ViceTuner load."
- **CONFIG-GATED — no ELF surgery needed.** The engine reads `/data/vicetuner/config.txt`
  (`key=value`, served/saved via its own web UI `/api/config`). Every non-FG feature is a toggle;
  startup log enumerates them all:
  `fps, res_pct, hz(refresh_hz), out(output_res), mb(motion_blur), pro_hr(pro_highres),
   pro_rt(pro_rt_half), pro_taa(pro_taa2u), shad(low_shadows), refl(low_reflections),
   vol(low_volumetric), lod(lod_scale), bvh(low_bvh), base_hr(base_highres), close(close_fix),
   fg, lfc, weather_fix`.
- **FG-only config for ViceTuner:** `fg=1` + everything else 0/stock:
  `motion_blur=0, low_shadows=0, low_reflections=0, low_volumetric=0, low_bvh=0, lod_scale=0,
   close_fix=0, weather_fix=0, output_res=0, pro_highres=0, base_highres=0, pro_rt_half=0,
   pro_taa2u=0`. Keep `fps`/`res_pct` as whatever FG needs (FG interpolation is coupled to the
   fps cap + render scale; confirm whether those must stay engine-side or can be manifest patches
   the engine reads back). Extras all already exist as vicetuner manifest patches.
- **ACTION for ViceTuner:** make Amalgam write an FG-only `config.txt` when it launches
  vicetuner-engine for the `framegen` feature (verify where Amalgam writes/derives this config).
  No new ELF required. Verify weather's 7 "missing" RVAs are just a different cycle-edit impl.

## Plan / priorities (revised after config-gating discovery)
1. **amalgam-engine.elf (gk-lsfg)** — HIGHEST priority: it's the engine actually in the user's
   loadout. Determine if it, too, is config-gated or applies extras unconditionally. If unconditional,
   this is where a NEW FG-only ELF is genuinely needed (and amithm3 owns the source: github
   amithm3/amalgam, fetched prebuilt via Makefile ENGINE_URL v0.10.6). Produce an FG-only build/patch to try.
2. lpz-engine.elf, mvfg-engine.elf — check config-gated vs unconditional; same treatment.
3. vicetuner — config-only (above), no ELF.

## 2026-12-10 — Color grading ported engine-free (ViceTuner Timecycle hook)

**Result:** all 15 non-stock color-grade presets now port to the manifest as a new `postfx.color_grade`
feature (providers in `plugins/vicetuner/manifest.json`), with **no resident engine**. They coexist with
frame-gen, FOV, the Mods tab, and everything else (validated in `ammcheck`; collision checker green).

**Mechanism (same family as FOV — a game-driven cave).** ViceTuner's color grading is *not* a resident
write-loop: it is a 7-byte hook at RVA `0x64b3f68` (the PostFX cbuffer builder) that `call`s a cave which,
every frame, reads an override table and writes SET/MUL/ADD float overrides into the timecycle buffers at
`0xd799580` and `0xd79ac40` right before the GPU cbuffer load. The game drives it; the table is just data.
Source: upstream `src/vt/vt_timecycle.{c,h}` (`VT_TC_CAVE_BYTES`, `VT_TC_HOOK_*`, `vt_build_shm`).

**Port:**
- Cave (160 B) relocates into the safe near-code pool via `port_vipatch.make_placed` (3 templated refs:
  the table → `{rel32:shm}`, the timecycle buffer → `{rel32:game+0xd799580}`, the replayed global →
  `{rel32:game+0xa3e9fa8}`); hook becomes `e8 {rel32:cave} 90 90`.
- Override table (`vt_shm`: `{frame_count, enabled, count, entries[]}`, 8-byte entries) is generated per
  preset by a faithful Python port of `vt_build_shm` + `vt_sliders_from_preset` (preset color extras + the
  live-slider derivations), one provider per preset.
- **FPS-overlay tick removed.** The cave's only *write* to its own table was `inc qword [r10]` (frame_count,
  feeding ViceTuner's FPS overlay — a feature we don't port). Dropping that one instruction makes the table
  **read-only**, so it lives in the free **rodata** pool (`0xa3efcb0+`) instead of the contended writable
  bss pool — which is why color grade now coexists with the Mods tab. Safe to delete inline: every branch
  and its target sit after the deletion, so all relative displacements are unchanged.

**Tooling:** `make_placed` now treats `data`/`rodata` memory regions as cave-read tables — kept as raw bytes
and placed relocatably, not disassembled as code (previously it tried to disassemble every region and pinned
the fix). This is the reusable "a cave plus a table it reads" primitive.

**Layout (per preset, with Mods tab + FG on):** `cave code 157 B at 0x8f6b300; shm rodata 104–168 B at 0xa3efcc0`.
