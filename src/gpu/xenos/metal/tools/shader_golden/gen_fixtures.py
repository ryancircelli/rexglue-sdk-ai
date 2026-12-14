#!/usr/bin/env python3
# SPDX-License-Identifier: 0BSD
"""Writes the synthetic Xenos microcode fixtures of the Metal shader translation golden test.

Every fixture is assembled here from the documented instruction layouts (include/rex/xenos/ucode.h),
so no game-derived shader is involved. Output is little-endian dwords, named <name>.bin.vert or
<name>.bin.frag (msl_xlate_tool picks the shader type from the extension).

  gen_fixtures.py <out dir>
"""
import pathlib
import struct
import sys

# Control flow opcodes.
CF_NOP, CF_EXEC, CF_EXEC_END, CF_COND_EXEC, CF_COND_EXEC_END = 0, 1, 2, 3, 4
CF_COND_EXEC_PRED, CF_COND_EXEC_PRED_END, CF_LOOP_START, CF_LOOP_END = 5, 6, 7, 8
CF_COND_CALL, CF_RETURN, CF_COND_JMP, CF_ALLOC = 9, 10, 11, 12

ALLOC_VS_POSITION, ALLOC_INTERPOLATORS, ALLOC_MEMORY = 1, 2, 3

# ALU vector opcodes.
V_ADD, V_MUL, V_MAX, V_SEQ, V_SGT, V_TRUNC, V_FLOOR, V_MAD, V_CNDEQ = 0, 1, 2, 4, 5, 9, 10, 11, 12
V_DP4, V_DP3, V_CUBE, V_KILLEQ, V_MAXA = 15, 16, 18, 24, 29
# ALU scalar opcodes.
S_ADDS, S_MULS, S_MAXS, S_FRCS, S_EXP, S_LOG, S_RCP, S_RSQ = 0, 2, 5, 11, 14, 16, 19, 22
S_SETPEQ, S_SETPGT, S_KILLSEQ, S_SQRT, S_SIN, S_COS, S_RETAIN_PREV = 27, 29, 35, 40, 48, 49, 50

# Export registers.
E_VS_INTERP0, E_VS_POSITION, E_VS_POINT_SIZE = 0, 62, 63
E_PS_COLOR0, E_PS_DEPTH = 0, 61
E_ADDRESS, E_DATA0 = 32, 33

# Fetch.
F_VFETCH, F_TFETCH, F_GET_COMPUTED_LOD, F_GET_GRADIENTS, F_GET_WEIGHTS = 0, 1, 17, 18, 19
F_SET_LOD, F_SET_GRAD_H, F_SET_GRAD_V = 24, 25, 26
DIM_1D, DIM_2D, DIM_3D, DIM_CUBE = 0, 1, 2, 3
VF_8_8_8_8, VF_32_32_FLOAT, VF_32_32_32_32_FLOAT, VF_32_32_32_FLOAT = 6, 37, 38, 57
FILTER_POINT, FILTER_LINEAR, FILTER_FETCH_CONST = 0, 1, 3
ANISO_FETCH_CONST = 7

IDENTITY = 0  # ALU swizzles are component relative.
DST_XYZW = 0o3210  # Fetch destination swizzles are 3 bits per component.
DST_XY01 = 0o5410
DST_X = 0o7770


def swz(spec):
    """Component relative ALU swizzle from a 4-letter absolute swizzle such as 'xyzw' or 'xxxx'."""
    value = 0
    for i, c in enumerate(spec):
        value |= (("xyzw".index(c) - i) & 3) << (i * 2)
    return value


class Cf:
    """One 48-bit control flow instruction: a low dword and a high 16-bit half."""

    def __init__(self, lo, hi):
        self.lo, self.hi = lo & 0xFFFFFFFF, hi & 0xFFFF


def exec_(opcode, address, count, sequence, clean=True):
    return Cf(address | (count << 12) | (sequence << 16), (int(clean) << 9) | (opcode << 12))


def cond_exec(opcode, address, count, sequence, bool_address, condition):
    return Cf(address | (count << 12) | (sequence << 16),
              (bool_address << 2) | (condition << 10) | (opcode << 12))


def cond_exec_pred(opcode, address, count, sequence, condition):
    return Cf(address | (count << 12) | (sequence << 16), (condition << 10) | (opcode << 12))


def loop_start(address, loop_id):
    return Cf(address | (loop_id << 16), CF_LOOP_START << 12)


def loop_end(address, loop_id):
    return Cf(address | (loop_id << 16), CF_LOOP_END << 12)


def cond_call(address, bool_address, condition, unconditional=False):
    return Cf(address | (int(unconditional) << 13),
              (bool_address << 2) | (condition << 10) | (CF_COND_CALL << 12))


def cond_jmp(address, bool_address, condition, unconditional=False, predicated=False):
    return Cf(address | (int(unconditional) << 13) | (int(predicated) << 14),
              (bool_address << 2) | (condition << 10) | (CF_COND_JMP << 12))


def ret():
    return Cf(0, CF_RETURN << 12)


def alloc(alloc_type, size):
    return Cf(size, (alloc_type << 9) | (CF_ALLOC << 12))


def nop():
    return Cf(0, 0)


def seq(*kinds):
    """Sequence bits: 'a' ALU, 'f' fetch, 'A'/'F' serialized."""
    value = 0
    for i, k in enumerate(kinds):
        value |= ({"a": 0, "f": 1, "A": 2, "F": 3}[k]) << (i * 2)
    return value


def alu(vop=V_MAX, vdst=0, vmask=0, sop=S_RETAIN_PREV, sdst=0, smask=0, export=False,
        src1=(0, True), src2=(0, True), src3=(0, True), swz1=IDENTITY, swz2=IDENTITY, swz3=IDENTITY,
        neg=(0, 0, 0), vclamp=False, sclamp=False, predicated=False, pred_condition=False):
    """ALU instruction. srcN is (register, is_temporary); constants are float constant indices."""
    w0 = (vdst | (sdst << 8) | (int(export) << 15) | (vmask << 16) | (smask << 20)
          | (int(vclamp) << 24) | (int(sclamp) << 25) | (sop << 26))
    w1 = (swz3 | (swz2 << 8) | (swz1 << 16) | (neg[2] << 24) | (neg[1] << 25) | (neg[0] << 26)
          | (int(pred_condition) << 27) | (int(predicated) << 28))
    w2 = (src3[0] | (src2[0] << 8) | (src1[0] << 16) | (vop << 24) | (int(src3[1]) << 29)
          | (int(src2[1]) << 30) | (int(src1[1]) << 31))
    return [w0, w1, w2]


def vfetch(dst, src, const_index, const_sel, fmt, offset, stride, dst_swz=DST_XYZW, mini=False,
           signed=False, integer=False, src_swz=0):
    w0 = (F_VFETCH | (src << 5) | (dst << 12) | (1 << 19) | (const_index << 20) | (const_sel << 25)
          | (src_swz << 30))
    w1 = (dst_swz | (int(signed) << 12) | (int(integer) << 13) | (fmt << 16) | (int(mini) << 30))
    w2 = (stride & 0xFF) | ((offset & 0x7FFFFF) << 8)
    return [w0, w1, w2]


def tfetch(dst, src, const_index, dim, opcode=F_TFETCH, dst_swz=DST_XYZW, src_swz=0,
           mag=FILTER_FETCH_CONST, min_=FILTER_FETCH_CONST, mip=FILTER_FETCH_CONST,
           aniso=ANISO_FETCH_CONST, comp_lod=True, reg_lod=False, reg_gradients=False, lod_bias=0,
           offsets=(0, 0, 0), valid_only=True, unnormalized=False, predicated=False,
           pred_condition=False):
    w0 = (opcode | (src << 5) | (dst << 12) | (int(valid_only) << 19) | (const_index << 20)
          | (int(unnormalized) << 25) | (src_swz << 26))
    w1 = (dst_swz | (mag << 12) | (min_ << 14) | (mip << 16) | (aniso << 18)
          | (FILTER_FETCH_CONST << 24) | (FILTER_FETCH_CONST << 26) | (int(comp_lod) << 28)
          | (int(reg_lod) << 29) | (int(predicated) << 31))
    w2 = (int(reg_gradients) | ((lod_bias & 0x7F) << 2) | (dim << 14) | ((offsets[0] & 0x1F) << 16)
          | ((offsets[1] & 0x1F) << 21) | ((offsets[2] & 0x1F) << 26) | (int(pred_condition) << 31))
    return [w0, w1, w2]


def assemble(cfs, instructions):
    """Packs control flow pairs followed by the 3-dword ALU and fetch instructions.

    Exec addresses count 3-dword slots from the shader start, so the first instruction is at
    len(pairs). Callers pass addresses relative to the instruction block via the 'I' offset.
    """
    if len(cfs) % 2:
        cfs = cfs + [nop()]
    words = []
    for a, b in zip(cfs[0::2], cfs[1::2]):
        words += [a.lo, a.hi | ((b.lo & 0xFFFF) << 16), (b.lo >> 16) | (b.hi << 16)]
    for instruction in instructions:
        words += instruction
    return struct.pack("<%dI" % len(words), *(w & 0xFFFFFFFF for w in words))


def cf_slots(cf_count):
    return (cf_count + 1) // 2


T = True   # temporary register source
C = False  # constant source


def vs_passthrough():
    i = cf_slots(5)
    cfs = [exec_(CF_EXEC, i, 2, seq("f", "f")), alloc(ALLOC_VS_POSITION, 0),
           exec_(CF_EXEC, i + 2, 1, seq("a")), alloc(ALLOC_INTERPOLATORS, 0),
           exec_(CF_EXEC_END, i + 3, 1, seq("a"))]
    ins = [vfetch(0, 0, 0, 0, VF_32_32_32_32_FLOAT, 0, 6),
           vfetch(1, 0, 0, 0, VF_32_32_FLOAT, 4, 6, dst_swz=DST_XY01, mini=True),
           alu(V_MAX, E_VS_POSITION, 0xF, export=True, src1=(0, T), src2=(0, T)),
           alu(V_MAX, E_VS_INTERP0, 0xF, export=True, src1=(1, T), src2=(1, T))]
    return assemble(cfs, ins)


def vs_transform():
    # Position = c0..c3 * v, normal lit with a dp3, exp/rcp/rsq scalars, two interpolators.
    i = cf_slots(5)
    cfs = [exec_(CF_EXEC, i, 6, seq("f", "f", "f", "a", "a", "a")), alloc(ALLOC_VS_POSITION, 0),
           exec_(CF_EXEC, i + 6, 2, seq("a", "a")), alloc(ALLOC_INTERPOLATORS, 1),
           exec_(CF_EXEC_END, i + 8, 3, seq("a", "a", "a"))]
    ins = [vfetch(0, 0, 0, 0, VF_32_32_32_FLOAT, 0, 9, dst_swz=0o5210),
           vfetch(1, 0, 0, 0, VF_32_32_32_FLOAT, 3, 9, dst_swz=0o4210, mini=True),
           vfetch(2, 0, 0, 0, VF_8_8_8_8, 6, 9, mini=True),
           alu(V_MUL, 3, 0xF, src1=(0, T), src2=(0, C), swz1=swz("xxxx")),
           alu(V_MAD, 3, 0xF, S_RSQ, 4, 0x1, src1=(0, T), src2=(1, C), src3=(3, T),
               swz1=swz("yyyy")),
           alu(V_MAD, 3, 0xF, S_RCP, 4, 0x2, src1=(0, T), src2=(2, C), src3=(3, T),
               swz1=swz("zzzz"), swz3=swz("wwww")),
           alu(V_ADD, E_VS_POSITION, 0xF, export=True, src1=(3, T), src2=(3, C)),
           alu(V_DP3, 5, 0x1, S_EXP, 5, 0x2, src1=(1, T), src2=(4, C), src3=(4, T),
               swz3=swz("xxxx")),
           alu(V_MAX, 6, 0xF, S_MAXS, 6, 0x8, src1=(5, T), src2=(5, C), src3=(5, T), vclamp=True,
               sclamp=True),
           alu(V_MUL, E_VS_INTERP0, 0xF, export=True, src1=(2, T), src2=(6, T)),
           alu(V_MAX, E_VS_INTERP0 + 1, 0x7, S_SQRT, E_VS_INTERP0 + 1, 0x8, export=True,
               src1=(1, T), src2=(1, T), src3=(4, T), swz3=swz("yyyy"))]
    return assemble(cfs, ins)


def vs_memexport():
    # Streams a vertex to memory: eA from a constant, two eD writes.
    i = cf_slots(7)
    cfs = [exec_(CF_EXEC, i, 1, seq("f")), alloc(ALLOC_MEMORY, 0),
           exec_(CF_EXEC, i + 1, 3, seq("a", "a", "a")), alloc(ALLOC_VS_POSITION, 0),
           exec_(CF_EXEC, i + 4, 1, seq("a")), alloc(ALLOC_INTERPOLATORS, 0),
           exec_(CF_EXEC_END, i + 5, 1, seq("a"))]
    ins = [vfetch(0, 0, 0, 0, VF_32_32_32_32_FLOAT, 0, 4),
           alu(V_MAD, E_ADDRESS, 0xF, export=True, src1=(10, C), src2=(11, C), src3=(12, C),
               swz1=swz("wwww")),
           alu(V_MAX, E_DATA0, 0xF, export=True, src1=(0, T), src2=(0, T)),
           alu(V_MUL, E_DATA0 + 1, 0xF, export=True, src1=(0, T), src2=(13, C)),
           alu(V_MAX, E_VS_POSITION, 0xF, export=True, src1=(0, T), src2=(0, T)),
           alu(V_MAX, E_VS_INTERP0, 0xF, export=True, src1=(0, T), src2=(0, T))]
    return assemble(cfs, ins)


def vs_control_flow():
    # loop_start / cond_exec on b0 / cond_exec_pred / cond_call b1 / cond_jmp b2 / loop_end /
    # exports, then a subroutine ending in return.
    n = 13
    i = cf_slots(n)
    cfs = [exec_(CF_EXEC, i, 2, seq("f", "a")),                       # 0
           loop_start(8, 0),                                           # 1
           cond_exec(CF_COND_EXEC, i + 2, 1, seq("a"), 0, 1),          # 2
           cond_exec_pred(CF_COND_EXEC_PRED, i + 3, 1, seq("a"), 1),   # 3
           cond_call(11, 1, 1),                                        # 4
           cond_jmp(7, 2, 0),                                          # 5
           exec_(CF_EXEC, i + 4, 1, seq("a"), clean=False),            # 6
           loop_end(2, 0),                                             # 7
           alloc(ALLOC_VS_POSITION, 0),                                # 8
           exec_(CF_EXEC, i + 5, 1, seq("a")),                         # 9
           exec_(CF_EXEC_END, i + 6, 1, seq("a")),                     # 10
           exec_(CF_EXEC, i + 7, 1, seq("a")),                         # 11
           ret()]                                                      # 12
    ins = [vfetch(0, 0, 0, 0, VF_32_32_32_32_FLOAT, 0, 4),
           alu(V_MAX, 1, 0xF, S_SETPGT, 2, 0x1, src1=(0, T), src2=(0, T), src3=(0, T)),
           alu(V_ADD, 1, 0xF, src1=(1, T), src2=(20, C)),
           alu(V_MUL, 1, 0xF, src1=(1, T), src2=(21, C), predicated=True, pred_condition=True),
           alu(V_FLOOR, 3, 0xF, src1=(1, T), src2=(1, T)),
           alu(V_MAX, E_VS_POSITION, 0xF, export=True, src1=(1, T), src2=(1, T)),
           alu(V_MAX, 4, 0xF, src1=(3, T), src2=(3, T)),
           alu(V_TRUNC, 1, 0xF, src1=(1, T), src2=(1, T))]
    return assemble(cfs, ins)


def vs_loops():
    # The structured control flow the MSL translator supports: a loop around bool-constant
    # cond_execs, a predicated exec and a plain exec.
    n = 9
    i = cf_slots(n)
    cfs = [exec_(CF_EXEC, i, 2, seq("f", "a")),                       # 0
           loop_start(7, 1),                                           # 1
           cond_exec(CF_COND_EXEC, i + 2, 1, seq("a"), 3, 0),          # 2
           cond_exec_pred(CF_COND_EXEC_PRED, i + 3, 1, seq("a"), 0),   # 3
           exec_(CF_EXEC, i + 4, 1, seq("a"), clean=False),            # 4
           cond_exec(CF_COND_EXEC, i + 4, 1, seq("a"), 4, 1),          # 5
           loop_end(2, 1),                                             # 6
           alloc(ALLOC_VS_POSITION, 0),                                # 7
           exec_(CF_EXEC_END, i + 5, 1, seq("a"))]                     # 8
    ins = [vfetch(0, 0, 0, 0, VF_32_32_32_32_FLOAT, 0, 4),
           alu(V_MAX, 1, 0xF, S_SETPEQ, 2, 0x1, src1=(0, T), src2=(0, T), src3=(0, T)),
           alu(V_MAD, 1, 0xF, src1=(1, T), src2=(30, C), src3=(31, C)),
           alu(V_MUL, 1, 0xF, src1=(1, T), src2=(32, C)),
           alu(V_SGT, 1, 0xF, S_FRCS, 1, 0x8, src1=(1, T), src2=(33, C), src3=(1, T)),
           alu(V_MAX, E_VS_POSITION, 0xF, export=True, src1=(1, T), src2=(1, T))]
    return assemble(cfs, ins)


def ps_constant_color():
    i = cf_slots(2)
    cfs = [alloc(ALLOC_INTERPOLATORS, 0), exec_(CF_EXEC_END, i, 1, seq("a"))]
    ins = [alu(V_MAX, E_PS_COLOR0, 0xF, export=True, src1=(0, C), src2=(0, C))]
    return assemble(cfs, ins)


def ps_texture_2d():
    i = cf_slots(3)
    cfs = [exec_(CF_EXEC, i, 3, seq("f", "f", "a")), alloc(ALLOC_INTERPOLATORS, 0),
           exec_(CF_EXEC_END, i + 3, 1, seq("a"))]
    ins = [tfetch(2, 0, 0, DIM_2D, src_swz=0b0100),
           tfetch(3, 0, 1, DIM_2D, src_swz=0b0100, mag=FILTER_POINT, min_=FILTER_LINEAR,
                  offsets=(1, -2, 0), lod_bias=-8),
           alu(V_MUL, 2, 0xF, src1=(2, T), src2=(3, T)),
           alu(V_MAD, E_PS_COLOR0, 0xF, export=True, src1=(2, T), src2=(0, C), src3=(1, C))]
    return assemble(cfs, ins)


def ps_texture_variants():
    # Cube ALU and fetch with an LOD bias, 3D with a mip filter override, unnormalized 1D, and a
    # register LOD from setTexLOD.
    i = cf_slots(3)
    cfs = [exec_(CF_EXEC, i, 5, seq("a", "f", "f", "f", "f")),
           exec_(CF_EXEC, i + 5, 3, seq("f", "a", "a")),
           exec_(CF_EXEC_END, i + 8, 1, seq("a"))]
    ins = [alu(V_CUBE, 1, 0xF, src1=(0, T), src2=(0, T), swz1=swz("zzxy"), swz2=swz("yxzz")),
           tfetch(2, 1, 0, DIM_CUBE, src_swz=0b100100, lod_bias=4),
           tfetch(3, 0, 1, DIM_3D, src_swz=0b100100, mip=FILTER_LINEAR),
           tfetch(4, 0, 2, DIM_1D, unnormalized=True, valid_only=False),
           tfetch(0, 0, 3, DIM_2D, opcode=F_SET_LOD, src_swz=0b11),
           tfetch(6, 0, 3, DIM_2D, reg_lod=True, comp_lod=False, src_swz=0b0100),
           alu(V_ADD, 2, 0xF, src1=(2, T), src2=(3, T)),
           alu(V_MAD, 2, 0xF, src1=(4, T), src2=(6, T), src3=(2, T)),
           alu(V_MAX, E_PS_COLOR0, 0xF, export=True, src1=(2, T), src2=(2, T))]
    return assemble(cfs, ins)


def ps_texture_queries():
    # Gradient and weight queries next to a sampled fetch of the same constant.
    i = cf_slots(2)
    cfs = [exec_(CF_EXEC, i, 4, seq("f", "f", "f", "a")),
           exec_(CF_EXEC_END, i + 4, 1, seq("a"))]
    ins = [tfetch(1, 0, 0, DIM_2D, src_swz=0b0100),
           tfetch(2, 0, 0, DIM_2D, opcode=F_GET_GRADIENTS, src_swz=0b0100),
           tfetch(3, 0, 0, DIM_2D, opcode=F_GET_WEIGHTS, src_swz=0b0100),
           alu(V_MAD, 1, 0xF, src1=(2, T), src2=(3, T), src3=(1, T)),
           alu(V_MAX, E_PS_COLOR0, 0xF, export=True, src1=(1, T), src2=(1, T))]
    return assemble(cfs, ins)


def ps_kill_depth():
    # setp, predicated execution, killne/kills, depth export and a second color target.
    i = cf_slots(5)
    cfs = [exec_(CF_EXEC, i, 2, seq("a", "a")),
           cond_exec_pred(CF_COND_EXEC_PRED, i + 2, 1, seq("a"), 1),
           cond_exec_pred(CF_COND_EXEC_PRED, i + 3, 1, seq("a"), 0),
           alloc(ALLOC_INTERPOLATORS, 1),
           exec_(CF_EXEC_END, i + 4, 3, seq("a", "a", "a"))]
    ins = [alu(V_SGT, 1, 0xF, S_SETPEQ, 2, 0x1, src1=(0, T), src2=(4, C), src3=(0, T),
               swz3=swz("wwww")),
           alu(V_KILLEQ, 3, 0x0, src1=(1, T), src2=(5, C)),
           alu(V_MUL, 0, 0xF, src1=(0, T), src2=(6, C)),
           alu(V_ADD, 0, 0xF, src1=(0, T), src2=(7, C)),
           alu(V_MAX, E_PS_COLOR0, 0xF, S_KILLSEQ, 4, 0x1, export=True, src1=(0, T), src2=(0, T),
               src3=(2, T)),
           alu(V_CNDEQ, E_PS_COLOR0 + 1, 0xF, export=True, src1=(2, T), src2=(0, T), src3=(1, T)),
           alu(V_MAX, E_PS_DEPTH, 0x1, export=True, src1=(0, T), src2=(0, T), swz1=swz("zzzz"),
               swz2=swz("zzzz"))]
    return assemble(cfs, ins)


def ps_four_targets():
    i = cf_slots(2)
    cfs = [alloc(ALLOC_INTERPOLATORS, 3), exec_(CF_EXEC_END, i, 5, seq("a", "a", "a", "a", "a"))]
    ins = [alu(V_DP4, 1, 0x1, S_SIN, 1, 0x2, src1=(0, T), src2=(1, T), src3=(0, T)),
           alu(V_MAX, E_PS_COLOR0, 0xF, export=True, src1=(0, T), src2=(0, T)),
           alu(V_MUL, E_PS_COLOR0 + 1, 0xF, export=True, src1=(1, T), src2=(8, C)),
           alu(V_SEQ, E_PS_COLOR0 + 2, 0xF, S_COS, E_PS_COLOR0 + 2, 0x8, export=True,
               src1=(1, T), src2=(9, C), src3=(1, T), swz3=swz("yyyy")),
           alu(V_MAXA, E_PS_COLOR0 + 3, 0xF, export=True, src1=(0, T), src2=(10, C),
               neg=(1, 0, 0))]
    return assemble(cfs, ins)


def ps_texture_lod_query():
    # getCompTexLOD, which the MSL translator leaves to the DXBC path (fallback in the golden).
    i = cf_slots(2)
    cfs = [exec_(CF_EXEC, i, 2, seq("f", "a")), exec_(CF_EXEC_END, i + 2, 1, seq("a"))]
    ins = [tfetch(1, 0, 3, DIM_2D, opcode=F_GET_COMPUTED_LOD, dst_swz=DST_X, src_swz=0b0100),
           alu(V_MUL, 1, 0xF, src1=(1, T), src2=(0, C), swz1=swz("xxxx")),
           alu(V_MAX, E_PS_COLOR0, 0xF, export=True, src1=(1, T), src2=(1, T))]
    return assemble(cfs, ins)


FIXTURES = {
    "vs_passthrough.bin.vert": vs_passthrough,
    "vs_transform.bin.vert": vs_transform,
    "vs_memexport.bin.vert": vs_memexport,
    "vs_control_flow.bin.vert": vs_control_flow,
    "vs_loops.bin.vert": vs_loops,
    "ps_constant_color.bin.frag": ps_constant_color,
    "ps_texture_2d.bin.frag": ps_texture_2d,
    "ps_texture_variants.bin.frag": ps_texture_variants,
    "ps_texture_queries.bin.frag": ps_texture_queries,
    "ps_texture_lod_query.bin.frag": ps_texture_lod_query,
    "ps_kill_depth.bin.frag": ps_kill_depth,
    "ps_four_targets.bin.frag": ps_four_targets,
}


def main(argv):
    if len(argv) != 1:
        print(__doc__, file=sys.stderr)
        return 1
    out = pathlib.Path(argv[0])
    out.mkdir(parents=True, exist_ok=True)
    for name, build in FIXTURES.items():
        (out / name).write_bytes(build())
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
