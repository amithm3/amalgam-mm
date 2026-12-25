#!/bin/sh
# Offline tests. Set AMM_IMAGE to a GTA VI 01.002.001 memory image (indexed by RVA) to also run the image checks.
set -u
cd "$(dirname "$0")/.."
B=bin/ammcheck; T=$(mktemp -d); pass=0; fail=0
trap 'rm -rf "$T"' EXIT

expect() {   # expect <name> <exit code> <text that must appear> -- args...
  name=$1 code=$2 text=$3; shift 4
  out=$("$B" "$@" 2>&1); rc=$?
  if [ "$rc" -eq "$code" ] && printf '%s' "$out" | grep -qF -- "$text"; then pass=$((pass+1)); echo "ok   $name"
  else fail=$((fail+1)); echo "FAIL $name (exit $rc, wanted $code and \"$text\")"; printf '%s\n' "$out" | sed 's/^/     /'; fi
}
both() { mkdir -p "$T/$1"; cp -R plugins/* "$T/$1/"; cp -R "tests/fixtures/$1/"* "$T/$1/"; }

expect "loads the ported plugins" 0 "vi-patch" --
expect "weather groups five providers, ViceTuner's by default" 0 "amalgam/weather  lpz-framegen/weather  vi-patch/weather  vi-patch/weather-classic *vicetuner/weather" --
expect "frame generation: Amalgam, LPZ, ps5-mvfg and ViceTuner as alternatives, off by default" 0 "framegen                  amalgam/framegen  lpz-framegen/framegen  ps5-mvfg/framegen  vicetuner/framegen   (off)" --
expect "service plugins show their claims" 0 "service amalgam-engine.elf (not installed), 37 claims" -- -s tests/select-gk-all.json
expect "one default per feature (vignette: first default wins)" 0 "amalgam/no-vignette  lpz-framegen/no-vignette *vi-patch/no-vignette" --
both alloc
expect "allocator places requested memory in the free rodata region" 0 "consts rodata 32 B at 0xa3efcb0" -- -p "$T/alloc"
expect "learned unsafe memory is skipped by the allocator" 0 "consts rodata 32 B at 0xa3efcd0" -- -p "$T/alloc" --avoid 0xa3efcb0-0xa3efcd0
expect "VI-Patch caves are placed by the manager (first fit in the code region)" 0 "cave_8f6a400 code 506 B at 0x8f6b" -- -s tests/select-vi-weather.json
expect "feature off" 0 "world.weather.dynamic" -- -s tests/select-weather-off.json
expect "a big loadout (gk FG + No clothing + Mandy + Freecam) does NOT fit in the game's own slack" 1 "doesn't fit" -- -b 01.002.001 -s tests/select-big-loadout.json
expect "the big loadout fits once the host adds an extra RWX region (caves overflow into it)" 0 "at 0x2000" -- -b 01.002.001 -s tests/select-big-loadout.json --extra 0x20000000-0x20020000
both conflict
expect "overlap between features is refused, naming both" 1 "conflict: vi-patch/no-vignette (No vignette) and test-conflict/bloom" -- -p "$T/conflict"
both claimconflict
expect "memory inside a frame generator's claim is refused" 1 "conflict: test-claim/cave (Cave in the frame-gen area) and amalgam/framegen" -- -p "$T/claimconflict" -s tests/select-gk-all.json
both badfeature
expect "unknown feature ID is refused" 1 "is not in registry/features.json" -- -p "$T/badfeature"
expect "selection of a missing fix is refused" 1 "no such installed fix" -- -s tests/select-missing.json
expect "a value for a missing setting is refused" 1 "no such setting" -- -s tests/select-badvalue.json
expect "unknown build is refused" 1 "is not in registry/builds.json" -- -b 9.99
# GTA VI 01.003.001: Amalgam, the Mods tab and the VI-Patch and ViceTuner fixes that need no code memory
expect "01.003.001: Amalgam and the Mods tab are laid out for it" 0 "amalgam-mm/settings-tab: 0 patches" -- -b 01.003.001
expect "01.003.001: plugins without its addresses are listed as unsupported" 0 "[does not support this build]" -- -b 01.003.001
expect "01.003.001: Amalgam's own engine build and claims" 0 "service amalgam-engine-01.003.001.elf (not installed), 37 claims" -- -b 01.003.001 -s tests/select-gk-all.json
expect "a choice made for another game version leaves the feature off" 0 "world.weather.dynamic     amalgam/weather  vi-patch/weather-classic  vicetuner/weather   (off)" -- -b 01.003.001 -s tests/select-vi-weather.json
expect "schema lists providers per feature" 0 "\"feature\":\"world.weather.dynamic\"" -- --schema

if [ -n "${AMM_IMAGE:-}" ]; then
  expect "identical patches from two fixes are shared, not a conflict" 0 "every active fix verified" -- -i "$AMM_IMAGE" -s tests/select-bloom-flare.json --apply
  expect "VI-Patch caves move around gk's frame-generation area" 0 "every active fix verified" -- -i "$AMM_IMAGE" -s tests/select-gk-vi-caves.json --apply
  expect "VI-Patch caves move around ps5-mvfg's areas" 0 "every active fix verified" -- -i "$AMM_IMAGE" -s tests/select-mvfg-vi-caves.json --apply
  expect "image: build detected from the fingerprint" 0 "detected from the image" -- -i "$AMM_IMAGE"
  expect "image: default set is stock and applies, verifies, reverts" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE" --apply
  expect "image: Amalgam's dark edges (game constants) apply" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE" --apply -s tests/select-amalgam-edges.json
  expect "image: VI-Patch's cave weather applies" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE" --apply -s tests/select-vi-weather.json
  expect "image: every VI-Patch fix applies" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE" --apply -s tests/select-all-vi.json
  expect "image: gk's frame-gen claims are stock and its fixes apply" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE" --apply -s tests/select-gk-all.json
  expect "image: LPZ's frame-gen claims are stock and its fixes apply" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE" --apply -s tests/select-lpz-all.json
  expect "image: an inactive fix's on-bytes are recognised (live off)" 0 "vi-patch/no-vignette: applied" -- -i "$AMM_IMAGE" -s tests/select-live-off.json --state-of vi-patch/no-vignette
  # every fix of every plugin, alone (with the defaults around it): stock bytes match, applies, verifies, reverts
  for m in plugins/*/manifest.json; do
    pid=$(python3 -c "import json,sys;print(json.load(open(sys.argv[1]))['id'])" "$m")
    for pair in $(python3 -c "import json,sys;[print(f['feature']+'='+f['id']) for f in json.load(open(sys.argv[1]))['fixes'] if not f.get('service')]" "$m"); do
      printf '{"select":{"%s":"%s/%s"}}' "${pair%%=*}" "$pid" "${pair#*=}" > "$T/one.json"
      far=$(python3 -c "import json,sys;f=[x for x in json.load(open(sys.argv[1]))['fixes'] if x['id']==sys.argv[2]][0];print(1 if any(m.get('far') for m in f.get('memory',[])) else 0)" "$m" "${pair#*=}")
      if [ "$far" = 1 ]; then   # a position-independent cave lives in host-mapped module memory; the file image has no such page, so lay it out (apply is tested on the console)
        expect "image: $pid/${pair#*=} lays out (far cave in module memory)" 0 "fc_pic code" -- -i "$AMM_IMAGE" -s "$T/one.json" --extra 0x800100000-0x800110000
      else
        expect "image: $pid/${pair#*=} applies and reverts" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE" -s "$T/one.json" --apply
      fi
    done
  done
  printf '{"select":{"framegen":"lpz-framegen/framegen"}}' > "$T/lpz-close.json"
  expect "LPZ frame gen refuses another close fix (LPZ applies its own)" 1 "cannot run together with system.close_fix" -- -s "$T/lpz-close.json"
  both badorig
  expect "image: wrong stock bytes are refused before writing" 1 "neither stock nor this fix" -- -p "$T/badorig" -i "$AMM_IMAGE" --apply
else
  echo "skip image tests (set AMM_IMAGE)"
fi
# AMM_IMAGE_3: the same for a 01.003.001 image
if [ -n "${AMM_IMAGE_3:-}" ]; then
  expect "01.003.001 image: build detected from the fingerprint" 0 "build 01.003.001" -- -i "$AMM_IMAGE_3"
  expect "01.003.001 image: frame-gen claims are stock and Amalgam's fixes apply" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE_3" --apply -s tests/select-gk-all.json
  expect "01.003.001 image: everything that can be on together, with frame generation" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE_3" --apply -s tests/select-all-3.json
  for pid in amalgam vi-patch vicetuner; do
  for pair in $(python3 -c "import json,sys;[print(f['feature']+'='+f['id']) for f in json.load(open('plugins/'+sys.argv[1]+'/manifest.json'))['fixes'] if not f.get('service') and '01.003.001' in f.get('builds',{})]" $pid); do
    printf '{"select":{"%s":"%s/%s"}}' "${pair%%=*}" "$pid" "${pair#*=}" > "$T/one.json"
    expect "01.003.001 image: $pid/${pair#*=} applies and reverts" 0 "every active fix verified" -- -i "$AMM_IMAGE_3" -s "$T/one.json" --apply
    expect "01.003.001 image: $pid/${pair#*=} is on when chosen" 0 "$pid/${pair#*=}" -- -i "$AMM_IMAGE_3" -s "$T/one.json" --apply
  done; done
else
  echo "skip 01.003.001 image tests (set AMM_IMAGE_3)"
fi
echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]
