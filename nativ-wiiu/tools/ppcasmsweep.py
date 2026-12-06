#!/usr/bin/env python3
"""ppcasmsweep.py (2026-12-05): ppcsweep.py for the --ppc-asm backend (ppc_emit.py). Each instruction form the emitter
accepts is built as a one-instruction PowerPC assembly function (flags always computed) and run against the original ARM.
Denormal float inputs are left out (the Wii U build that uses it has NATIV_NO_SCALAR_FZ).

ppcsweep.py (2026-12-03): the instruction sweep (nativ/dev/insnsweep.py) on the Wii U's side. Every distinct instruction
form of a recompiled module is translated as recomp.py translates a function (build(): register locals and VS() included),
compiled with devkitPPC as the Wii U build compiles it, and run in Unicorn's PowerPC 750CL (big-endian), against the original
ARM instruction in Unicorn's ARM, from the same random states. The PC passes insnsweep: a form that differs here is one the
big-endian host gets wrong (fase1.md: "what can't be checked on the PC: each site's element size, and VS()").

usage: ppcsweep.py <analysis.data.json> <generated .c (game.c)> [trials] [instances per form]
PPCSWEEP_ONLY=<regex on the form> (default ^v: the VFP/NEON forms, where the byte order matters); PPCSWEEP_ALL=1: every form.
Run with nativ's .venv python (capstone, unicorn).
"""
import glob, json, os, random, re, struct, subprocess, sys, tempfile
from collections import defaultdict

NATIV = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "nativ")
sys.path.insert(0, os.path.join(NATIV, "dev")); sys.path.insert(0, os.path.join(NATIV, "recompiler"))
import insnsweep, recomp, ppc_emit
ppc_emit._flags_liveness = lambda insns, bt: [True] * len(insns)   # (one instruction: its flags are what is checked)
from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_THUMB, UC_ARCH_PPC, UC_MODE_PPC32, UC_MODE_BIG_ENDIAN, UC_PROT_ALL
from unicorn.arm_const import *
from unicorn.ppc_const import *
from capstone.arm import ARM_OP_MEM, ARM_OP_REG

DKP = os.environ.get("DEVKITPPC", "C:/devkitPro/devkitPPC")
GCC = os.path.join(DKP, "bin", "powerpc-eabi-gcc")
SCRATCH, STACK, SCRATCH_SIZE, STACK_SIZE = insnsweep.SCRATCH, insnsweep.STACK, insnsweep.SCRATCH_SIZE, insnsweep.STACK_SIZE
FPSCR0 = insnsweep.FPSCR0
TEXT, PSTACK, CPU_AT, MAGIC = 0x00100000, 0x00F00000, 0x00E00000, 0x00D00000

GLUE = r'''
void ppc_indirect_dispatch(Cpu *c, uint32_t a) { (void)a; c->stop = 8; }
uint8_t *const recomp_mem = 0;
static RecompThreadVars tv;
RecompThreadVars *recomp_thread_vars(void) { return &tv; }
void recomp_call_external(Cpu *c, uint32_t a) { (void)a; c->stop = 4; }
void recomp_unimplemented(Cpu *c, uint32_t a) { (void)a; c->stop = 5; }
void recomp_missed_jump(Cpu *c, uint32_t a, int t) { (void)a; (void)t; c->stop = 6; }
const char *recomp_import_name(uint32_t a) { (void)a; return 0; }
RecompJmp *recomp_setjmp_begin(Cpu *c) { (void)c; return 0; }
uint64_t recomp_atomic64_load(uint64_t *p) { return *p; }
int recomp_atomic64_cas(uint64_t *p, uint64_t e, uint64_t v) { if (*p != e) return 0; *p = v; return 1; }
int recomp_nan_tag;
uint32_t recomp_nan_born(void) { return 0; }
void recomp_nan_stored(uint32_t a) { (void)a; }
void recomp_nan_loaded(uint32_t a) { (void)a; }
void recomp_trace(Cpu *c, uint32_t a) { (void)c; (void)a; }
void recomp_enter(Cpu *c, uint32_t a) { (void)c; (void)a; }
uint8_t *recomp_stray(uint32_t a) { return (uint8_t *)(uintptr_t)a; }
void ppc_entry(Cpu *c, uint32_t a) { GuestFn f = recomp_lookup(a); if (f) f(c); else c->stop = 7; }
_Static_assert(offsetof(Cpu, vfp) == 88 && offsetof(Cpu, fpscr) == 344 && offsetof(Cpu, stop) == 348, "Cpu layout");
'''


def elf_load(path):
    """an ELF32 big-endian executable's loadable segments [(vaddr, bytes, memsz)] and its symbols {name: addr}"""
    b = open(path, "rb").read()
    e_phoff, e_shoff = struct.unpack(">II", b[28:36]); e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack(">HHHHH", b[42:52])
    segs = []
    for k in range(e_phnum):
        p_type, p_off, p_vaddr, _, p_filesz, p_memsz = struct.unpack(">IIIIII", b[e_phoff + k * e_phentsize:][:24])
        if p_type == 1: segs.append((p_vaddr, b[p_off:p_off + p_filesz], p_memsz))
    syms = {}
    sh = [struct.unpack(">IIIIIIIIII", b[e_shoff + k * e_shentsize:][:40]) for k in range(e_shnum)]
    for s in sh:
        if s[1] == 2:   # SHT_SYMTAB
            strtab = sh[s[6]]
            for o in range(s[4], s[4] + s[5], 16):
                st_name, st_value = struct.unpack(">II", b[o:o + 8])
                n = b[strtab[4] + st_name:].split(b"\0", 1)[0].decode()
                if n: syms[n] = st_value
    return segs, syms


def map_range(uc, mapped, a, n):
    lo, hi = a & ~0xfff, (a + n + 0xfff) & ~0xfff
    p = lo
    while p < hi:
        if p in mapped: p += 0x1000; continue
        q = p
        while q < hi and q not in mapped: q += 0x1000
        uc.mem_map(p, q - p, UC_PROT_ALL); mapped.update(range(p, q, 0x1000)); p = q


def main():
    if len(sys.argv) < 3: sys.exit(__doc__)
    d = json.load(open(sys.argv[1])); base = sys.argv[2]
    trials = int(sys.argv[3]) if len(sys.argv) > 3 else 48
    per_form = int(sys.argv[4]) if len(sys.argv) > 4 else 3
    only = re.compile(os.environ["SWEEP_RE"]) if os.environ.get("SWEEP_RE") else None if os.environ.get("PPCSWEEP_ALL") else re.compile(os.environ.get("PPCSWEEP_ONLY", r"^v"))
    blocks = [(b["start"], bytes.fromhex(b["bytes"])) for b in d["blocks"] if b.get("init") and b["start"] < 0xF0000000]

    def code(a, n):
        for s, b in blocks:
            if s <= a and a + n <= s + len(b): return b[a - s:a - s + n]
        return None
    text = {}
    for f in [base] + sorted(glob.glob(base[:-2] + "_part*.c")):
        for a, t in re.findall(r"^L_([0-9a-f]{8}): /\* (.*) \*/", open(f).read(), re.M): text[int(a, 16)] = t
    forms = defaultdict(list); norm = lambda s: re.sub(r"\s+", " ", s.strip())
    for a in sorted(text):
        want = norm(text[a])
        if not want or want.startswith("."): continue
        for dis, arm in ((recomp.md, False), (recomp.md_arm, True)):
            b = code(a, 4)
            if b is None: break
            got = next(dis.disasm(b, a, count=1), None)
            if got and norm(f"{got.mnemonic} {got.op_str}") == want:
                if not insnsweep.is_control(got, got.mnemonic) and insnsweep.stem(got.mnemonic) not in insnsweep.SKIP_STEMS:
                    f = insnsweep.form_of(got.mnemonic, got.op_str)
                    if not only or only.search(f): forms[f].append((a, arm))
                break
    print(f"{len(text)} instructions, {len(forms)} forms to test", flush=True)

    # each chosen instance as a one-instruction function, built as recomp.py builds every function
    chosen, fns, unsupported = [], [], {}
    for f, inst in sorted(forms.items()):
        rng = random.Random(f)
        for a, arm in (inst if len(inst) <= per_form else rng.sample(inst, per_form)):
            i = next((recomp.md_arm if arm else recomp.md).disasm(code(a, 4), a, count=1))
            fn = recomp.Fn(a, [i], {a}, arm)
            try: lines = ppc_emit.emit_ppc_function(fn, {a}, {a}, set(), set(), {}, {})
            except ppc_emit.PpcFallback as e: unsupported[f] = f"fallback {e}"; continue
            except Exception as e: unsupported[f] = f"{type(e).__name__}: {e}"; continue
            body = "\n".join(lines)
            fns.append(body); chosen.append((f, a, arm, f"{i.mnemonic} {i.op_str}", i))
    tmp = tempfile.mkdtemp(prefix="ppcsweep_")
    cpath, elf = os.path.join(tmp, "sweep.c"), os.path.join(tmp, "sweep.elf")
    for attempt in range(8):
        head = ["#define RECOMP_GENERATED 1", '#include "rt.h"', "#include <stddef.h>",
                "#define JUMP(t) do { c->r[15] = (t); goto jump; } while (0)", "#define recomp_lookup_here recomp_lookup",
                "GuestFn recomp_lookup(uint32_t a);"]
        spath = os.path.join(tmp, "sweep_asm.S"); open(spath, "w").write("\n".join(fns) + "\n")
        src = head + [f"void fn_{a:08x}(Cpu *c);" for _, a, _, _, _ in chosen] + ["GuestFn recomp_lookup(uint32_t a) {\n\tswitch (a) {"] + \
              [f"\tcase 0x{a:x}u: return fn_{a:08x};" for _, a, _, _, _ in chosen] + ["\t}\n\treturn 0;\n}", GLUE]
        open(cpath, "w").write("\n".join(src) + "\n")
        r = subprocess.run([GCC, "-mcpu=750", "-meabi", "-mhard-float", "-O2", "-ffp-contract=off", "-fno-strict-aliasing", "-w",
                            "-msdata=none", "-G0", "-D__WIIU__", "-I", os.path.join(NATIV, "recompiler"), "-nostartfiles",
                            "-DRECOMP_NO_SCALAR_FZ", f"-Wl,-Ttext={TEXT:#x}", "-Wl,-e,ppc_entry", cpath, spath, os.path.join(NATIV, "runtime", "platform", "wiiu", "ppc_trampoline.S"), "-lm", "-o", elf], capture_output=True, text=True)
        if r.returncode == 0: break
        bad = set(re.findall(r"fn_([0-9a-f]{8})", "\n".join(l for l in r.stderr.splitlines() if "error" in l)))
        # (an error line names the function only through "In function"; map compile error line numbers to functions)
        lines_err = {int(m) for m in re.findall(r"sweep_asm\.S:(\d+): Error", r.stderr)}
        n = 1
        for (f, a, _, _, _), body in zip(chosen, fns):
            k = body.count("\n") + 1
            if any(n <= l < n + k for l in lines_err): bad.add(f"{a:08x}")
            n += k
        if not bad: raise SystemExit("harness doesn't build:\n" + r.stderr[-4000:])
        keep = [k for k, c in enumerate(chosen) if f"{c[1]:08x}" not in bad]
        for k, c in enumerate(chosen):
            if f"{c[1]:08x}" in bad: unsupported[c[0]] = "doesn't compile for PPC"
        chosen, fns = [chosen[k] for k in keep], [fns[k] for k in keep]
    else:
        raise SystemExit("harness still doesn't build")
    segs, syms = elf_load(elf)
    print(f"{len(chosen)} instances of {len(set(c[0] for c in chosen))} forms built for PPC ({tmp})", flush=True)

    # the PowerPC side
    pu = Uc(UC_ARCH_PPC, UC_MODE_PPC32 | UC_MODE_BIG_ENDIAN)
    try: pu.ctl_set_cpu_model(UC_CPU_PPC32_750CL_V2_0)
    except Exception: pass
    pm = set()
    for va, data, memsz in segs:
        map_range(pu, pm, va, memsz); pu.mem_write(va, data)
    for a, n in ((PSTACK - 0x10000, 0x10000), (CPU_AT, 0x1000), (MAGIC, 0x1000), (SCRATCH, SCRATCH_SIZE), (STACK, STACK_SIZE)):
        map_range(pu, pm, a, n)
    for a, b in blocks:
        map_range(pu, pm, a, len(b)); pu.mem_write(a, b)
    pu.mem_write(MAGIC, b"\x48\x00\x00\x00")   # b . (never reached: emu stops at MAGIC)
    msr = pu.reg_read(UC_PPC_REG_MSR); pu.reg_write(UC_PPC_REG_MSR, msr | 0x2000)   # MSR[FP]
    entry = syms["ppc_entry"]

    # the ARM side (the original)
    uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB); am = set()
    for a, b in blocks + [(SCRATCH, bytes(SCRATCH_SIZE)), (STACK, bytes(STACK_SIZE))]:
        map_range(uc, am, a, len(b)); uc.mem_write(a, b)
    uc.reg_write(UC_ARM_REG_C1_C0_2, uc.reg_read(UC_ARM_REG_C1_C0_2) | (0xf << 20)); uc.reg_write(UC_ARM_REG_FPEXC, 0x40000000)

    SPECIAL = [0, 0x3f800000, 0xbf800000, 0x3f000000, 0x7fc00000, 0x7f800000, 0xff800000, 0x00000001, 0x80000000,
               0x007fffff, 0x7f7fffff, 0x40490fdb, 0xc0490fdb, 0x3fc90fdb, 0x4b000000, 0xcf000000, 0x4f000000]

    def state(rng, i):
        regs = [rng.choice([0, 1, 2, 0xffffffff, 0x80000000, 0x7fffffff, rng.randrange(256), rng.getrandbits(32),
                            SCRATCH + rng.randrange(0x2000, SCRATCH_SIZE - 0x2000, 4)]) for _ in range(13)]
        for o in i.operands:
            if o.type == ARM_OP_MEM:
                bn = recomp.md.reg_name(o.mem.base)
                if bn in recomp.GPR and recomp.GPR[bn] < 13: regs[recomp.GPR[bn]] = SCRATCH + rng.randrange(0x4000, SCRATCH_SIZE - 0x4000, 16)
                if o.mem.index:
                    xn = recomp.md.reg_name(o.mem.index)
                    if xn in recomp.GPR and recomp.GPR[xn] < 13: regs[recomp.GPR[xn]] = rng.randrange(0, 64) * 4
        mn = insnsweep.stem(i.mnemonic)
        if mn.startswith(("ldm", "stm")):
            o = i.operands[0]
            if o.type == ARM_OP_REG:
                n = recomp.md.reg_name(o.reg)
                if n in recomp.GPR and recomp.GPR[n] < 13: regs[recomp.GPR[n]] = SCRATCH + rng.randrange(0x4000, SCRATCH_SIZE - 0x4000, 16)
        s = [rng.choice(SPECIAL) if rng.random() < 0.3 else rng.getrandbits(32) for _ in range(64)]
        s = [v if (v >> 23) & 0xff or not v & 0x7fffff else v | 0x3f800000 for v in s]
        return regs, s, bytes(rng.getrandbits(8) for _ in range(SCRATCH_SIZE)), [rng.getrandbits(1) for _ in range(4)]

    def run_arm(a, arm, st):
        regs, s, scratch, flags = st
        uc.mem_write(SCRATCH, scratch); uc.mem_write(STACK, bytes(STACK_SIZE))
        for k in range(13): uc.reg_write(UC_ARM_REG_R0 + k, regs[k])
        uc.reg_write(UC_ARM_REG_SP, STACK + STACK_SIZE - 0x200); uc.reg_write(UC_ARM_REG_LR, 0xB0000001)
        for k in range(32): uc.reg_write(UC_ARM_REG_D0 + k, s[2 * k] | (s[2 * k + 1] << 32))
        uc.reg_write(UC_ARM_REG_FPSCR, FPSCR0)
        cp = uc.reg_read(UC_ARM_REG_CPSR) & 0x0fffffff
        uc.reg_write(UC_ARM_REG_CPSR, cp | (flags[0] << 31) | (flags[1] << 30) | (flags[2] << 29) | (flags[3] << 28))
        try: uc.emu_start(a if arm else a | 1, 0xffffffff, count=1)
        except UcError: return None
        cp = uc.reg_read(UC_ARM_REG_CPSR)
        return ([uc.reg_read(UC_ARM_REG_R0 + k) for k in range(13)] + [uc.reg_read(UC_ARM_REG_SP)],
                [(cp >> 31) & 1, (cp >> 30) & 1, (cp >> 29) & 1, (cp >> 28) & 1],
                [uc.reg_read(UC_ARM_REG_D0 + k) for k in range(32)],
                bytes(uc.mem_read(SCRATCH, SCRATCH_SIZE)) + bytes(uc.mem_read(STACK, STACK_SIZE)), uc.reg_read(UC_ARM_REG_FPSCR) >> 28)

    def run_ppc(a, st):
        regs, s, scratch, flags = st
        pu.mem_write(SCRATCH, scratch); pu.mem_write(STACK, bytes(STACK_SIZE))
        r = regs[:13] + [STACK + STACK_SIZE - 0x200, 0xB0000001, a]
        cpu = struct.pack(">16I", *r) + struct.pack(">6I", *flags, 0, 0) + \
              b"".join(struct.pack(">Q", s[2 * k] | (s[2 * k + 1] << 32)) for k in range(32)) + struct.pack(">3I", FPSCR0, 0, 0)
        pu.mem_write(CPU_AT, cpu)
        pu.reg_write(UC_PPC_REG_3, CPU_AT); pu.reg_write(UC_PPC_REG_4, a)
        pu.reg_write(UC_PPC_REG_1, PSTACK - 0x100); pu.reg_write(UC_PPC_REG_LR, MAGIC)
        try: pu.emu_start(entry, MAGIC, count=2000000)
        except UcError as e: return f"PPC fault {e} at {pu.reg_read(UC_PPC_REG_PC):#x}"
        if pu.reg_read(UC_PPC_REG_PC) != MAGIC: return "PPC didn't return"
        m = bytes(pu.mem_read(CPU_AT, 356))
        rr = struct.unpack(">16I", m[:64]); fl = struct.unpack(">6I", m[64:88])
        dd = [struct.unpack(">Q", m[88 + 8 * k:96 + 8 * k])[0] for k in range(32)]
        stop = struct.unpack(">I", m[348:352])[0]
        if stop: return f"translation stopped ({stop})"
        return (list(rr[:14]), list(fl[:4]), dd, bytes(pu.mem_read(SCRATCH, SCRATCH_SIZE)) + bytes(pu.mem_read(STACK, STACK_SIZE)),
                struct.unpack(">I", m[344:348])[0] >> 28)

    def diff(u, n):
        for k in range(14):
            if u[0][k] != n[0][k]: return f"{'sp' if k == 13 else 'r%d' % k} {n[0][k]:#x} vs original {u[0][k]:#x}"
        if u[1] != n[1]: return f"nzcv {''.join(map(str, n[1]))} vs original {''.join(map(str, u[1]))}"
        for k in range(32):
            if u[2][k] != n[2][k]: return f"d{k} {n[2][k]:#018x} vs original {u[2][k]:#018x}"
        if u[4] != n[4]: return f"fpscr nzcv {n[4]:04b} vs original {u[4]:04b}"
        if u[3] != n[3]:
            j = next(k for k in range(len(u[3])) if u[3][k] != n[3][k])
            at = SCRATCH + j if j < SCRATCH_SIZE else STACK + j - SCRATCH_SIZE
            return f"memory {at:#x}: {n[3][j]:#04x} vs original {u[3][j]:#04x}"
        return None

    by_form = defaultdict(list)
    for f, a, arm, t, i in chosen: by_form[f].append((a, arm, t, i))
    bad, ok, untested = {}, 0, 0
    for f, inst in sorted(by_form.items()):
        verdict, compared = None, 0
        for a, arm, t, i in inst:
            rng = random.Random(a)
            for k in range(trials):
                st = state(rng, i)
                u = run_arm(a, arm, st)
                if u is None: continue
                n = run_ppc(a, st)
                if isinstance(n, str): verdict = f"{a:#x} {t}: {n}"; break
                compared += 1
                why = diff(u, n)
                if why:
                    regs, s, _, fl = st
                    verdict = f"{a:#x} {t}: {why}  [trial {k}; r={[hex(x) for x in regs[:4]]}]"; break
            if verdict: break
        if verdict: bad[f] = verdict; print(f"DIFF  {f}\n      {verdict}", flush=True)
        elif compared: ok += 1
        else: untested += 1; print(f"UNTESTED {f}  e.g. {inst[0][0]:#x} {inst[0][2]}", flush=True)
    print(f"== {ok} forms identical, {len(bad)} differ, {untested} untested, {len(unsupported)} unsupported")
    for f, why in sorted(unsupported.items())[:0]: print(f"   unsupported: {f} ({why})")


if __name__ == "__main__":
    main()
