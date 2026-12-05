# snap_replay.py <mem.bin> [pc] (2026-12-04): runs a guest call from a console snapshot (main.c nativ_snap_pre: the guest window
# and the registers at the call) in Unicorn's ARM Cortex-A9 -- the Vita's own instruction semantics, RunFast FPSCR as the snapshot
# had it -- and prints what the call returns and the same inner steps main.c logs on the console ("snap trace"), to set the
# console's results beside the reference ones. GoW II's cave-wall query 0x8103a9ee by default.
import struct, sys
from unicorn import *
from unicorn.arm_const import *

path = sys.argv[1]; pc = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0x8103a9ee
data = open(path, 'rb').read()
magic, ver, base, end = struct.unpack_from('>4I', data, 0)
assert magic == 0x50414e53, hex(magic)
regs = struct.unpack_from('>88I', data, 16)
pos = 16 + 88 * 4
u = Uc(UC_ARCH_ARM, UC_MODE_THUMB, cpu=UC_CPU_ARM_CORTEX_A9)
size = (end - base + 0xfff) & ~0xfff
u.mem_map(base, size)
n = 0
while True:
    a, l = struct.unpack_from('>2I', data, pos); pos += 8
    if not a and not l: break
    u.mem_write(a, data[pos:pos + l]); pos += l; n += 1
print(f"{n} chunks, window {base:#x}-{end:#x}")
STOP = 0x7fff0000
u.mem_map(STOP, 0x1000)
# VFP on
u.reg_write(UC_ARM_REG_C1_C0_2, u.reg_read(UC_ARM_REG_C1_C0_2) | (0xf << 20))
u.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
for i in range(13): u.reg_write(UC_ARM_REG_R0 + i, regs[i])
u.reg_write(UC_ARM_REG_SP, regs[13])
u.reg_write(UC_ARM_REG_LR, STOP | 1)
for i in range(32):
    lo, hi = regs[16 + 2 * i], regs[16 + 2 * i + 1]
    u.reg_write(UC_ARM_REG_D0 + i, lo | hi << 32)
u.reg_write(UC_ARM_REG_FPSCR, regs[84] & 0x0fffffff | (regs[80] << 31 | regs[81] << 30 | regs[82] << 29 | regs[83] << 28) * 0)
u.reg_write(UC_ARM_REG_C13_C0_3, regs[85])
print(f"FPSCR {u.reg_read(UC_ARM_REG_FPSCR):#010x}  tp {regs[85]:#x}  sp {regs[13]:#x}")
def rd(a): return struct.unpack('<I', u.mem_read(a, 4))[0]
def f(x): return struct.unpack('<f', struct.pack('<I', x))[0]
TRACE = {0x8103ad3e: 1, 0x8103ad86: 2}
def hook(uc, addr, size, ud):
    if addr == 0x8103ad3e:
        sp = uc.reg_read(UC_ARM_REG_SP)
        print(f"trace 1: sp {sp:08x} count {rd(sp + 88)} {rd(sp):08x} {rd(sp + 4):08x}")
    elif addr == 0x8103ad86:
        r0 = uc.reg_read(UC_ARM_REG_R0)
        nx, ny, nz = rd(0x8151e234), rd(0x8151e238), rd(0x8151e23c)
        print(f"trace 2: hit {r0} normal {nx:08x} {ny:08x} {nz:08x} ({f(nx):g}, {f(ny):g}, {f(nz):g})   [fp {uc.reg_read(UC_ARM_REG_R11)} r7 {uc.reg_read(UC_ARM_REG_R7):08x} g0 {rd(0x8151e224):08x} g4 {rd(0x8151e228):08x}]")
calls = {}
def hook_any(uc, addr, size, ud):
    if addr in TRACE: hook(uc, addr, size, ud)
u.hook_add(UC_HOOK_CODE, hook_any, begin=0x8103ad3e, end=0x8103ad86)
def bad(uc, access, addr, size, value, ud):
    print(f"memory fault {access} at {addr:#x} pc {uc.reg_read(UC_ARM_REG_PC):#x}"); return False
u.hook_add(UC_HOOK_MEM_UNMAPPED, bad)
try:
    u.emu_start(pc | 1, STOP, count=50_000_000)
except UcError as e:
    print("stopped:", e, "pc", hex(u.reg_read(UC_ARM_REG_PC)))
r0 = u.reg_read(UC_ARM_REG_R0); sp = regs[13]; out = rd(sp)
print(f"result: r0 {r0:08x} out [{out:08x}] = {rd(out):08x} ({f(rd(out)):g}); r1-area {rd(sp+0x50):08x} {rd(sp+0x54):08x} {rd(sp+0x58):08x} {rd(sp+0x5c):08x}")
