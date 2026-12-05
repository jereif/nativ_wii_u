# espresso_as.py (2026-12-04): GCC's -wrapper for the Wii U build (build.sh). Every subprogram GCC runs passes through here;
# before the assembler, each "stwcx. rS,rA,rB" of the assembly gets a "dcbst rA,rB" in front of it -- the Espresso erratum
# the Wii U Linux port names ("every stwcx. should be prefaced with a dcbst", linuxppc-dev, 2025-09): without it an atomic
# store-conditional can misbehave on the real console between cores, which Cemu doesn't reproduce. For the runtime's own
# atomics; the game's (rt.h recomp_cas32) carry the dcbst in their inline assembly already and are left alone -- an
# instruction added here behind GCC's back can put a conditional branch of a huge function out of range.
import os, subprocess, sys, re

STWCX = re.compile(r"^(\s*)stwcx\.\s+([^,\s]+)\s*,\s*([^,\s]+)\s*,\s*([^,\s#]+)")

def patch(path):
    with open(path, "r", encoding="latin-1") as f: s = f.read()
    out, last, added = [], "", 0
    for line in s.split("\n"):
        m = STWCX.match(line)
        if m and not last.lstrip().startswith("dcbst"):
            out.append(f"{m.group(1)}dcbst {m.group(3)},{m.group(4)}"); added += 1
        out.append(line)
        if line.strip(): last = line
    if added:
        with open(path, "w", encoding="latin-1") as f: f.write("\n".join(out))

prog, args = sys.argv[1], sys.argv[2:]
base = os.path.basename(prog).lower()
if base in ("as", "as.exe") or base.endswith("-as.exe") or base.endswith("-as"):
    for a in args:
        if a.endswith(".s") and os.path.isfile(a): patch(a)
sys.exit(subprocess.call([prog] + args))
