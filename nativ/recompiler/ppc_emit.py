"""Phase 1 ARM/Thumb-2 -> PowerPC 750 (Wii U Espresso) assembly emitter.

Coexists per-function with recomp.py's C emitter:
  - Any function containing an instruction or construct not yet supported raises
    PpcFallback and falls back transparently to C.
  - Supported functions emit both a C-callable entry `fn_XXXXXXXX` (3-insn tail
    call to `ppc_enter_asm`) and a fast ASM-to-ASM entry `fn_XXXXXXXX_asm`.

Fixed register map inside `*_asm`:
  %r14..%r28 = ARM r0..r14 (permanently live in PPC callee-saved GPRs)
  %r29       = recomp_mem  (guest arena base)
  %r30       = Cpu *c      (r[0..15] +0, n +64, z +68, c +72, v +76, stop +348)
  %r3..%r12  = scratch / C call args
  %r0        = scratch / LR save
  %r1        = host PPC stack pointer
"""

import struct
from capstone.arm import (
    ARM_OP_REG, ARM_OP_IMM, ARM_OP_MEM, ARM_OP_FP,
    ARM_SFT_LSL, ARM_SFT_LSR, ARM_SFT_ASR, ARM_SFT_ROR, ARM_SFT_RRX,
    ARM_SFT_LSL_REG, ARM_SFT_LSR_REG, ARM_SFT_ASR_REG, ARM_SFT_ROR_REG,
    ARM_CC_EQ, ARM_CC_NE, ARM_CC_HS, ARM_CC_LO, ARM_CC_MI, ARM_CC_PL,
    ARM_CC_VS, ARM_CC_VC, ARM_CC_HI, ARM_CC_LS, ARM_CC_GE, ARM_CC_LT,
    ARM_CC_GT, ARM_CC_LE, ARM_CC_AL,
)

class PpcFallback(Exception):
    pass

GPR = {
    "r0": 0, "r1": 1, "r2": 2, "r3": 3, "r4": 4, "r5": 5, "r6": 6, "r7": 7,
    "r8": 8, "r9": 9, "sb": 9, "r10": 10, "sl": 10, "r11": 11, "fp": 11,
    "r12": 12, "ip": 12, "sp": 13, "r13": 13, "lr": 14, "r14": 14, "pc": 15, "r15": 15,
}

CC_SUFFIX = {
    "eq": ARM_CC_EQ, "ne": ARM_CC_NE, "cs": ARM_CC_HS, "hs": ARM_CC_HS,
    "cc": ARM_CC_LO, "lo": ARM_CC_LO, "mi": ARM_CC_MI, "pl": ARM_CC_PL,
    "vs": ARM_CC_VS, "vc": ARM_CC_VC, "hi": ARM_CC_HI, "ls": ARM_CC_LS,
    "ge": ARM_CC_GE, "lt": ARM_CC_LT, "gt": ARM_CC_GT, "le": ARM_CC_LE,
}

def R(n):
    return f"%r{14 + n}"

def S_OFF(n):
    """Byte offset of ARM single-precision sN in Cpu (big-endian Wii U: VS(n) = n ^ 1)."""
    return 88 + 4 * (n ^ 1)

def D_OFF(n):
    """Byte offset of ARM double-precision dN in Cpu (8-byte aligned)."""
    return 88 + 8 * n

def _vfp_reg(op, i):
    """Parse VFP register operand -> ('s'|'d'|'q', num) or None."""
    if op.type != ARM_OP_REG:
        return None
    nm = i.reg_name(op.reg)
    if nm and nm[0] in ("s", "d", "q") and nm[1:].isdigit():
        return nm[0], int(nm[1:])
    return None

def _imm32(out, reg, val):
    v = val & 0xFFFFFFFF
    if v <= 0x7FFF:
        out.append(f"\tli\t{reg}, {v}")
    elif v >= 0xFFFF8000:
        out.append(f"\tli\t{reg}, {v - 0x100000000}")
    elif (v & 0xFFFF) == 0:
        hi = v >> 16
        if hi >= 0x8000:
            hi -= 0x10000
        out.append(f"\tlis\t{reg}, {hi}")
    else:
        hi = v >> 16
        if hi >= 0x8000:
            hi -= 0x10000
        out.append(f"\tlis\t{reg}, {hi}")
        out.append(f"\tori\t{reg}, {reg}, {v & 0xFFFF}")

def _addi_any(out, dst, src, off):
    off = ((off + 0x80000000) & 0xFFFFFFFF) - 0x80000000
    if off == 0:
        if dst != src:
            out.append(f"\tmr\t{dst}, {src}")
    elif -32768 <= off <= 32767:
        out.append(f"\taddi\t{dst}, {src}, {off}")
    else:
        tmp = "%r11" if dst != "%r11" and src != "%r11" else "%r12"
        _imm32(out, tmp, off)
        out.append(f"\tadd\t{dst}, {src}, {tmp}")

_CC_NAMES = {
    ARM_CC_EQ: ("eq",), ARM_CC_NE: ("ne",), ARM_CC_HS: ("hs", "cs"), ARM_CC_LO: ("lo", "cc"),
    ARM_CC_MI: ("mi",), ARM_CC_PL: ("pl",), ARM_CC_VS: ("vs",), ARM_CC_VC: ("vc",),
    ARM_CC_HI: ("hi",), ARM_CC_LS: ("ls",), ARM_CC_GE: ("ge",), ARM_CC_LT: ("lt",),
    ARM_CC_GT: ("gt",), ARM_CC_LE: ("le",),
}

def _parse_mn(i):
    m = i.mnemonic
    if m.endswith(".w") or m.endswith(".n"):
        m = m[:-2]
    # Strip Thumb-2 IT conditional suffix (e.g. cmpeq -> cmp, movne -> mov, vaddgt.f32 -> vadd.f32)
    if i.cc not in (0, ARM_CC_AL):
        head, sep, tail = m.partition(".")
        if not (len(head) == 3 and head[0] == "b" and head[1:] in CC_SUFFIX):
            suffs = _CC_NAMES.get(i.cc, ())
            for s in suffs:
                if len(head) > 2 and head.endswith(s):
                    m = head[:-2] + sep + tail
                    break
    return m

def _base_mn_and_s(m):
    """Split mnemonic into (base, sets_flags) for standard ALU mnemonics."""
    if m in ("adds", "subs", "rsbs", "ands", "orrs", "eors", "bics", "orns", "mvns", "movs",
             "lsls", "lsrs", "asrs", "rors", "adcs", "sbcs", "muls"):
        return m[:-1], True
    return m, False

# Instructions whose execution reads APSR flags (N, Z, C, V)
_READS_FLAGS = {"adc", "adcs", "sbc", "sbcs", "rrx", "rrxs", "it", "ite", "itt", "itee", "itet", "itte", "ittt",
                "iteee", "iteet", "itete", "itett", "ittee", "ittet", "ittte", "itttt"}
# Instructions that unconditionally overwrite all 4 flags (N, Z, C, V)
_KILLS_ALL_FLAGS = {"cmp", "cmn", "adds", "subs", "rsbs", "adcs", "sbcs"}
# Instructions that overwrite N, Z (and C if shifted), leaving V untouched
_WRITES_NZ_ONLY = {"movs", "ands", "orrs", "eors", "bics", "orns", "mvns", "tst", "teq", "lsls", "lsrs", "asrs", "rors", "muls"}

def _cond_of_branch(m):
    if m.startswith("b") and len(m) == 3 and m[1:] in CC_SUFFIX:
        return CC_SUFFIX[m[1:]]
    return None

def _flags_liveness(insns, branch_targets):
    """Conservative backward liveness: returns list of bools `need_flags[idx]`.
    Safe across basic blocks: at block exits (branches/calls/ret) flags are assumed
    dead except for conditional branches which read flags, and before any conditional
    instruction (cc != AL).
    """
    n = len(insns)
    need = [False] * n
    # First pass: determine which instructions read flags (including cc != AL)
    reads = [False] * n
    for idx, i in enumerate(insns):
        m = _parse_mn(i)
        if i.cc not in (0, ARM_CC_AL) or _cond_of_branch(m) is not None or m in _READS_FLAGS:
            reads[idx] = True
    # Backward pass: conservative across fallthroughs; at branch targets we assume live
    # only if any incoming branch didn't already kill; to be 100% safe without full CFG
    # dataflow, if an instruction is a branch target and reads flags, propagate live=True
    # across non-barrier jumps by iterating to a fixed point over a simple CFG.
    addr_to_idx = {i.address: idx for idx, i in enumerate(insns)}
    succs = [[] for _ in range(n)]
    for idx, i in enumerate(insns):
        m = _parse_mn(i)
        if m == "b":
            if i.operands and i.operands[0].type == ARM_OP_IMM:
                t = i.operands[0].imm & 0xFFFFFFFF
                if t in addr_to_idx:
                    succs[idx].append(addr_to_idx[t])
        elif _cond_of_branch(m) is not None or m in ("cbz", "cbnz"):
            if idx + 1 < n:
                succs[idx].append(idx + 1)
            op_idx = 1 if m in ("cbz", "cbnz") else 0
            if len(i.operands) > op_idx and i.operands[op_idx].type == ARM_OP_IMM:
                t = i.operands[op_idx].imm & 0xFFFFFFFF
                if t in addr_to_idx:
                    succs[idx].append(addr_to_idx[t])
        elif m in ("bx",):
            pass
        elif m == "pop" and any(o.type == ARM_OP_REG and GPR.get(i.reg_name(o.reg)) == 15 for o in i.operands):
            pass
        else:
            if idx + 1 < n:
                succs[idx].append(idx + 1)

    live_in = [False] * n
    live_out = [False] * n
    changed = True
    while changed:
        changed = False
        for idx in range(n - 1, -1, -1):
            lo = any(live_in[s] for s in succs[idx])
            m = _parse_mn(insns[idx])
            # Calls can technically return flags (EABI helpers) or clobber; assume dead into calls,
            # but preserve lo if a conditional insn follows (handled via succs).
            if m in ("bl", "blx"):
                li = reads[idx]
            elif m in _KILLS_ALL_FLAGS and insns[idx].cc in (0, ARM_CC_AL):
                li = reads[idx]
            else:
                li = reads[idx] or lo
            if lo != live_out[idx] or li != live_in[idx]:
                live_out[idx] = lo
                live_in[idx] = li
                changed = True
    return live_out


def _imm_carry(f, i, op, body):
    """C from a rotated Thumb-2 modified immediate for the flag-setting logical ops, mov, mvn and tst (recomp.py
    imm_carry; None: C unchanged). 2026-12-05: the assembly left C as it was."""
    if op.type == ARM_OP_IMM:
        c = f.imm_carry(i)
        if c is not None:
            body.append(f"\tli\t%r0, {c}")
            body.append(f"\tstw\t%r0, 72(%r30)")


def emit_ppc_function(f, eset, asm_entries, stubs, setjmp_stubs, hooks, ihooks):
    """Try to emit PowerPC 750 assembly for Fn `f`.
    Returns list of assembly lines on success, or raises PpcFallback.
    """
    if f.arm or f.prefix or f.entry in hooks or len(f.insns) == 0 or len(f.insns) > 1500:
        raise PpcFallback("structural")
    if f.insns[0].address != f.entry:
        raise PpcFallback("alt_entry")
    if ihooks and any(i.address in ihooks for i in f.insns):
        raise PpcFallback("ihook")

    insns = f.insns
    fn_addrs = {i.address for i in insns}
    branch_targets = set()
    has_call = False
    for i in insns:
        m = _parse_mn(i)
        if m in ("bl", "blx") or m.startswith("vcvt."):
            has_call = True
        elif m == "bx" and i.operands and i.operands[0].type == ARM_OP_REG and GPR.get(i.reg_name(i.operands[0].reg)) != 14:
            has_call = True
        elif m == "b" or _cond_of_branch(m) is not None:
            if i.operands and i.operands[0].type == ARM_OP_IMM:
                t = i.operands[0].imm & 0xFFFFFFFF
                if t in fn_addrs:
                    branch_targets.add(t)
                elif m == "b":
                    has_call = True   # tail call
        elif m in ("cbz", "cbnz"):
            if len(i.operands) > 1 and i.operands[1].type == ARM_OP_IMM:
                branch_targets.add(i.operands[1].imm & 0xFFFFFFFF)

    live_out = _flags_liveness(insns, branch_targets)

    # Check if we can fuse insn[idx] + insn[idx+1] (conditional branch)
    def can_fuse_cmp_branch(idx):
        if idx + 1 >= len(insns):
            return False
        i0, i1 = insns[idx], insns[idx + 1]
        if i0.cc not in (0, ARM_CC_AL) or i1.cc not in (0, ARM_CC_AL):
            return False
        if i1.address in branch_targets:
            return False
        if live_out[idx + 1]:
            return False   # flags still needed after the branch!
        m1 = _cond_of_branch(_parse_mn(i1))
        if m1 is None or m1 in (ARM_CC_VS, ARM_CC_VC, ARM_CC_MI, ARM_CC_PL):
            return False
        if not (i1.operands and i1.operands[0].type == ARM_OP_IMM and (i1.operands[0].imm & 0xFFFFFFFF) in fn_addrs):
            return False
        m0 = _parse_mn(i0)
        if m0 == "cmp" and len(i0.operands) == 2:
            return True
        if m0 in ("tst", "movs", "ands", "orrs", "eors", "bics", "adds", "subs", "lsls", "lsrs", "asrs") and m1 in (ARM_CC_EQ, ARM_CC_NE):
            return True
        return False

    body = []
    fn_name = f"fn_{f.entry:08x}"
    lbl_prefix = f".L{f.entry:08x}_"
    ret_lbl = f"{lbl_prefix}ret"

    def L(addr):
        return f"{lbl_prefix}{addr:08x}"

    def reg_num(op, i):
        if op.type != ARM_OP_REG:
            raise PpcFallback("not_reg")
        rn = GPR.get(i.reg_name(op.reg))
        if rn is None:
            raise PpcFallback("non_gpr")
        return rn

    def load_reg(op, i, scratch="%r3"):
        rn = reg_num(op, i)
        if rn == 15:
            _imm32(body, scratch, i.address + 4)
            return scratch
        return R(rn)

    def eval_shifter(op, i, dst_scratch, need_c=False):
        """Evaluate register (optionally shifted) or immediate into a PPC reg."""
        if op.type == ARM_OP_IMM:
            _imm32(body, dst_scratch, op.imm)
            return dst_scratch
        src = load_reg(op, i, dst_scratch)
        st, sv = op.shift.type, op.shift.value
        if not st:
            return src
        if need_c:
            raise PpcFallback("shift_carry")
        if st == ARM_SFT_LSL:
            if sv == 0:
                return src
            if 1 <= sv <= 31:
                body.append(f"\tslwi\t{dst_scratch}, {src}, {sv}")
            else:
                body.append(f"\tli\t{dst_scratch}, 0")
            return dst_scratch
        if st == ARM_SFT_LSR:
            if sv == 0:
                return src
            if 1 <= sv <= 31:
                body.append(f"\tsrwi\t{dst_scratch}, {src}, {sv}")
            else:
                body.append(f"\tli\t{dst_scratch}, 0")
            return dst_scratch
        if st == ARM_SFT_ASR:
            if sv == 0:
                return src
            if 1 <= sv <= 31:
                body.append(f"\tsrawi\t{dst_scratch}, {src}, {sv}")
            else:
                body.append(f"\tsrawi\t{dst_scratch}, {src}, 31")
            return dst_scratch
        if st == ARM_SFT_ROR:
            if sv == 0:
                return src
            if 1 <= sv <= 31:
                body.append(f"\trotrwi\t{dst_scratch}, {src}, {sv}")
                return dst_scratch
        raise PpcFallback("shift_complex")

    def emit_nz(reg):
        body.append(f"\tsrwi\t%r11, {reg}, 31")
        body.append(f"\tstw\t%r11, 64(%r30)")
        body.append(f"\tcntlzw\t%r11, {reg}")
        body.append(f"\tsrwi\t%r11, %r11, 5")
        body.append(f"\tstw\t%r11, 68(%r30)")

    def emit_add_flags(res, a, b, is_sub=False):
        """Materialize N, Z, C, V into Cpu *c (%r30). Assumes XER[CA] already set by addc/subfc."""
        body.append(f"\tsrwi\t%r11, {res}, 31")
        body.append(f"\tstw\t%r11, 64(%r30)")
        body.append(f"\tcntlzw\t%r11, {res}")
        body.append(f"\tsrwi\t%r11, %r11, 5")
        body.append(f"\tstw\t%r11, 68(%r30)")
        body.append(f"\tli\t%r11, 0")
        body.append(f"\taddze\t%r11, %r11")
        body.append(f"\tstw\t%r11, 72(%r30)")
        if is_sub:
            # V = ((a ^ b) & (a ^ res)) >> 31
            body.append(f"\txor\t%r11, {a}, {b}")
            body.append(f"\txor\t%r12, {a}, {res}")
        else:
            # V = ((a ^ res) & (b ^ res)) >> 31
            body.append(f"\txor\t%r11, {a}, {res}")
            body.append(f"\txor\t%r12, {b}, {res}")
        body.append(f"\tand\t%r11, %r11, %r12")
        body.append(f"\tsrwi\t%r11, %r11, 31")
        body.append(f"\tstw\t%r11, 76(%r30)")

    def emit_cond_branch(cc, target_lbl, invert=False):
        """Emit branch to target_lbl testing Cpu *c flags (64..76(%r30))."""
        if invert:
            cc = {
                ARM_CC_EQ: ARM_CC_NE, ARM_CC_NE: ARM_CC_EQ,
                ARM_CC_HS: ARM_CC_LO, ARM_CC_LO: ARM_CC_HS,
                ARM_CC_MI: ARM_CC_PL, ARM_CC_PL: ARM_CC_MI,
                ARM_CC_VS: ARM_CC_VC, ARM_CC_VC: ARM_CC_VS,
                ARM_CC_HI: ARM_CC_LS, ARM_CC_LS: ARM_CC_HI,
                ARM_CC_GE: ARM_CC_LT, ARM_CC_LT: ARM_CC_GE,
                ARM_CC_GT: ARM_CC_LE, ARM_CC_LE: ARM_CC_GT,
            }[cc]
        if cc == ARM_CC_EQ:
            body.append(f"\tlwz\t%r11, 68(%r30)")
            body.append(f"\tcmpwi\t%r11, 0")
            body.append(f"\tbne\t{target_lbl}")
        elif cc == ARM_CC_NE:
            body.append(f"\tlwz\t%r11, 68(%r30)")
            body.append(f"\tcmpwi\t%r11, 0")
            body.append(f"\tbeq\t{target_lbl}")
        elif cc == ARM_CC_HS:
            body.append(f"\tlwz\t%r11, 72(%r30)")
            body.append(f"\tcmpwi\t%r11, 0")
            body.append(f"\tbne\t{target_lbl}")
        elif cc == ARM_CC_LO:
            body.append(f"\tlwz\t%r11, 72(%r30)")
            body.append(f"\tcmpwi\t%r11, 0")
            body.append(f"\tbeq\t{target_lbl}")
        elif cc == ARM_CC_MI:
            body.append(f"\tlwz\t%r11, 64(%r30)")
            body.append(f"\tcmpwi\t%r11, 0")
            body.append(f"\tbne\t{target_lbl}")
        elif cc == ARM_CC_PL:
            body.append(f"\tlwz\t%r11, 64(%r30)")
            body.append(f"\tcmpwi\t%r11, 0")
            body.append(f"\tbeq\t{target_lbl}")
        elif cc == ARM_CC_VS:
            body.append(f"\tlwz\t%r11, 76(%r30)")
            body.append(f"\tcmpwi\t%r11, 0")
            body.append(f"\tbne\t{target_lbl}")
        elif cc == ARM_CC_VC:
            body.append(f"\tlwz\t%r11, 76(%r30)")
            body.append(f"\tcmpwi\t%r11, 0")
            body.append(f"\tbeq\t{target_lbl}")
        elif cc == ARM_CC_HI:
            # C && !Z
            body.append(f"\tlwz\t%r11, 72(%r30)")
            body.append(f"\tlwz\t%r12, 68(%r30)")
            body.append(f"\tandc.\t%r11, %r11, %r12")
            body.append(f"\tbne\t{target_lbl}")
        elif cc == ARM_CC_LS:
            # !C || Z  <=> (c ^ 1) | z
            body.append(f"\tlwz\t%r11, 72(%r30)")
            body.append(f"\tlwz\t%r12, 68(%r30)")
            body.append(f"\txori\t%r11, %r11, 1")
            body.append(f"\tor.\t%r11, %r11, %r12")
            body.append(f"\tbne\t{target_lbl}")
        elif cc == ARM_CC_GE:
            # N == V
            body.append(f"\tlwz\t%r11, 64(%r30)")
            body.append(f"\tlwz\t%r12, 76(%r30)")
            body.append(f"\tcmpw\t%r11, %r12")
            body.append(f"\tbeq\t{target_lbl}")
        elif cc == ARM_CC_LT:
            # N != V
            body.append(f"\tlwz\t%r11, 64(%r30)")
            body.append(f"\tlwz\t%r12, 76(%r30)")
            body.append(f"\tcmpw\t%r11, %r12")
            body.append(f"\tbne\t{target_lbl}")
        elif cc == ARM_CC_GT:
            # !Z && (N == V)  <=> ((N ^ V) | Z) == 0
            body.append(f"\tlwz\t%r11, 64(%r30)")
            body.append(f"\tlwz\t%r12, 76(%r30)")
            body.append(f"\txor\t%r11, %r11, %r12")
            body.append(f"\tlwz\t%r12, 68(%r30)")
            body.append(f"\tor.\t%r11, %r11, %r12")
            body.append(f"\tbeq\t{target_lbl}")
        elif cc == ARM_CC_LE:
            # Z || (N != V)  <=> ((N ^ V) | Z) != 0
            body.append(f"\tlwz\t%r11, 64(%r30)")
            body.append(f"\tlwz\t%r12, 76(%r30)")
            body.append(f"\txor\t%r11, %r11, %r12")
            body.append(f"\tlwz\t%r12, 68(%r30)")
            body.append(f"\tor.\t%r11, %r11, %r12")
            body.append(f"\tbne\t{target_lbl}")
        else:
            raise PpcFallback(f"cc_{cc}")

    def emit_stop_check():
        body.append(f"\tlwz\t%r3, 348(%r30)")
        body.append(f"\tcmpwi\t%r3, 0")
        body.append(f"\tbne-\t{ret_lbl}")

    def emit_mem_ea(i, mem_op, post_op=None):
        """Compute effective address into %r3. Returns (base_rn, wb_kind, wb_delta_or_reg)."""
        m = mem_op.mem
        base_rn = GPR.get(i.reg_name(m.base)) if m.base else None
        if base_rn is None:
            raise PpcFallback("mem_nobase")
        if base_rn == 15:
            ea = ((i.address + 4) & ~3) + m.disp
            _imm32(body, "%r3", ea)
            return None, None, None
        base_r = R(base_rn)
        # Post-indexed: [rBase], #imm  or [rBase], rIdx
        if post_op is not None:
            body.append(f"\tmr\t%r3, {base_r}")
            if post_op.type == ARM_OP_IMM:
                return base_rn, "post_imm", post_op.imm
            raise PpcFallback("post_reg")
        if m.index:
            idx_rn = GPR.get(i.reg_name(m.index))
            if idx_rn is None or idx_rn == 15:
                raise PpcFallback("mem_idx")
            idx_r = R(idx_rn)
            st, sv = mem_op.shift.type, mem_op.shift.value
            if st == ARM_SFT_LSL and 1 <= sv <= 31:
                body.append(f"\tslwi\t%r4, {idx_r}, {sv}")
                idx_r = "%r4"
            elif st:
                raise PpcFallback("mem_idx_shift")
            if m.scale < 0:
                body.append(f"\tsubf\t%r3, {idx_r}, {base_r}")
            else:
                body.append(f"\tadd\t%r3, {base_r}, {idx_r}")
            if i.writeback:
                return base_rn, "pre", None
            return None, None, None
        _addi_any(body, "%r3", base_r, m.disp)
        if i.writeback:
            return base_rn, "pre", None
        return None, None, None

    def apply_wb(base_rn, wb_kind, wb_val):
        if wb_kind == "pre":
            body.append(f"\tmr\t{R(base_rn)}, %r3")
        elif wb_kind == "post_imm":
            _addi_any(body, R(base_rn), R(base_rn), wb_val)

    idx = 0
    n_insns = len(insns)
    while idx < n_insns:
        i = insns[idx]
        if i.address in branch_targets:
            body.append(f"{L(i.address)}:")
        m = _parse_mn(i)
        ops = i.operands

        # IT blocks: skip the `it` instruction itself (Capstone annotates following insns with i.cc)
        if m.startswith("it") and all(c in "te" for c in m[2:]):
            idx += 1
            continue

        # Check fused cmp/alu + conditional branch
        if can_fuse_cmp_branch(idx):
            i1 = insns[idx + 1]
            cc1 = _cond_of_branch(_parse_mn(i1))
            tgt_lbl = L(i1.operands[0].imm & 0xFFFFFFFF)
            if m == "cmp":
                a = load_reg(ops[0], i, "%r5")
                signed_cc = cc1 in (ARM_CC_EQ, ARM_CC_NE, ARM_CC_LT, ARM_CC_LE, ARM_CC_GT, ARM_CC_GE)
                if ops[1].type == ARM_OP_IMM:
                    imm = ops[1].imm & 0xFFFFFFFF
                    if signed_cc and (imm <= 0x7FFF or imm >= 0xFFFF8000):
                        simm = imm if imm <= 0x7FFF else imm - 0x100000000
                        body.append(f"\tcmpwi\t{a}, {simm}")
                    elif (not signed_cc) and imm <= 0xFFFF:
                        body.append(f"\tcmplwi\t{a}, {imm}")
                    else:
                        _imm32(body, "%r6", imm)
                        body.append(f"\t{'cmpw' if signed_cc else 'cmplw'}\t{a}, %r6")
                else:
                    b = eval_shifter(ops[1], i, "%r6")
                    body.append(f"\t{'cmpw' if signed_cc else 'cmplw'}\t{a}, {b}")
                br = {
                    ARM_CC_EQ: "beq", ARM_CC_NE: "bne",
                    ARM_CC_LT: "blt", ARM_CC_LE: "ble", ARM_CC_GT: "bgt", ARM_CC_GE: "bge",
                    ARM_CC_HI: "bgt", ARM_CC_LS: "ble", ARM_CC_HS: "bge", ARM_CC_LO: "blt",
                }[cc1]
                body.append(f"\t{br}\t{tgt_lbl}")
                idx += 2
                continue
            elif m == "tst" and len(ops) == 2:
                a = load_reg(ops[0], i, "%r5")
                if ops[1].type == ARM_OP_IMM and (ops[1].imm & 0xFFFFFFFF) <= 0xFFFF:
                    body.append(f"\tandi.\t%r6, {a}, {ops[1].imm & 0xFFFF}")
                else:
                    b = eval_shifter(ops[1], i, "%r6")
                    body.append(f"\tand.\t%r6, {a}, {b}")
                body.append(f"\t{'beq' if cc1 == ARM_CC_EQ else 'bne'}\t{tgt_lbl}")
                idx += 2
                continue
            # For other ALU+eq/ne fusions, let normal emission run if we don't fuse, or fuse movs/ands/adds/subs
            # (simpler & bug-free: fuse cmp and tst here, which are >80% of all branches!)

        # Predicated instruction (inside an IT block): wrap with inverted conditional branch over it
        skip_lbl = None
        if i.cc not in (0, ARM_CC_AL) and _cond_of_branch(m) is None:
            skip_lbl = f"{lbl_prefix}skip_{i.address:08x}"
            emit_cond_branch(i.cc, skip_lbl, invert=True)

        need_f = live_out[idx]
        bm, sets_f = _base_mn_and_s(m)

        # ---- Branches ----
        if m == "nop" or m == "dmb" or m == "dsb" or m == "isb":
            pass
        elif m == "b":
            if not (ops and ops[0].type == ARM_OP_IMM):
                raise PpcFallback("b_nonimm")
            t = ops[0].imm & 0xFFFFFFFF
            if t in fn_addrs:
                body.append(f"\tb\t{L(t)}")
            elif t in asm_entries:
                body.append(f"\tbl\tfn_{t:08x}_asm")
                body.append(f"\tb\t{ret_lbl}")
            elif t in eset:
                body.append(f"\tlis\t%r4, fn_{t:08x}@ha")
                body.append(f"\taddi\t%r4, %r4, fn_{t:08x}@l")
                body.append(f"\tbl\tppc_call_c")
                body.append(f"\tb\t{ret_lbl}")
            else:
                _imm32(body, "%r4", t)
                body.append(f"\tbl\tppc_call_ext")
                body.append(f"\tb\t{ret_lbl}")
        elif _cond_of_branch(m) is not None:
            cc = _cond_of_branch(m)
            t = (ops[0].imm & 0xFFFFFFFF) if (ops and ops[0].type == ARM_OP_IMM) else None
            if t is None or t not in fn_addrs:
                raise PpcFallback("bcc_ext")
            emit_cond_branch(cc, L(t))
        elif m in ("cbz", "cbnz"):
            rn = reg_num(ops[0], i)
            t = (ops[1].imm & 0xFFFFFFFF) if (len(ops) > 1 and ops[1].type == ARM_OP_IMM) else None
            if rn == 15 or t is None or t not in fn_addrs:
                raise PpcFallback("cbz")
            body.append(f"\tcmpwi\t{R(rn)}, 0")
            body.append(f"\t{'beq' if m == 'cbz' else 'bne'}\t{L(t)}")
        elif m == "bl" or (m == "blx" and ops and ops[0].type == ARM_OP_IMM):
            if not (ops and ops[0].type == ARM_OP_IMM):
                raise PpcFallback("bl_nonimm")
            raw_t = ops[0].imm & 0xFFFFFFFF
            t = raw_t & ~1
            if t in setjmp_stubs:
                raise PpcFallback("setjmp")
            _imm32(body, R(14), (i.address + i.size) | 1)
            if t in asm_entries:
                body.append(f"\tbl\tfn_{t:08x}_asm")
            elif t in eset:
                body.append(f"\tlis\t%r4, fn_{t:08x}@ha")
                body.append(f"\taddi\t%r4, %r4, fn_{t:08x}@l")
                body.append(f"\tbl\tppc_call_c")
            else:
                _imm32(body, "%r4", raw_t)
                body.append(f"\tbl\tppc_call_ext")
            emit_stop_check()
        elif m == "blx":
            if ops and ops[0].type == ARM_OP_REG:
                rn = reg_num(ops[0], i)
                if rn == 15:
                    raise PpcFallback("blx_pc")
                body.append(f"\tmr\t%r4, {R(rn)}")
                _imm32(body, R(14), (i.address + i.size) | 1)
                body.append(f"\tbl\tppc_call_indirect")
                emit_stop_check()
            else:
                raise PpcFallback("blx_imm")
        elif m == "bx":
            rn = reg_num(ops[0], i)
            if rn == 14:
                if has_call:
                    body.append(f"\tb\t{ret_lbl}")
                else:
                    body.append(f"\tblr")
            elif rn == 15:
                raise PpcFallback("bx_pc")
            else:
                body.append(f"\tmr\t%r4, {R(rn)}")
                body.append(f"\tbl\tppc_call_indirect")
                body.append(f"\tb\t{ret_lbl}")

        # ---- Stack push / pop ----
        elif m == "push":
            rlist = [reg_num(o, i) for o in ops]
            nbytes = 4 * len(rlist)
            _addi_any(body, "%r3", R(13), -nbytes)
            for k, rn in enumerate(rlist):
                if k == 0:
                    body.append(f"\tstwbrx\t{R(rn)}, %r29, %r3")
                else:
                    body.append(f"\taddi\t%r4, %r3, {4 * k}")
                    body.append(f"\tstwbrx\t{R(rn)}, %r29, %r4")
            body.append(f"\tmr\t{R(13)}, %r3")
        elif m == "pop":
            rlist = [reg_num(o, i) for o in ops]
            ret_pc = False
            body.append(f"\tmr\t%r3, {R(13)}")
            _addi_any(body, R(13), R(13), 4 * len(rlist))
            for k, rn in enumerate(rlist):
                if rn == 15:
                    ret_pc = True
                    continue
                if k == 0:
                    body.append(f"\tlwbrx\t{R(rn)}, %r29, %r3")
                else:
                    body.append(f"\taddi\t%r4, %r3, {4 * k}")
                    body.append(f"\tlwbrx\t{R(rn)}, %r29, %r4")
            if ret_pc:
                if has_call:
                    body.append(f"\tb\t{ret_lbl}")
                else:
                    body.append(f"\tblr")

        # ---- LDM / STM ----
        elif m in ("ldm", "ldmia", "ldmfd", "stm", "stmia", "stmea", "stmdb", "stmfd", "ldmdb"):
            base_rn = reg_num(ops[0], i)
            rlist = [reg_num(o, i) for o in ops[1:]]
            if any(rn == 15 for rn in rlist) or base_rn == 15:
                raise PpcFallback("ldm_pc")
            nbytes = 4 * len(rlist)
            is_db = m in ("stmdb", "stmfd", "ldmdb")
            if is_db:
                _addi_any(body, "%r3", R(base_rn), -nbytes)
            else:
                body.append(f"\tmr\t%r3, {R(base_rn)}")
            is_load = m.startswith("ldm")
            if i.writeback and not is_load and base_rn in rlist:
                raise PpcFallback("stm_base_in_list")   # (2026-12-05: the written-back base was stored; C does it right)
            if i.writeback and not is_load:
                if is_db:
                    body.append(f"\tmr\t{R(base_rn)}, %r3")
                else:
                    _addi_any(body, R(base_rn), "%r3", nbytes)
            for k, rn in enumerate(rlist):
                ea_r = "%r3" if k == 0 else "%r4"
                if k > 0:
                    body.append(f"\taddi\t%r4, %r3, {4 * k}")
                if is_load:
                    body.append(f"\tlwbrx\t{R(rn)}, %r29, {ea_r}")
                else:
                    body.append(f"\tstwbrx\t{R(rn)}, %r29, {ea_r}")
            if i.writeback and is_load and base_rn not in rlist:
                if is_db:
                    body.append(f"\tmr\t{R(base_rn)}, %r3")
                else:
                    _addi_any(body, R(base_rn), "%r3", nbytes)

        # ---- Single & double loads/stores ----
        elif m in ("ldr", "ldrb", "ldrsb", "ldrh", "ldrsh"):
            rd = reg_num(ops[0], i)
            if rd == 15 or ops[1].type != ARM_OP_MEM:
                raise PpcFallback("ldr_special")
            post_op = ops[2] if len(ops) == 3 else None
            base_rn, wb_k, wb_v = emit_mem_ea(i, ops[1], post_op)
            if m == "ldr":
                body.append(f"\tlwbrx\t{R(rd)}, %r29, %r3")
            elif m == "ldrb":
                body.append(f"\tlbzx\t{R(rd)}, %r29, %r3")
            elif m == "ldrsb":
                body.append(f"\tlbzx\t{R(rd)}, %r29, %r3")
                body.append(f"\textsb\t{R(rd)}, {R(rd)}")
            elif m == "ldrh":
                body.append(f"\tlhbrx\t{R(rd)}, %r29, %r3")
            elif m == "ldrsh":
                body.append(f"\tlhbrx\t{R(rd)}, %r29, %r3")
                body.append(f"\textsh\t{R(rd)}, {R(rd)}")
            if wb_k and base_rn != rd:
                apply_wb(base_rn, wb_k, wb_v)
        elif m in ("str", "strb", "strh"):
            rs = reg_num(ops[0], i)
            if rs == 15 or ops[1].type != ARM_OP_MEM:
                raise PpcFallback("str_special")
            post_op = ops[2] if len(ops) == 3 else None
            base_rn, wb_k, wb_v = emit_mem_ea(i, ops[1], post_op)
            if m == "str":
                body.append(f"\tstwbrx\t{R(rs)}, %r29, %r3")
            elif m == "strb":
                body.append(f"\tstbx\t{R(rs)}, %r29, %r3")
            elif m == "strh":
                body.append(f"\tsthbrx\t{R(rs)}, %r29, %r3")
            if wb_k:
                apply_wb(base_rn, wb_k, wb_v)
        elif m in ("ldrd", "strd"):
            r0, r1 = reg_num(ops[0], i), reg_num(ops[1], i)
            if r0 == 15 or r1 == 15 or ops[2].type != ARM_OP_MEM:
                raise PpcFallback("ldrd_strd")
            post_op = ops[3] if len(ops) == 4 else None
            base_rn, wb_k, wb_v = emit_mem_ea(i, ops[2], post_op)
            body.append(f"\taddi\t%r4, %r3, 4")
            if m == "ldrd":
                body.append(f"\tlwbrx\t{R(r0)}, %r29, %r3")
                body.append(f"\tlwbrx\t{R(r1)}, %r29, %r4")
                if wb_k and base_rn not in (r0, r1):
                    apply_wb(base_rn, wb_k, wb_v)
            else:
                body.append(f"\tstwbrx\t{R(r0)}, %r29, %r3")
                body.append(f"\tstwbrx\t{R(r1)}, %r29, %r4")
                if wb_k:
                    apply_wb(base_rn, wb_k, wb_v)

        # ---- Moves ----
        elif m == "movw":
            rd = reg_num(ops[0], i)
            if rd == 15 or ops[1].type != ARM_OP_IMM:
                raise PpcFallback("movw")
            _imm32(body, R(rd), ops[1].imm & 0xFFFF)
        elif m == "movt":
            rd = reg_num(ops[0], i)
            if rd == 15 or ops[1].type != ARM_OP_IMM:
                raise PpcFallback("movt")
            hi = ops[1].imm & 0xFFFF
            body.append(f"\tandi.\t{R(rd)}, {R(rd)}, 0xFFFF")
            if hi:
                body.append(f"\toris\t{R(rd)}, {R(rd)}, {hi}")
        elif bm == "mov":
            rd = reg_num(ops[0], i)
            if rd == 15:
                raise PpcFallback("mov_pc")
            if ops[1].type == ARM_OP_IMM:
                _imm32(body, R(rd), ops[1].imm)
            else:
                val = eval_shifter(ops[1], i, "%r5", need_c=(sets_f and need_f))
                if val != R(rd):
                    body.append(f"\tmr\t{R(rd)}, {val}")
            if sets_f and need_f:
                emit_nz(R(rd))
                _imm_carry(f, i, ops[1], body)
        elif bm == "mvn":
            rd = reg_num(ops[0], i)
            if rd == 15:
                raise PpcFallback("mvn_pc")
            if ops[1].type == ARM_OP_IMM:
                _imm32(body, R(rd), (~ops[1].imm) & 0xFFFFFFFF)
            else:
                val = eval_shifter(ops[1], i, "%r5", need_c=(sets_f and need_f))
                body.append(f"\tnor\t{R(rd)}, {val}, {val}")
            if sets_f and need_f:
                emit_nz(R(rd))
                _imm_carry(f, i, ops[1], body)
        elif m == "adr":
            rd = reg_num(ops[0], i)
            if rd == 15 or ops[1].type != ARM_OP_IMM:
                raise PpcFallback("adr")
            _imm32(body, R(rd), ((i.address + 4) & ~3) + ops[1].imm)

        # ---- Compare / Test (non-fused) ----
        elif m == "cmp":
            if need_f:
                a = load_reg(ops[0], i, "%r5")
                b = eval_shifter(ops[1], i, "%r6")
                body.append(f"\tsubfc\t%r7, {b}, {a}")
                emit_add_flags("%r7", a, b, is_sub=True)
        elif m == "cmn":
            if need_f:
                a = load_reg(ops[0], i, "%r5")
                b = eval_shifter(ops[1], i, "%r6")
                body.append(f"\taddc\t%r7, {a}, {b}")
                emit_add_flags("%r7", a, b, is_sub=False)
        elif m == "tst":
            if need_f:
                a = load_reg(ops[0], i, "%r5")
                b = eval_shifter(ops[1], i, "%r6", need_c=True)
                body.append(f"\tand\t%r7, {a}, {b}")
                emit_nz("%r7")
                _imm_carry(f, i, ops[1], body)

        # ---- ALU: add / sub / rsb ----
        elif bm in ("add", "sub", "rsb"):
            rd = reg_num(ops[0], i)
            if rd == 15:
                raise PpcFallback("alu_pc")
            op_a = ops[1] if len(ops) == 3 else ops[0]
            op_b = ops[2] if len(ops) == 3 else ops[1]
            a = load_reg(op_a, i, "%r5")
            if sets_f and need_f:
                b = eval_shifter(op_b, i, "%r6")
                # Save inputs if rd aliases a or b
                if R(rd) == a:
                    body.append(f"\tmr\t%r8, {a}"); a = "%r8"
                if R(rd) == b:
                    body.append(f"\tmr\t%r9, {b}"); b = "%r9"
                if bm == "add":
                    body.append(f"\taddc\t{R(rd)}, {a}, {b}")
                    emit_add_flags(R(rd), a, b, is_sub=False)
                elif bm == "sub":
                    body.append(f"\tsubfc\t{R(rd)}, {b}, {a}")
                    emit_add_flags(R(rd), a, b, is_sub=True)
                else:  # rsb: b - a
                    body.append(f"\tsubfc\t{R(rd)}, {a}, {b}")
                    emit_add_flags(R(rd), b, a, is_sub=True)
            else:
                if op_b.type == ARM_OP_IMM and bm in ("add", "sub"):
                    delta = op_b.imm if bm == "add" else -op_b.imm
                    _addi_any(body, R(rd), a, delta)
                elif op_b.type == ARM_OP_IMM and bm == "rsb" and op_b.imm == 0:
                    body.append(f"\tneg\t{R(rd)}, {a}")
                else:
                    b = eval_shifter(op_b, i, "%r6")
                    if bm == "add":
                        body.append(f"\tadd\t{R(rd)}, {a}, {b}")
                    elif bm == "sub":
                        body.append(f"\tsubf\t{R(rd)}, {b}, {a}")
                    else:
                        body.append(f"\tsubf\t{R(rd)}, {a}, {b}")
        elif bm == "addw" or bm == "subw":
            rd = reg_num(ops[0], i)
            if rd == 15:
                raise PpcFallback("addw_pc")
            a = load_reg(ops[1], i, "%r5")
            delta = ops[2].imm if bm == "addw" else -ops[2].imm
            _addi_any(body, R(rd), a, delta)

        # ---- Bitwise: and / orr / eor / bic / orn ----
        elif bm in ("and", "orr", "eor", "bic", "orn"):
            rd = reg_num(ops[0], i)
            if rd == 15:
                raise PpcFallback("bit_pc")
            op_a = ops[1] if len(ops) == 3 else ops[0]
            op_b = ops[2] if len(ops) == 3 else ops[1]
            a = load_reg(op_a, i, "%r5")
            if op_b.type == ARM_OP_IMM and (op_b.imm & 0xFFFFFFFF) <= 0xFFFF and bm in ("and", "orr", "eor"):
                imm = op_b.imm & 0xFFFF
                if bm == "and":
                    body.append(f"\tandi.\t{R(rd)}, {a}, {imm}")
                elif bm == "orr":
                    body.append(f"\tori\t{R(rd)}, {a}, {imm}")
                else:
                    body.append(f"\txori\t{R(rd)}, {a}, {imm}")
            else:
                b = eval_shifter(op_b, i, "%r6", need_c=(sets_f and need_f))
                ppc_op = {"and": "and", "orr": "or", "eor": "xor", "bic": "andc", "orn": "orc"}[bm]
                body.append(f"\t{ppc_op}\t{R(rd)}, {a}, {b}")
            if sets_f and need_f:
                emit_nz(R(rd))
                _imm_carry(f, i, op_b, body)

        # ---- Shifts: lsl / lsr / asr / ror ----
        elif bm in ("lsl", "lsr", "asr", "ror"):
            rd = reg_num(ops[0], i)
            if rd == 15:
                raise PpcFallback("sh_pc")
            op_a = ops[1] if len(ops) == 3 else ops[0]
            op_b = ops[2] if len(ops) == 3 else ops[1]
            if sets_f and need_f:
                raise PpcFallback("sh_flags")   # carry out from shift
            a = load_reg(op_a, i, "%r5")
            if op_b.type == ARM_OP_IMM:
                amt = op_b.imm & 0xFF
                if amt == 0:
                    if R(rd) != a:
                        body.append(f"\tmr\t{R(rd)}, {a}")
                elif amt < 32:
                    if bm == "lsl":
                        body.append(f"\tslwi\t{R(rd)}, {a}, {amt}")
                    elif bm == "lsr":
                        body.append(f"\tsrwi\t{R(rd)}, {a}, {amt}")
                    elif bm == "asr":
                        body.append(f"\tsrawi\t{R(rd)}, {a}, {amt}")
                    else:
                        body.append(f"\trotrwi\t{R(rd)}, {a}, {amt}")
                else:
                    if bm == "asr":
                        body.append(f"\tsrawi\t{R(rd)}, {a}, 31")
                    elif bm == "ror":
                        amt32 = amt & 31
                        if amt32:
                            body.append(f"\trotrwi\t{R(rd)}, {a}, {amt32}")
                        elif R(rd) != a:
                            body.append(f"\tmr\t{R(rd)}, {a}")
                    else:
                        body.append(f"\tli\t{R(rd)}, 0")
            else:
                b = load_reg(op_b, i, "%r6")
                if bm == "ror":
                    body.append(f"\tandi.\t%r7, {b}, 31")
                    body.append(f"\tsubfic\t%r7, %r7, 32")
                    body.append(f"\trotlw\t{R(rd)}, {a}, %r7")
                else:
                    body.append(f"\tandi.\t%r7, {b}, 0xFF")
                    body.append(f"\tcmplwi\t%r7, 32")
                    body.append(f"\tble\t.+8")
                    body.append(f"\tli\t%r7, 32")
                    if bm == "lsl":
                        body.append(f"\tslw\t{R(rd)}, {a}, %r7")
                    elif bm == "lsr":
                        body.append(f"\tsrw\t{R(rd)}, {a}, %r7")
                    else:
                        body.append(f"\tsraw\t{R(rd)}, {a}, %r7")

        # ---- Multiply ----
        elif bm == "mul":
            rd = reg_num(ops[0], i)
            if rd == 15:
                raise PpcFallback("mul_pc")
            op_a = ops[1] if len(ops) == 3 else ops[0]
            op_b = ops[2] if len(ops) == 3 else ops[1]
            a = load_reg(op_a, i, "%r5")
            b = load_reg(op_b, i, "%r6")
            body.append(f"\tmullw\t{R(rd)}, {a}, {b}")
            if sets_f and need_f:
                emit_nz(R(rd))
        elif m in ("mla", "mls"):
            rd, rn, rm, ra = [reg_num(o, i) for o in ops[:4]]
            if 15 in (rd, rn, rm, ra):
                raise PpcFallback("mla_pc")
            body.append(f"\tmullw\t%r5, {R(rn)}, {R(rm)}")
            if m == "mla":
                body.append(f"\tadd\t{R(rd)}, %r5, {R(ra)}")
            else:
                body.append(f"\tsubf\t{R(rd)}, %r5, {R(ra)}")

        # ---- Sign/Zero Extend & Bitfields ----
        elif m in ("uxtb", "uxth", "sxtb", "sxth"):
            rd = reg_num(ops[0], i)
            if rd == 15 or len(ops) != 2 or ops[1].shift.type:
                raise PpcFallback("ext")
            a = load_reg(ops[1], i, "%r5")
            if m == "uxtb":
                body.append(f"\tandi.\t{R(rd)}, {a}, 0xFF")
            elif m == "uxth":
                body.append(f"\tandi.\t{R(rd)}, {a}, 0xFFFF")
            elif m == "sxtb":
                body.append(f"\textsb\t{R(rd)}, {a}")
            else:
                body.append(f"\textsh\t{R(rd)}, {a}")
        elif m in ("ubfx", "sbfx"):
            rd = reg_num(ops[0], i)
            if rd == 15:
                raise PpcFallback("bfx")
            a = load_reg(ops[1], i, "%r5")
            lsb, wid = ops[2].imm, ops[3].imm
            if not (0 <= lsb < 32 and 1 <= wid <= 32 - lsb):
                raise PpcFallback("bfx_range")
            if m == "ubfx":
                # (a >> lsb) & ((1 << wid) - 1) -> rlwinm rD, rA, (32 - lsb) & 31, 32 - wid, 31
                body.append(f"\trlwinm\t{R(rd)}, {a}, {(32 - lsb) & 31}, {32 - wid}, 31")
            else:
                shl = 32 - lsb - wid
                if shl:
                    body.append(f"\tslwi\t{R(rd)}, {a}, {shl}")
                elif R(rd) != a:
                    body.append(f"\tmr\t{R(rd)}, {a}")
                if 32 - wid:
                    body.append(f"\tsrawi\t{R(rd)}, {R(rd)}, {32 - wid}")
        elif m == "bfi":
            rd = reg_num(ops[0], i)
            if rd == 15:
                raise PpcFallback("bfi")
            a = load_reg(ops[1], i, "%r5")
            lsb, wid = ops[2].imm, ops[3].imm
            if not (0 <= lsb < 32 and 1 <= wid <= 32 - lsb):
                raise PpcFallback("bfi_range")
            # rlwimi rD, rA, lsb, 32 - lsb - wid, 31 - lsb
            body.append(f"\trlwimi\t{R(rd)}, {a}, {lsb}, {32 - lsb - wid}, {31 - lsb}")
        elif m == "bfc":
            rd = reg_num(ops[0], i)
            if rd == 15:
                raise PpcFallback("bfc")
            lsb, wid = ops[1].imm, ops[2].imm
            mask = (~(((1 << wid) - 1) << lsb)) & 0xFFFFFFFF
            _imm32(body, "%r5", mask)
            body.append(f"\tand\t{R(rd)}, {R(rd)}, %r5")
        elif m == "clz":
            rd, rm = reg_num(ops[0], i), reg_num(ops[1], i)
            if 15 in (rd, rm):
                raise PpcFallback("clz")
            body.append(f"\tcntlzw\t{R(rd)}, {R(rm)}")
        elif m == "rev":
            rd, rm = reg_num(ops[0], i), reg_num(ops[1], i)
            if 15 in (rd, rm):
                raise PpcFallback("rev")
            body.append(f"\trotlwi\t%r5, {R(rm)}, 24")
            body.append(f"\trlwimi\t%r5, {R(rm)}, 8, 8, 15")
            body.append(f"\trlwimi\t%r5, {R(rm)}, 8, 24, 31")
            body.append(f"\tmr\t{R(rd)}, %r5")
        elif m in ("smull", "umull"):
            rlo, rhi, rn, rm = [reg_num(o, i) for o in ops[:4]]
            if 15 in (rlo, rhi, rn, rm):
                raise PpcFallback("mull")
            body.append(f"\tmullw\t%r5, {R(rn)}, {R(rm)}")
            body.append(f"\t{'mulhw' if m == 'smull' else 'mulhwu'}\t%r6, {R(rn)}, {R(rm)}")
            body.append(f"\tmr\t{R(rlo)}, %r5")
            body.append(f"\tmr\t{R(rhi)}, %r6")

        # ---- VFP Load / Store / Push / Pop / LDM / STM ----
        elif m == "vldr":
            vr = _vfp_reg(ops[0], i)
            if not vr or vr[0] not in ("s", "d") or ops[1].type != ARM_OP_MEM:
                raise PpcFallback("vldr")
            emit_mem_ea(i, ops[1])
            if vr[0] == "s":
                body.append(f"\tlwbrx\t%r4, %r29, %r3")
                body.append(f"\tstw\t%r4, {S_OFF(vr[1])}(%r30)")
            else:
                body.append(f"\tlwbrx\t%r4, %r29, %r3")
                body.append(f"\taddi\t%r5, %r3, 4")
                body.append(f"\tlwbrx\t%r6, %r29, %r5")
                body.append(f"\tstw\t%r4, {D_OFF(vr[1]) + 4}(%r30)")
                body.append(f"\tstw\t%r6, {D_OFF(vr[1])}(%r30)")
        elif m == "vstr":
            vr = _vfp_reg(ops[0], i)
            if not vr or vr[0] not in ("s", "d") or ops[1].type != ARM_OP_MEM:
                raise PpcFallback("vstr")
            emit_mem_ea(i, ops[1])
            if vr[0] == "s":
                body.append(f"\tlwz\t%r4, {S_OFF(vr[1])}(%r30)")
                body.append(f"\tstwbrx\t%r4, %r29, %r3")
            else:
                body.append(f"\tlwz\t%r4, {D_OFF(vr[1]) + 4}(%r30)")
                body.append(f"\tlwz\t%r6, {D_OFF(vr[1])}(%r30)")
                body.append(f"\tstwbrx\t%r4, %r29, %r3")
                body.append(f"\taddi\t%r5, %r3, 4")
                body.append(f"\tstwbrx\t%r6, %r29, %r5")
        elif m in ("vpush", "vpop"):
            vlist = [_vfp_reg(o, i) for o in ops]
            if not vlist or any(v is None or v[0] not in ("s", "d") for v in vlist):
                raise PpcFallback(m)
            kind = vlist[0][0]
            esz = 4 if kind == "s" else 8
            nbytes = esz * len(vlist)
            if m == "vpush":
                _addi_any(body, "%r3", R(13), -nbytes)
                body.append(f"\tmr\t{R(13)}, %r3")
            else:
                body.append(f"\tmr\t%r3, {R(13)}")
                _addi_any(body, R(13), R(13), nbytes)
            for k, (vk, vn) in enumerate(vlist):
                off = k * esz
                if vk == "s":
                    ea_r = "%r3" if off == 0 else "%r4"
                    if off:
                        body.append(f"\taddi\t%r4, %r3, {off}")
                    if m == "vpush":
                        body.append(f"\tlwz\t%r5, {S_OFF(vn)}(%r30)")
                        body.append(f"\tstwbrx\t%r5, %r29, {ea_r}")
                    else:
                        body.append(f"\tlwbrx\t%r5, %r29, {ea_r}")
                        body.append(f"\tstw\t%r5, {S_OFF(vn)}(%r30)")
                else:
                    ea0 = "%r3" if off == 0 else "%r4"
                    if off:
                        body.append(f"\taddi\t%r4, %r3, {off}")
                    body.append(f"\taddi\t%r5, %r3, {off + 4}")
                    if m == "vpush":
                        body.append(f"\tlwz\t%r6, {D_OFF(vn) + 4}(%r30)")
                        body.append(f"\tlwz\t%r7, {D_OFF(vn)}(%r30)")
                        body.append(f"\tstwbrx\t%r6, %r29, {ea0}")
                        body.append(f"\tstwbrx\t%r7, %r29, %r5")
                    else:
                        body.append(f"\tlwbrx\t%r6, %r29, {ea0}")
                        body.append(f"\tlwbrx\t%r7, %r29, %r5")
                        body.append(f"\tstw\t%r6, {D_OFF(vn) + 4}(%r30)")
                        body.append(f"\tstw\t%r7, {D_OFF(vn)}(%r30)")
        elif m in ("vldmia", "vstmia", "vldmdb", "vstmdb"):
            base_rn = reg_num(ops[0], i)
            vlist = [_vfp_reg(o, i) for o in ops[1:]]
            if base_rn == 15 or not vlist or any(v is None or v[0] not in ("s", "d") for v in vlist):
                raise PpcFallback(m)
            kind = vlist[0][0]
            esz = 4 if kind == "s" else 8
            nbytes = esz * len(vlist)
            is_db = m.endswith("db")
            is_ld = m.startswith("vldm")
            if is_db:
                _addi_any(body, "%r3", R(base_rn), -nbytes)
            else:
                body.append(f"\tmr\t%r3, {R(base_rn)}")
            for k, (vk, vn) in enumerate(vlist):
                off = k * esz
                if vk == "s":
                    ea_r = "%r3" if off == 0 else "%r4"
                    if off:
                        body.append(f"\taddi\t%r4, %r3, {off}")
                    if is_ld:
                        body.append(f"\tlwbrx\t%r5, %r29, {ea_r}")
                        body.append(f"\tstw\t%r5, {S_OFF(vn)}(%r30)")
                    else:
                        body.append(f"\tlwz\t%r5, {S_OFF(vn)}(%r30)")
                        body.append(f"\tstwbrx\t%r5, %r29, {ea_r}")
                else:
                    ea0 = "%r3" if off == 0 else "%r4"
                    if off:
                        body.append(f"\taddi\t%r4, %r3, {off}")
                    body.append(f"\taddi\t%r5, %r3, {off + 4}")
                    if is_ld:
                        body.append(f"\tlwbrx\t%r6, %r29, {ea0}")
                        body.append(f"\tlwbrx\t%r7, %r29, %r5")
                        body.append(f"\tstw\t%r6, {D_OFF(vn) + 4}(%r30)")
                        body.append(f"\tstw\t%r7, {D_OFF(vn)}(%r30)")
                    else:
                        body.append(f"\tlwz\t%r6, {D_OFF(vn) + 4}(%r30)")
                        body.append(f"\tlwz\t%r7, {D_OFF(vn)}(%r30)")
                        body.append(f"\tstwbrx\t%r6, %r29, {ea0}")
                        body.append(f"\tstwbrx\t%r7, %r29, %r5")
            if i.writeback:
                if is_db:
                    body.append(f"\tmr\t{R(base_rn)}, %r3")
                else:
                    _addi_any(body, R(base_rn), "%r3", nbytes)

        # ---- VFP Moves ----
        elif m in ("vmov", "vmov.f32", "vmov.f64"):
            if len(ops) == 2:
                v0, v1 = _vfp_reg(ops[0], i), _vfp_reg(ops[1], i)
                if v0 and v0[0] == "s" and ops[1].type == ARM_OP_FP:
                    bits = struct.unpack("<I", struct.pack("<f", ops[1].fp))[0]
                    _imm32(body, "%r4", bits)
                    body.append(f"\tstw\t%r4, {S_OFF(v0[1])}(%r30)")
                elif v0 and v0[0] == "d" and ops[1].type == ARM_OP_FP and m == "vmov.f32":
                    # NEON vmov.f32 dN, #imm: both float lanes (2026-12-05: written as one double -- 1.0 became 1.875, 0.0)
                    _imm32(body, "%r4", struct.unpack("<I", struct.pack("<f", ops[1].fp))[0])
                    body.append(f"\tstw\t%r4, {D_OFF(v0[1]) + 4}(%r30)")
                    body.append(f"\tstw\t%r4, {D_OFF(v0[1])}(%r30)")
                elif v0 and v0[0] == "d" and ops[1].type == ARM_OP_FP:
                    lo, hi = struct.unpack("<II", struct.pack("<d", ops[1].fp))
                    _imm32(body, "%r4", lo)
                    _imm32(body, "%r5", hi)
                    body.append(f"\tstw\t%r4, {D_OFF(v0[1]) + 4}(%r30)")
                    body.append(f"\tstw\t%r5, {D_OFF(v0[1])}(%r30)")
                elif v0 and v1 and v0[0] == "s" and v1[0] == "s":
                    body.append(f"\tlwz\t%r4, {S_OFF(v1[1])}(%r30)")
                    body.append(f"\tstw\t%r4, {S_OFF(v0[1])}(%r30)")
                elif v0 and v1 and v0[0] == "d" and v1[0] == "d":
                    body.append(f"\tlfd\t%f0, {D_OFF(v1[1])}(%r30)")
                    body.append(f"\tstfd\t%f0, {D_OFF(v0[1])}(%r30)")
                elif v0 and v0[0] == "s" and ops[1].type == ARM_OP_REG:
                    rn = reg_num(ops[1], i)
                    if rn == 15:
                        raise PpcFallback("vmov_pc")
                    body.append(f"\tstw\t{R(rn)}, {S_OFF(v0[1])}(%r30)")
                elif v1 and v1[0] == "s" and ops[0].type == ARM_OP_REG:
                    rn = reg_num(ops[0], i)
                    if rn == 15:
                        raise PpcFallback("vmov_pc")
                    body.append(f"\tlwz\t{R(rn)}, {S_OFF(v1[1])}(%r30)")
                else:
                    raise PpcFallback(m)
            elif len(ops) == 3 and m == "vmov":
                # vmov dN, rA, rB  or  vmov rA, rB, dN
                v0, v2 = _vfp_reg(ops[0], i), _vfp_reg(ops[2], i)
                if v0 and v0[0] == "d":
                    ra, rb = reg_num(ops[1], i), reg_num(ops[2], i)
                    if 15 in (ra, rb):
                        raise PpcFallback("vmov3_pc")
                    body.append(f"\tstw\t{R(ra)}, {D_OFF(v0[1]) + 4}(%r30)")
                    body.append(f"\tstw\t{R(rb)}, {D_OFF(v0[1])}(%r30)")
                elif v2 and v2[0] == "d":
                    ra, rb = reg_num(ops[0], i), reg_num(ops[1], i)
                    if 15 in (ra, rb):
                        raise PpcFallback("vmov3_pc")
                    body.append(f"\tlwz\t{R(ra)}, {D_OFF(v2[1]) + 4}(%r30)")
                    body.append(f"\tlwz\t{R(rb)}, {D_OFF(v2[1])}(%r30)")
                else:
                    raise PpcFallback("vmov3")
            else:
                raise PpcFallback(m)

        # ---- VFP Scalar Arithmetic (.f32 / .f64) ----
        elif m in ("vadd.f32", "vsub.f32", "vmul.f32", "vdiv.f32", "vmla.f32", "vmls.f32",
                   "vnmla.f32", "vnmls.f32", "vnmul.f32",
                   "vadd.f64", "vsub.f64", "vmul.f64", "vdiv.f64", "vmla.f64", "vmls.f64",
                   "vnmla.f64", "vnmls.f64", "vnmul.f64"):
            is_f64 = m.endswith(".f64")
            v0, v1, v2 = _vfp_reg(ops[0], i), _vfp_reg(ops[1], i), _vfp_reg(ops[2], i)
            want = "d" if is_f64 else "s"
            if not (v0 and v1 and v2 and v0[0] == want and v1[0] == want and v2[0] == want):
                raise PpcFallback(m)   # NEON q/d .f32 goes to Phase 3
            ld, st = ("lfd", "stfd") if is_f64 else ("lfs", "stfs")
            off = D_OFF if is_f64 else S_OFF
            sfx = "" if is_f64 else "s"
            op_name = m.split(".")[0]
            body.append(f"\t{ld}\t%f1, {off(v1[1])}(%r30)")
            body.append(f"\t{ld}\t%f2, {off(v2[1])}(%r30)")
            if op_name == "vadd":
                body.append(f"\tfadd{sfx}\t%f0, %f1, %f2")
            elif op_name == "vsub":
                body.append(f"\tfsub{sfx}\t%f0, %f1, %f2")
            elif op_name == "vmul":
                body.append(f"\tfmul{sfx}\t%f0, %f1, %f2")
            elif op_name == "vnmul":
                body.append(f"\tfmul{sfx}\t%f0, %f1, %f2")
                body.append(f"\tfneg\t%f0, %f0")
            elif op_name == "vdiv":
                body.append(f"\tfdiv{sfx}\t%f0, %f1, %f2")
            elif op_name == "vmla":
                body.append(f"\tfmul{sfx}\t%f0, %f1, %f2")
                body.append(f"\t{ld}\t%f3, {off(v0[1])}(%r30)")
                body.append(f"\tfadd{sfx}\t%f0, %f3, %f0")
            elif op_name == "vmls":
                body.append(f"\tfmul{sfx}\t%f0, %f1, %f2")
                body.append(f"\t{ld}\t%f3, {off(v0[1])}(%r30)")
                body.append(f"\tfsub{sfx}\t%f0, %f3, %f0")
            elif op_name == "vnmla":
                body.append(f"\tfmul{sfx}\t%f0, %f1, %f2")
                body.append(f"\t{ld}\t%f3, {off(v0[1])}(%r30)")
                body.append(f"\tfadd{sfx}\t%f0, %f3, %f0")
                body.append(f"\tfneg\t%f0, %f0")
            else:  # vnmls: a*b - d
                body.append(f"\tfmul{sfx}\t%f0, %f1, %f2")
                body.append(f"\t{ld}\t%f3, {off(v0[1])}(%r30)")
                body.append(f"\tfsub{sfx}\t%f0, %f0, %f3")
            body.append(f"\t{st}\t%f0, {off(v0[1])}(%r30)")
        elif m in ("vneg.f32", "vabs.f32", "vneg.f64", "vabs.f64"):
            is_f64 = m.endswith(".f64")
            v0, v1 = _vfp_reg(ops[0], i), _vfp_reg(ops[1], i)
            want = "d" if is_f64 else "s"
            if not (v0 and v1 and v0[0] == want and v1[0] == want):
                raise PpcFallback(m)
            if not is_f64:
                body.append(f"\tlwz\t%r4, {S_OFF(v1[1])}(%r30)")
                if m.startswith("vneg"):
                    body.append(f"\txoris\t%r4, %r4, 0x8000")
                else:
                    body.append(f"\trlwinm\t%r4, %r4, 0, 1, 31")
                body.append(f"\tstw\t%r4, {S_OFF(v0[1])}(%r30)")
            else:
                body.append(f"\tlwz\t%r4, {D_OFF(v1[1]) + 4}(%r30)")
                body.append(f"\tlwz\t%r5, {D_OFF(v1[1])}(%r30)")
                if m.startswith("vneg"):
                    body.append(f"\txoris\t%r5, %r5, 0x8000")
                else:
                    body.append(f"\trlwinm\t%r5, %r5, 0, 1, 31")
                body.append(f"\tstw\t%r4, {D_OFF(v0[1]) + 4}(%r30)")
                body.append(f"\tstw\t%r5, {D_OFF(v0[1])}(%r30)")

        # ---- VFP Compare & VMRS ----
        elif m in ("vcmp.f32", "vcmpe.f32", "vcmp.f64", "vcmpe.f64"):
            is_f64 = m.endswith(".f64")
            v0 = _vfp_reg(ops[0], i)
            want = "d" if is_f64 else "s"
            if not (v0 and v0[0] == want):
                raise PpcFallback(m)
            ld = "lfd" if is_f64 else "lfs"
            off = D_OFF if is_f64 else S_OFF
            body.append(f"\t{ld}\t%f1, {off(v0[1])}(%r30)")
            if ops[1].type == ARM_OP_FP and ops[1].fp == 0.0:
                body.append(f"\tlis\t%r4, ppc_d_zero@ha")
                body.append(f"\tlfd\t%f2, ppc_d_zero@l(%r4)")
            else:
                v1 = _vfp_reg(ops[1], i)
                if not (v1 and v1[0] == want):
                    raise PpcFallback(m)
                body.append(f"\t{ld}\t%f2, {off(v1[1])}(%r30)")
            # Map CR0 (lt=8, gt=4, eq=2, un=1) to ARM FPSCR NZCV in top 4 bits (344(%r30)):
            # lt -> 0x80000000, gt -> 0x20000000, eq -> 0x60000000, un -> 0x30000000
            l_lt = f"{lbl_prefix}vc_lt_{i.address:08x}"
            l_gt = f"{lbl_prefix}vc_gt_{i.address:08x}"
            l_eq = f"{lbl_prefix}vc_eq_{i.address:08x}"
            l_dn = f"{lbl_prefix}vc_dn_{i.address:08x}"
            body.append(f"\tfcmpu\t%cr0, %f1, %f2")
            body.append(f"\tblt\t{l_lt}")
            body.append(f"\tbgt\t{l_gt}")
            body.append(f"\tbeq\t{l_eq}")
            body.append(f"\tlis\t%r4, 0x3000")
            body.append(f"\tb\t{l_dn}")
            body.append(f"{l_lt}:\tlis\t%r4, -0x8000")
            body.append(f"\tb\t{l_dn}")
            body.append(f"{l_gt}:\tlis\t%r4, 0x2000")
            body.append(f"\tb\t{l_dn}")
            body.append(f"{l_eq}:\tlis\t%r4, 0x6000")
            body.append(f"{l_dn}:\tlwz\t%r5, 344(%r30)")
            body.append(f"\trlwinm\t%r5, %r5, 0, 4, 31")
            body.append(f"\tor\t%r5, %r5, %r4")
            body.append(f"\tstw\t%r5, 344(%r30)")
        elif m == "vmrs":
            if "apsr_nzcv" in i.op_str.lower():
                body.append(f"\tlwz\t%r4, 344(%r30)")
                body.append(f"\trlwinm\t%r5, %r4, 1, 31, 31")
                body.append(f"\tstw\t%r5, 64(%r30)")
                body.append(f"\trlwinm\t%r5, %r4, 2, 31, 31")
                body.append(f"\tstw\t%r5, 68(%r30)")
                body.append(f"\trlwinm\t%r5, %r4, 3, 31, 31")
                body.append(f"\tstw\t%r5, 72(%r30)")
                body.append(f"\trlwinm\t%r5, %r4, 4, 31, 31")
                body.append(f"\tstw\t%r5, 76(%r30)")
            else:
                raise PpcFallback("vmrs")

        # ---- VFP Scalar Conversions ----
        elif m in ("vcvt.f32.f64", "vcvt.f64.f32", "vcvt.s32.f32", "vcvt.f32.s32", "vcvt.f32.u32",
                   "vcvt.s32.f64", "vcvt.f64.s32", "vcvt.f64.u32") and len(ops) == 2:
            v0, v1 = _vfp_reg(ops[0], i), _vfp_reg(ops[1], i)
            if not (v0 and v1):
                raise PpcFallback(m)
            if m == "vcvt.f32.f64" and v0[0] == "s" and v1[0] == "d":
                body.append(f"\tlfd\t%f1, {D_OFF(v1[1])}(%r30)")
                body.append(f"\tfrsp\t%f0, %f1")
                body.append(f"\tstfs\t%f0, {S_OFF(v0[1])}(%r30)")
            elif m == "vcvt.f64.f32" and v0[0] == "d" and v1[0] == "s":
                body.append(f"\tlfs\t%f0, {S_OFF(v1[1])}(%r30)")
                body.append(f"\tstfd\t%f0, {D_OFF(v0[1])}(%r30)")
            elif m in ("vcvt.s32.f32", "vcvt.s32.f64") and v0[0] == "s" and v1[0] == ("s" if m.endswith("f32") else "d"):
                ld, off = ("lfs", S_OFF) if m.endswith("f32") else ("lfd", D_OFF)
                l_nan = f"{lbl_prefix}cnan_{i.address:08x}"
                l_dn = f"{lbl_prefix}cdn_{i.address:08x}"
                body.append(f"\t{ld}\t%f1, {off(v1[1])}(%r30)")
                body.append(f"\tfcmpu\t%cr0, %f1, %f1")
                body.append(f"\tbun\t{l_nan}")
                body.append(f"\tfctiwz\t%f0, %f1")
                body.append(f"\tstfd\t%f0, 8(%r1)")
                body.append(f"\tlwz\t%r4, 12(%r1)")
                body.append(f"\tb\t{l_dn}")
                body.append(f"{l_nan}:\tli\t%r4, 0")
                body.append(f"{l_dn}:\tstw\t%r4, {S_OFF(v0[1])}(%r30)")
            elif m in ("vcvt.f32.s32", "vcvt.f32.u32", "vcvt.f64.s32", "vcvt.f64.u32") and v1[0] == "s" and v0[0] == ("s" if ".f32." in m else "d"):
                is_s = m.endswith(".s32")
                to_f32 = ".f32." in m
                sym = "ppc_d_2p52_s32" if is_s else "ppc_d_2p52_u32"
                body.append(f"\tlwz\t%r4, {S_OFF(v1[1])}(%r30)")
                if is_s:
                    body.append(f"\txoris\t%r4, %r4, 0x8000")
                body.append(f"\tlis\t%r5, 0x4330")
                body.append(f"\tstw\t%r5, 8(%r1)")
                body.append(f"\tstw\t%r4, 12(%r1)")
                body.append(f"\tlfd\t%f1, 8(%r1)")
                body.append(f"\tlis\t%r5, {sym}@ha")
                body.append(f"\tlfd\t%f2, {sym}@l(%r5)")
                body.append(f"\tfsub\t%f0, %f1, %f2")
                if to_f32:
                    body.append(f"\tfrsp\t%f0, %f0")
                    body.append(f"\tstfs\t%f0, {S_OFF(v0[1])}(%r30)")
                else:
                    body.append(f"\tstfd\t%f0, {D_OFF(v0[1])}(%r30)")
            else:
                raise PpcFallback(m)
        else:
            raise PpcFallback(m)

        if skip_lbl:
            body.append(f"{skip_lbl}:")
        idx += 1

    # Assemble complete function with C wrapper + fast ASM entry
    out = [
        f"\t.section .text.{fn_name},\"ax\",@progbits",
        f"\t.align 2",
        f"\t.globl {fn_name}",
        f"\t.type {fn_name}, @function",
        f"{fn_name}:",
        f"\tlis\t%r4, {fn_name}_asm@ha",
        f"\taddi\t%r4, %r4, {fn_name}_asm@l",
        f"\tb\tppc_enter_asm",
        f"\t.globl {fn_name}_asm",
        f"\t.type {fn_name}_asm, @function",
        f"{fn_name}_asm:",
        # -DRECOMP_FPROF: what rt.h's ENTER does for a C function -- without it the profiler books this function's time
        # to its C caller. Its own 16-byte frame holds the caller's name; Cpu.prof_fn is at 352 (checked in rt.h)
        "#ifdef RECOMP_FPROF",
        "\tstwu\t%r1, -16(%r1)",
        "\tlwz\t%r11, 352(%r30)",
        "\tstw\t%r11, 8(%r1)",
        f"\tlis\t%r11, 0x{f.entry >> 16:x}",
        f"\tori\t%r11, %r11, 0x{f.entry & 0xffff:x}",
        "\tstw\t%r11, 352(%r30)",
        "#endif",
    ]
    if has_call:
        out += [
            f"\tmflr\t%r0",
            f"\tstwu\t%r1, -16(%r1)",
            f"\tstw\t%r0, 20(%r1)",
        ]
    for line in body:   # (a leaf's early return: with the profiler it has to go through the epilogue too)
        if line == "	blr":
            out += ["#ifdef RECOMP_FPROF", f"	b	{ret_lbl}", "#else", line, "#endif"]
        else:
            out.append(line)
    out.append(f"{ret_lbl}:")
    if has_call:
        out += [
            f"\tlwz\t%r0, 20(%r1)",
            f"\taddi\t%r1, %r1, 16",
            f"\tmtlr\t%r0",
        ]
    out += [
        "#ifdef RECOMP_FPROF",
        "\tlwz\t%r11, 8(%r1)",
        "\tstw\t%r11, 352(%r30)",
        "\taddi\t%r1, %r1, 16",
        "#endif",
        "\tblr",
    ]
    return out
