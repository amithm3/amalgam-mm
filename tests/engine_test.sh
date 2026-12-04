#!/bin/sh
# Containers: parking, restoring and recovery of the engines' files, against a scratch /data.
set -u
cd "$(dirname "$0")/.."
R=$(mktemp -d); pass=0; fail=0
trap 'rm -rf "$R"' EXIT
ok() { if eval "$2"; then pass=$((pass+1)); echo "ok   $1"; else fail=$((fail+1)); echo "FAIL $1"; fi; }
cat > "$R/t.c" <<'C'
#include <stdio.h>
#include <stdlib.h>
int engine_test_park(int e); int engine_test_unpark(int e); int engine_test_cfg(int e, int on);
void engine_recover(void);
const unsigned char amalgam_engine_elf[1], amalgam_engine_elf_end[1], lpz_engine_elf[1], lpz_engine_elf_end[1];
int main(int c, char **v) {
  int e = atoi(v[2]);
  if (v[1][0] == 'p') printf("%d\n", engine_test_park(e));
  if (v[1][0] == 'u') printf("%d\n", engine_test_unpark(e));
  if (v[1][0] == 'c') printf("%d\n", engine_test_cfg(e, 1));
  if (v[1][0] == 'r') engine_recover();
  return 0;
}
C
cc -std=c11 -D_DEFAULT_SOURCE -D_DARWIN_C_SOURCE -DENGINE_TEST "-DDATA_ROOT=\"$R\"" -Wall -Werror -o "$R/t" "$R/t.c" host/ps5/engine.c core/json.c 2>&1 | head
D="$R/data"; mkdir -p "$D/lpz" "$D/ps5-fg-hudalways/x" "$D/ps5-lsfg" "$D/user/patches/xml_prospero" "$D/amalgam-mm/plugins"
echo mine > "$D/lpz/config.txt"; echo pack > "$D/lpz/lossless.pack"; echo dll > "$D/ps5-lsfg/Lossless.dll"
echo f > "$D/ps5-fg-hudalways/x/f"; touch "$D/ps5-fg-patch-gpumem"; echo xml > "$D/user/patches/xml_prospero/PPSA38500.xml"
# ps5-mvfg (engine 2)
n=$("$R/t" p 2)
ok "mvfg: its flags, folders and the PS Patch System file are parked" '[ "$n" = 3 ] && [ ! -e "$D/ps5-fg-hudalways" ] && [ ! -e "$D/ps5-fg-patch-gpumem" ] && [ ! -e "$D/user/patches/xml_prospero/PPSA38500.xml" ]'
ok "mvfg: Lossless.dll and other mods' files untouched" '[ -f "$D/ps5-lsfg/Lossless.dll" ] && [ -f "$D/lpz/config.txt" ]'
"$R/t" c 2 >/dev/null
ok "mvfg: the manager's flags written, extras off" '[ -e "$D/ps5-fg-lsfg" ] && [ -e "$D/ps5-fg-patch-closefix-off" ] && [ ! -e "$D/ps5-fg-patch-noblur" ]'
touch "$D/ps5-fg-worker-log"
"$R/t" u 2 >/dev/null
ok "mvfg: stopped -> what it wrote is in run/, the standalone files are back exactly" '[ -e "$D/amalgam-mm/plugins/ps5-mvfg/run/ps5-fg-worker-log" ] && [ -f "$D/ps5-fg-hudalways/x/f" ] && [ -e "$D/ps5-fg-patch-gpumem" ] && [ "$(cat "$D/user/patches/xml_prospero/PPSA38500.xml")" = xml ] && [ ! -e "$D/ps5-fg-lsfg" ]'
# LPZ (engine 1): /data/lpz except the packs
n=$("$R/t" p 1)
ok "lpz: its config is parked, the packs stay" '[ "$n" = 1 ] && [ ! -e "$D/lpz/config.txt" ] && [ -f "$D/lpz/lossless.pack" ]'
"$R/t" c 1 >/dev/null
ok "lpz: a fresh config with only the manager's keys" 'grep -q "^gfx_leve=0" "$D/lpz/config.txt" && ! grep -q mine "$D/lpz/config.txt"'
# crash: host gone while parked -> recovery puts them back
"$R/t" r 0 >/dev/null
ok "recovery after a crash: the user's config is back" '[ "$(cat "$D/lpz/config.txt")" = mine ] && [ -e "$D/amalgam-mm/plugins/lpz-framegen/run/config.txt" ]'
echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]
