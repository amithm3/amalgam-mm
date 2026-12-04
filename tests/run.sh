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
expect "weather groups five providers, HSgod's by default" 0 "gk-lsfg/weather *hsgod-unlocker/weather  lpz-framegen/weather  vi-patch/weather  vi-patch/weather-classic" --
expect "frame generation: gk and LPZ as alternatives, off by default" 0 "framegen                  gk-lsfg/framegen  lpz-framegen/framegen   (off)" --
expect "service plugins show their claims" 0 "service gk-lsfg.elf (not installed), 35 claims" -- -s tests/select-gk-all.json
expect "one default per feature (vignette: first default wins)" 0 "amalgam/no-vignette  lpz-framegen/no-vignette *vi-patch/no-vignette" --
both alloc
expect "allocator places requested memory in the free rodata region" 0 "consts rodata 32 B at 0xa3ef400" -- -p "$T/alloc"
expect "learned unsafe memory is skipped by the allocator" 0 "consts rodata 32 B at 0xa3ef420" -- -p "$T/alloc" --avoid 0xa3ef400-0xa3ef420
expect "pinned cave kept at VI-Patch's address" 0 "cave_8f6a400 code 506 B at 0x8f6a400 (pinned)" -- -s tests/select-vi-weather.json
expect "feature off" 0 "world.weather.dynamic" -- -s tests/select-weather-off.json
both conflict
expect "overlap between features is refused, naming both" 1 "conflict: vi-patch/no-vignette (No vignette) and test-conflict/bloom" -- -p "$T/conflict"
both claimconflict
expect "memory inside a frame generator's claim is refused" 1 "conflict: test-claim/cave (Cave in the frame-gen area) and gk-lsfg/framegen" -- -p "$T/claimconflict" -s tests/select-gk-all.json
both badfeature
expect "unknown feature ID is refused" 1 "is not in registry/features.json" -- -p "$T/badfeature"
expect "selection of a missing fix is refused" 1 "no such installed fix" -- -s tests/select-missing.json
expect "a value for a missing setting is refused" 1 "no such setting" -- -s tests/select-badvalue.json
expect "unknown build is refused" 1 "is not in registry/builds.json" -- -b 9.99
expect "schema lists providers per feature" 0 "\"feature\":\"world.weather.dynamic\"" -- --schema

if [ -n "${AMM_IMAGE:-}" ]; then
  expect "image: build detected from the fingerprint" 0 "detected from the image" -- -i "$AMM_IMAGE"
  expect "image: default set is stock and applies, verifies, reverts" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE" --apply
  expect "image: Amalgam's dark edges (game constants) apply" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE" --apply -s tests/select-amalgam-edges.json
  expect "image: VI-Patch's cave weather applies" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE" --apply -s tests/select-vi-weather.json
  expect "image: every VI-Patch fix applies" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE" --apply -s tests/select-all-vi.json
  expect "image: gk's frame-gen claims are stock and its fixes apply" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE" --apply -s tests/select-gk-all.json
  expect "image: LPZ's frame-gen claims are stock and its fixes apply" 0 "revert: every active fix back to stock" -- -i "$AMM_IMAGE" --apply -s tests/select-lpz-all.json
  expect "image: an inactive fix's on-bytes are recognised (live off)" 0 "vi-patch/no-vignette: applied" -- -i "$AMM_IMAGE" -s tests/select-live-off.json --state-of vi-patch/no-vignette
  both badorig
  expect "image: wrong stock bytes are refused before writing" 1 "neither stock nor this fix" -- -p "$T/badorig" -i "$AMM_IMAGE" --apply
else
  echo "skip image tests (set AMM_IMAGE)"
fi
echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]
