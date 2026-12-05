# frame_replay.py <mem.bin> <mem_after.bin> <game.c> (2026-12-04): replays one guest call from a console snapshot pair (main.c
# nativ_snap_pre / nativ_snap_post: the guest window and registers at a call's start and at its return) in Unicorn's ARM
# Cortex-A9, the Vita's own semantics, and compares the memory it ends with against the console's: what the console computed
# differently, by address. Imports the runtime implements (memcpy, the float functions...) are done here as the Wii U runtime
# does them; the rest run as the guest's own code (the recompiled modules are in the snapshot). Each import call is logged.
import math, re, struct, sys
from unicorn import *
from unicorn.arm_const import *

before, after, gamec = sys.argv[1], sys.argv[2], sys.argv[3]

def load(path):
    d = open(path, 'rb').read()
    magic, ver, base, end = struct.unpack_from('>4I', d, 0); assert magic == 0x50414e53
    regs = struct.unpack_from('>88I', d, 16); pos = 16 + 88 * 4; chunks = {}
    while True:
        a, l = struct.unpack_from('>2I', d, pos); pos += 8
        if not a and not l: break
        chunks[a] = d[pos:pos + l]; pos += l
    return base, end, regs, chunks

base, end, regs, chunks = load(before)
_, _, regs_after, chunks_after = load(after)
imports = {int(a, 16): n for a, n in re.findall(r'\{0x([0-9a-f]{8})u, "([^"]+)"\}', open(gamec, encoding='utf-8').read())}
print(f"{len(chunks)} chunks before, {len(chunks_after)} after, {len(imports)} imports")

u = Uc(UC_ARCH_ARM, UC_MODE_THUMB, cpu=UC_CPU_ARM_CORTEX_A9)
u.mem_map(base, (end - base + 0xfff) & ~0xfff)
for a, b in chunks.items(): u.mem_write(a, b)
STOP = 0x7fff0000; u.mem_map(STOP, 0x1000)
u.reg_write(UC_ARM_REG_C1_C0_2, u.reg_read(UC_ARM_REG_C1_C0_2) | (0xf << 20)); u.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
for i in range(13): u.reg_write(UC_ARM_REG_R0 + i, regs[i])
u.reg_write(UC_ARM_REG_SP, regs[13]); u.reg_write(UC_ARM_REG_LR, STOP | 1)
for i in range(32): u.reg_write(UC_ARM_REG_D0 + i, regs[16 + 2 * i] | regs[16 + 2 * i + 1] << 32)
u.reg_write(UC_ARM_REG_FPSCR, regs[84] & 0x0fffffff); u.reg_write(UC_ARM_REG_C13_C0_3, regs[85])

def f32(x): return struct.unpack('<f', struct.pack('<f', x))[0]
def bits(x): return struct.unpack('<I', struct.pack('<f', x))[0]
def sreg(i): return struct.unpack('<f', struct.pack('<I', (u.reg_read(UC_ARM_REG_D0 + i // 2) >> (32 * (i & 1))) & 0xffffffff))[0]
def set_s(i, v):
    d = u.reg_read(UC_ARM_REG_D0 + i // 2); b = bits(v)
    d = (d & ~(0xffffffff << (32 * (i & 1)))) | b << (32 * (i & 1)); u.reg_write(UC_ARM_REG_D0 + i // 2, d)
def dreg(i): return struct.unpack('<d', struct.pack('<Q', u.reg_read(UC_ARM_REG_D0 + i)))[0]
def set_d(i, v): u.reg_write(UC_ARM_REG_D0 + i, struct.unpack('<Q', struct.pack('<d', v))[0])
def fz(x): return math.copysign(0.0, x) if abs(x) < 1.1754943508222875e-38 else x
def r(i): return u.reg_read({13: UC_ARM_REG_SP, 14: UC_ARM_REG_LR, 15: UC_ARM_REG_PC}.get(i, UC_ARM_REG_R0 + i))
FL = {'sqrtf': lambda a: math.sqrt(a) if a >= 0 else float('nan'), 'tanf': math.tan, 'expf': math.exp, 'floorf': math.floor, 'ceilf': math.ceil}
log = []
def do_import(name):
    if name in ('memcpy', 'memmove'):
        n = r(2); u.mem_write(r(0), bytes(u.mem_read(r(1), n))) if n else None; return r(0)
    if name in ('memset', 'sceClibMemset'):
        n = r(2); u.mem_write(r(0), bytes([r(1) & 0xff]) * n) if n else None; return r(0)
    if name in FL: x = fz(sreg(0)); set_s(0, fz(f32(FL[name](x)))); log.append((name, x, sreg(0))); return None
    if name == 'atan2f': y, x = fz(sreg(0)), fz(sreg(1)); set_s(0, fz(f32(math.atan2(y, x)))); log.append((name, (y, x), sreg(0))); return None
    if name == 'powf': a, b = fz(sreg(0)), fz(sreg(1)); set_s(0, fz(f32(math.pow(a, b)))); log.append((name, (a, b), sreg(0))); return None
    if name == 'fmodf': a, b = sreg(0), sreg(1); set_s(0, f32(math.fmod(a, b))); return None
    if name == '_FSinx':
        x = fz(sreg(0)); q = r(0); v = math.cos(x) if q & 1 else math.sin(x); v = -v if q & 2 else v
        set_s(0, fz(f32(v))); log.append((name, (x, q), sreg(0))); return None
    if name == '_FLog':
        x = fz(sreg(0)); q = r(0); v = math.log10(x) if q == 1 else math.log2(x) if q == 2 else math.log(x)
        set_s(0, fz(f32(v))); log.append((name, x, sreg(0))); return None
    if name in ('sqrt',): set_d(0, math.sqrt(dreg(0))); return None
    if name in ('floor', 'ceil'): set_d(0, getattr(math, name)(dreg(0))); return None
    if name in ('atan2', 'pow'): set_d(0, getattr(math, name)(dreg(0), dreg(1))); return None
    if name == '_Sinx':
        x = dreg(0); q = r(0); v = math.cos(x) if q & 1 else math.sin(x); set_d(0, -v if q & 2 else v); return None
    raise KeyError(name)
unknown = {}
def hook(uc, addr, size, ud):
    name = imports.get(addr & ~1)
    if not name: return
    print(f"  import {name} at {addr:#x} lr {r(14):#x} sp {r(13):#x} cpsr {u.reg_read(UC_ARM_REG_CPSR):#x}") if len(log) < 3 else None
    try: ret = do_import(name)
    except KeyError:
        unknown[name] = unknown.get(name, 0) + 1
        print(f"  import {name} not emulated (lr {r(14):#x}): stopping"); uc.emu_stop(); return
    if ret is not None: u.reg_write(UC_ARM_REG_R0, ret)
    lr = r(14); cpsr = u.reg_read(UC_ARM_REG_CPSR)
    u.reg_write(UC_ARM_REG_PC, lr)   # (an odd address: Unicorn switches to Thumb)
lo, hi = min(imports), max(imports)
u.hook_add(UC_HOOK_CODE, hook, begin=lo, end=hi + 16)
def bad(uc, access, addr, size, value, ud): print(f"memory fault at {addr:#x} pc {uc.reg_read(UC_ARM_REG_PC):#x}"); return False
u.hook_add(UC_HOOK_MEM_UNMAPPED, bad)
pc = u.reg_read(UC_ARM_REG_LR)  # (placeholder)
start = 0x811bc018
try: u.emu_start(start | 1, STOP, count=200_000_000)
except UcError as e: print("stopped:", e, "pc", hex(u.reg_read(UC_ARM_REG_PC)))
print("ended at pc", hex(u.reg_read(UC_ARM_REG_PC)), "| imports emulated:", {n: sum(1 for l in log if l[0] == n) for n in set(l[0] for l in log)})
# registers at return
print("r0..r3 replay", [hex(r(i)) for i in range(4)], "console", [hex(x) for x in regs_after[:4]])
print("s0..s3 replay", [f"{sreg(i):g}" for i in range(4)], "console", [f"{struct.unpack('<f', struct.pack('<I', x))[0]:g}" for x in regs_after[16:20]])
# memory: every 4-byte word that differs, the stack below sp left out (scratch)
sp = regs[13]; diffs = []
for a in sorted(set(chunks) | set(chunks_after)):
    mine = bytes(u.mem_read(a, len(chunks_after.get(a, chunks.get(a)))))
    cons = chunks_after.get(a, bytes(len(mine)))
    if mine == cons: continue
    for k in range(0, len(mine), 4):
        if mine[k:k + 4] != cons[k:k + 4] and not (sp - 0x4000 <= a + k < sp):
            diffs.append((a + k, mine[k:k + 4], cons[k:k + 4]))
print(f"{len(diffs)} words differ (replay vs console end)")
from collections import Counter
print("by 4 KB page:", Counter((d[0] & ~0xfff) for d in diffs).most_common(30))
obj = regs[0]
for a, m, c in diffs:
    if obj <= a < obj + 0x1000:
        mf = struct.unpack('<f', m)[0]; cf = struct.unpack('<f', c)[0]
        print(f"  Kratos +{a - obj:#05x}: replay {m[::-1].hex()} ({mf:g})  console {c[::-1].hex()} ({cf:g})")
