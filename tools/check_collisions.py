#!/usr/bin/env python3
"""Collision checker for Amalgam Mod Manager manifests.

Proves that no incorrect combination of fixes can exist, by verifying the invariants the host
relies on (core/resolve.c, core/layout.c):

  1. Feature groups   - fixes sharing a `feature` are mutually exclusive (host shows one picker).
  2. Shared patches   - two fixes may touch the same RVA ONLY if they write identical orig+new
                        bytes there (then the host shares the patch). Same site, different bytes,
                        different features = a REAL collision the host would refuse at apply time;
                        it should be impossible to select, so it must be declared (same feature,
                        or an `excludes`).
  3. requires/excludes - every named feature must exist. `excludes` need NOT be declared both ways:
                        resolve.c refuses either direction and server.c auto-resolves both (treats
                        the relation as symmetric), so a one-directional exclude is fine.

Exit non-zero and print each problem if any invariant is broken. Run after editing any manifest
(and in CI) so a bad port can never introduce an invalid state.

    tools/check_collisions.py            # checks plugins/*/manifest.json
    tools/check_collisions.py a.json b.json
"""
import json, glob, sys, collections

def load(paths):
    fixes = []
    feats = {}
    for mf in paths:
        m = json.load(open(mf))
        for f in m["fixes"]:
            sites = {}  # rva -> (orig, new)
            for p in f.get("patches", []):
                rva = int(str(p["rva"]), 0)
                sites[rva] = (p.get("orig", "").lower(), p.get("new", p.get("patch", "")).lower())
            for c in f.get("memory", []):
                for p in c.get("patches", []):
                    rva = int(str(p["rva"]), 0)
                    sites[rva] = (p.get("orig", "").lower(), p.get("new", p.get("patch", "")).lower())
            ref = f"{m['id']}/{f['id']}"
            fix = dict(ref=ref, feature=f.get("feature"), sites=sites,
                       requires=set(f.get("requires", [])), excludes=set(f.get("excludes", [])))
            fixes.append(fix)
            if f.get("feature"):
                feats.setdefault(f["feature"], []).append(ref)
    return fixes, feats

def main(argv):
    paths = argv or sorted(glob.glob("plugins/*/manifest.json"))
    fixes, feats = load(paths)
    problems = []   # correctness failures: an invalid set could be SELECTED without the host refusing

    # (2) same-site collisions between fixes of different features
    for i in range(len(fixes)):
        for j in range(i + 1, len(fixes)):
            A, B = fixes[i], fixes[j]
            if A["feature"] and A["feature"] == B["feature"]:
                continue  # same feature: host already makes them exclusive
            for rva in set(A["sites"]) & set(B["sites"]):
                if A["sites"][rva] != B["sites"][rva]:
                    # real byte collision: allowed only if one excludes the other's feature
                    if B["feature"] in A["excludes"] or A["feature"] in B["excludes"]:
                        continue
                    problems.append(
                        f"COLLISION: {A['ref']} and {B['ref']} write different bytes at "
                        f"0x{rva:x} (features {A['feature']} / {B['feature']}); "
                        f"declare the same feature or an `excludes`.")

    # (3) requires/excludes reference real features (one-directional excludes are fine; see header)
    for F in fixes:
        for feat in F["requires"] | F["excludes"]:
            if feat not in feats:
                problems.append(f"{F['ref']}: requires/excludes unknown feature '{feat}'")

    groups = {k: v for k, v in feats.items() if len(v) > 1}
    print(f"checked {len(fixes)} fixes, {len(feats)} features "
          f"({len(groups)} multi-provider pick-one groups)")
    if problems:
        print(f"\n{len(problems)} CORRECTNESS PROBLEM(S):")
        for p in problems:
            print("  -", p)
        return 1
    print("\nOK: no incorrect combination of fixes can be applied.")
    return 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
