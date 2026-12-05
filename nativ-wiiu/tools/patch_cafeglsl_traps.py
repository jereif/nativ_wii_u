"""patch_cafeglsl_traps.py: the conditional trap instructions in CafeGLSL's Wii U library made no-ops, once after
unpacking it (running it again changes nothing).

Why (3dii-u found and documented it, tools/win/patch_cafeglsl_traps.py there): GCC put `tweq` instructions -- a
reference-count overflow check that never fires on hardware -- into r600's ConditionalJumpTracker. Cemu treats every
`tw` as one of its own debugger breakpoints and parks the thread there, so the first shader with real control flow hung
the compiler in Cemu for good. A trap whose condition is false is a no-op on the console either way.

Only instructions are touched: each object's executable sections (an ELF32 big-endian section header walk), never its
data, symbols or relocations -- a byte scan of whole objects matched 853 words that only looked like traps. Only
conditional traps: TO 31 (`trap`, unconditional: a real abort) and TO 0 (Cemu's own breakpoint encoding) stay.

usage: patch_cafeglsl_traps.py <libcafeglsl.a>
"""
import os, struct, subprocess, sys, tempfile

AR = os.environ.get("PPC_AR", "C:/devkitPro/opt/devkitpro/devkitPPC/bin/powerpc-eabi-ar.exe")
NOP = bytes.fromhex("60000000")
SHF_EXECINSTR = 4


def is_cond_tw(w):
    to = (w >> 21) & 31
    return w >> 26 == 31 and (w & 0x7FF) == 8 and to not in (0, 31)   # tw TO,rA,rB (opcode 31, xo 4)


def exec_ranges(d):
    """(offset, size) of an ELF32 big-endian object's executable sections"""
    if d[:4] != b"\x7fELF" or d[4] != 1 or d[5] != 2: return []
    shoff, = struct.unpack_from(">I", d, 0x20)
    shentsize, shnum = struct.unpack_from(">HH", d, 0x2e)
    out = []
    for i in range(shnum):
        name, typ, flags, addr, off, size = struct.unpack_from(">IIIIII", d, shoff + i * shentsize)
        if typ == 1 and flags & SHF_EXECINSTR and size: out.append((off, size))   # SHT_PROGBITS, executable
    return out


def main():
    lib = os.path.abspath(sys.argv[1])
    members = subprocess.run([AR, "t", lib], check=True, capture_output=True, text=True).stdout.split()
    total = 0
    with tempfile.TemporaryDirectory() as work:
        for m in members:
            subprocess.run([AR, "x", lib, m], cwd=work, check=True)
            path = os.path.join(work, m)
            d = bytearray(open(path, "rb").read())
            n = 0
            for off, size in exec_ranges(d):
                for i in range(off, off + size - 3, 4):
                    if is_cond_tw(int.from_bytes(d[i:i + 4], "big")):
                        d[i:i + 4] = NOP
                        n += 1
            if n:
                open(path, "wb").write(d)
                subprocess.run([AR, "r", lib, m], cwd=work, check=True)
                print(f"{m}: {n} conditional trap(s) made no-ops")
                total += n
            os.remove(path)
    print(f"{total} in all" if total else "no conditional traps: nothing to do")


if __name__ == "__main__":
    main()
