# cover_diff.py <good log> <bad log> (2026-12-04): the "cov <s> <frame> <addr> ..." lines a NATIV_COVER=1 build logs (each game
# function the first time it runs, stubs.c wiiu_cover_scan) from two runs -- one where the game does a thing (Cemu: Kratos digs
# his blades in and slides down the cave wall) and one where it doesn't (the console) -- and the functions only the first ran,
# with the second and frame they first ran at, in that order: the latest ones are what the action itself reached.
import re, sys

def load(path):
    first = {}
    for line in open(path, encoding="latin-1"):
        m = re.search(r"\bcov (\d+) (\d+)((?: [0-9a-f]{8})+)", line)
        if not m: continue
        s, f = int(m.group(1)), int(m.group(2))
        for a in m.group(3).split():
            first.setdefault(int(a, 16), (s, f))
    return first

good, bad = load(sys.argv[1]), load(sys.argv[2])
print(f"good run: {len(good)} functions; bad run: {len(bad)}")
only = sorted((v, a) for a, v in good.items() if a not in bad)
print(f"{len(only)} functions ran only in the good run (second, frame, address):")
for (s, f), a in only: print(f"  {s:5d} s  frame {f:6d}  {a:08x}")
miss = sorted((v, a) for a, v in bad.items() if a not in good)
print(f"{len(miss)} functions ran only in the bad run (first 60):")
for (s, f), a in miss[:60]: print(f"  {s:5d} s  frame {f:6d}  {a:08x}")
