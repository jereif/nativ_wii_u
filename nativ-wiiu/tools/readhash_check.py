# readhash_check.py <log> [file ...] (2026-12-04): checks the "rh <name> <offset> <length> <hash>" lines a NATIV_READHASH=1 run
# logs (io.c readhash_note) against the PC's copies of the game's files: each read's bytes hashed (FNV-1a 64) from the local
# file at the same offset. A guest fd ("ioN") is matched to the first given file whose bytes fit its reads; a FIOS path
# by its base name. Prints the reads that match no file -- data the console (or Cemu) got wrong.
import os, re, sys
from collections import defaultdict

def fnv(b):
    h = 0xcbf29ce484222325
    for x in b: h = ((h ^ x) * 0x100000001b3) & 0xffffffffffffffff
    return h

try:
    import numpy as np
    def fnv(b, _f=fnv):   # (the same, faster for big reads)
        return _f(b) if len(b) < 4096 else _fast(b)
    def _fast(b):
        h = 0xcbf29ce484222325
        for x in memoryview(b): h = ((h ^ x) * 0x100000001b3) & 0xffffffffffffffff
        return h
except ImportError: pass

log, files = sys.argv[1], sys.argv[2:]
reads = defaultdict(list)
pat = re.compile(r"\brh (\S+) (\d+) (\d+) ([0-9a-f]{16})")
for line in open(log, encoding="latin-1"):
    m = pat.search(line)
    if m: reads[m.group(1)].append((int(m.group(2)), int(m.group(3)), int(m.group(4), 16)))
handles = {f: open(f, "rb") for f in files}
def check(f, r):
    fh = handles[f]; fh.seek(r[0]); return fnv(fh.read(r[1])) == r[2]
bad_total = 0
for name, rs in sorted(reads.items()):
    cands = [f for f in files if os.path.basename(f).lower() == os.path.basename(name).lower()] if not re.fullmatch(r"io\d+", name) else files
    best, bad = None, None
    for f in cands:
        sz = os.path.getsize(f)
        if any(o + n > sz for o, n, _ in rs[:20]): continue
        sample = rs[:5]
        if not all(check(f, r) for r in sample) and best is not None: continue
        b = [r for r in rs if not check(f, r)]
        if bad is None or len(b) < len(bad): best, bad = f, b
        if not b: break
    if best is None: print(f"{name}: {len(rs)} reads, no local file to check against"); continue
    print(f"{name} = {os.path.basename(best)}: {len(rs)} reads, {len(bad)} differ")
    for o, n, h in bad[:30]: print(f"    DIFFERS: offset {o} length {n}")
    bad_total += len(bad)
print("TOTAL reads differing:", bad_total)
