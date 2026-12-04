#!/bin/sh
# API tests: ammserve over scratch copies, driven like the UI drives it.
set -u
cd "$(dirname "$0")/.."
T=$(mktemp -d); PORT=$((20000 + $$ % 20000)); pass=0; fail=0
cp -R plugins "$T/plugins"
bin/ammserve -p "$T/plugins" -s "$T/settings.json" -P $PORT >/dev/null 2>&1 & PID=$!
trap 'kill $PID 2>/dev/null; rm -rf "$T"' EXIT
for i in 1 2 3 4 5 6 7 8 9 10; do curl -s -o /dev/null "http://127.0.0.1:$PORT/api/state" && break; sleep 0.2; done

req() { # req <method> <path> [body|@file] -> prints "<code> <body>"
  if [ "$1" = GET ]; then curl -s -w '\n%{http_code}' "http://127.0.0.1:$PORT$2"
  else curl -s -w '\n%{http_code}' -X POST -H 'Content-Type: application/json' --data-binary "$3" "http://127.0.0.1:$PORT$2"; fi
}
check() { # check <name> <expected code> <python expression on j (reply JSON)> -- request...
  name=$1 code=$2 expr=$3; shift 4
  out=$(req "$@"); got=$(printf '%s' "$out" | tail -n1); body=$(printf '%s' "$out" | sed '$d')
  ok=$(printf '%s' "$body" | python3 -c "import json,sys
j=json.load(sys.stdin)
S=j.get('state') or {}
F={f['id']:f for f in S.get('features',[])}
P={p['id']:p for p in S.get('plugins',[])}
print(bool($expr))" 2>/dev/null)
  if [ "$got" = "$code" ] && [ "$ok" = True ]; then pass=$((pass+1)); echo "ok   $name"
  else fail=$((fail+1)); echo "FAIL $name (HTTP $got, check=$ok)"; printf '%s\n' "$body" | cut -c1-300 | sed 's/^/     /'; fi
}

check "state: seven plugins, weather has five providers" 200 "len(P)==7 and len(F['world.weather.dynamic']['providers'])==5 and len(F['framegen']['providers'])==3" -- GET /api/state
check "UI page is served" 200 "True" -- GET /api/state
curl -s "http://127.0.0.1:$PORT/" | grep -q "Amalgam Mod Manager" && { pass=$((pass+1)); echo "ok   UI page"; } || { fail=$((fail+1)); echo "FAIL UI page"; }
check "pick another weather provider" 200 "F['world.weather.dynamic']['active']=='vi-patch/weather-classic'" -- POST /api/select '{"feature":"world.weather.dynamic","ref":"vi-patch/weather-classic"}'
check "turn a feature off" 200 "F['boot.skip_intro']['active'] is None" -- POST /api/select '{"feature":"boot.skip_intro","ref":"off"}'
check "unknown provider is refused" 409 "'no such installed fix' in j['error']" -- POST /api/select '{"feature":"boot.skip_intro","ref":"nobody/x"}'
check "refused change leaves the old choice" 200 "F['boot.skip_intro']['active'] is None and F['world.weather.dynamic']['active']=='vi-patch/weather-classic'" -- GET /api/state
check "install a plugin" 200 "'test-good' in P and F['postfx.no_bloom']['active']=='test-good/bloom'" -- POST /api/install @tests/fixtures/good/manifest.json
check "change a setting" 200 "[s for s in F['postfx.no_bloom']['providers'][0]['settings'] if s['id']=='level'][0]['value']==4" -- POST /api/value '{"ref":"test-good/bloom/level","value":4}'
check "out-of-range setting is refused" 409 "'not an allowed value' in j['error']" -- POST /api/value '{"ref":"test-good/bloom/level","value":9}'
check "disable a plugin: its fixes go off" 200 "not P['test-good']['enabled'] and F['postfx.no_bloom']['active'] is None" -- POST /api/plugin '{"id":"test-good","enabled":false}'
check "enable it again: its choice comes back" 200 "P['test-good']['enabled'] and F['postfx.no_bloom']['active']=='test-good/bloom'" -- POST /api/plugin '{"id":"test-good","enabled":true}'
check "uninstall: plugin and its choices are gone" 200 "'test-good' not in P and F['postfx.no_bloom']['active'] is None" -- POST /api/uninstall '{"id":"test-good"}'
check "a conflicting plugin is not installed" 409 "'conflict' in j['error']" -- POST /api/install @tests/fixtures/conflict/test-conflict/manifest.json
check "after the refused install the library is unchanged" 200 "'test-conflict' not in P and len(P)==7 and not j['error']" -- GET /api/state
check "a broken manifest is refused" 409 "'not a plugin manifest' in j['error']" -- POST /api/install '{"id":"x"}'
check "sources keep https URLs only" 200 "j['sources']==['https://example.com/catalog.json']" -- POST /api/sources '{"sources":["https://example.com/catalog.json","http://insecure/x.json"]}'
check "frame-gen provider shows its service" 200 "[p for p in F['framegen']['providers'] if p['plugin']=='lpz-framegen'][0]['service']['elf']=='lpz-engine.elf'" -- GET /api/state
check "choosing LPZ frame gen turns off what it can't run with, and says so" 200 "F['framegen']['active']=='lpz-framegen/framegen' and F['system.close_fix']['active'] is None and 'turned off' in j['message']" -- POST /api/select '{"feature":"framegen","ref":"lpz-framegen/framegen"}'
check "disable VI-Patch: its features fall back or go off" 200 "F['postfx.no_vignette']['active'] is None and F['world.weather.dynamic']['active'] is None" -- POST /api/plugin '{"id":"vi-patch","enabled":false}'
echo "$pass passed, $fail failed"
[ "$fail" -eq 0 ]
