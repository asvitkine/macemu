#!/usr/bin/env python3
"""Generate x86_64 and x86_32 Kheperix dyngen ops headers at build time.

Reads the canonical op manifest (dyngen-ops-list.txt) and emits C++
DEFINE_GEN(...) bodies calling x86-emit.hpp and jit-helpers.cpp, replacing
the legacy GCC 3.x dyngen.c tool and precompiled hex blobs.
"""
import argparse
import os
import re

_HERE = os.path.dirname(os.path.abspath(__file__))
MANIFEST = os.path.normpath(os.path.join(_HERE, "..", "dyngen-ops-list.txt"))

HEADER = """/*
 *  %s - generated x86_64 / x86_32 Kheperix JIT backend ops
 *
 *  Generated at build time by cpu/jit/x86/gen-x86-ops.py from dyngen-ops-list.txt.
 */

#ifdef DYNGEN_IMPL
#include "cpu/jit/x86/x86-emit.hpp"
#endif

#ifndef DEFINE_CST
#define DEFINE_CST(NAME, VALUE)
#endif
"""
FOOTER = "\n#undef DEFINE_CST\n#undef DEFINE_GEN\n"
FASTMEM_COND = (
    "defined(__x86_64__) && (defined(MEM_BULK)"
    " || (defined(DIRECT_ADDRESSING) && DIRECT_ADDRESSING)"
    " || (defined(REAL_ADDRESSING) && REAL_ADDRESSING))"
)

CST = (
    "#if " + FASTMEM_COND + "\n"
    "DEFINE_CST(op_exec_return_offset,0x1dL)\n"
    "#elif defined(__x86_64__)\n"
    "DEFINE_CST(op_exec_return_offset,0x13L)\n"
    "#else\n"
    "DEFINE_CST(op_exec_return_offset,0x11L)\n"
    "#endif\n"
)

TREG = {"T0": "XE_T0", "T1": "XE_T1", "T2": "XE_T2"}
FREG = {"F0": "XE_F0", "F1": "XE_F1", "F2": "XE_F2", "FD": "XE_FD"}

def emit(*lines):
    return "".join("\t" + l + "\n" for l in lines)

# ------------------------------------------------------------------ control primitives

REAL = {}
REAL["gen_op_jmp_fast"] = emit("x86_emit_jmp_target(*this, (uintptr)param1);")
REAL["gen_op_jmp_slow"] = emit("x86_emit_jmp_target(*this, (uintptr)param1);")
REAL["gen_op_jmp_A0"] = emit("x86_jmp_r(*this, XE_T0);")
REAL["gen_op_mov_ad_A0_im"] = emit("x86_mov_p_imm(*this, XE_T0, (uintptr)param1);")
REAL["gen_op_mov_ad_A1_im"] = emit("x86_mov_p_imm(*this, XE_T1, (uintptr)param1);")
REAL["gen_op_mov_ad_A2_im"] = emit("x86_mov_p_imm(*this, XE_T2, (uintptr)param1);")

REAL["gen_op_invoke"] = emit("x86_call_0(*this, (uintptr)param1);")
REAL["gen_op_invoke_T0"] = emit("x86_call_1u(*this, (uintptr)param1, XE_T0);")
REAL["gen_op_invoke_T0_T1"] = emit("x86_call_2uu(*this, (uintptr)param1, XE_T0, XE_T1);")
REAL["gen_op_invoke_T0_T1_T2"] = emit("x86_call_3uuu(*this, (uintptr)param1, XE_T0, XE_T1, XE_T2);")
REAL["gen_op_invoke_T0_ret_T0"] = emit(
    "x86_call_1u(*this, (uintptr)param1, XE_T0);",
    "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")
REAL["gen_op_invoke_im"] = emit("x86_call_1i(*this, (uintptr)param1, (uint32)param2);")
REAL["gen_op_invoke_CPU"] = emit("x86_call_1p(*this, (uintptr)param1, XE_CPU);")
REAL["gen_op_invoke_CPU_T0"] = emit("x86_call_2pu(*this, (uintptr)param1, XE_CPU, XE_T0);")
REAL["gen_op_invoke_CPU_im"] = emit("x86_call_2pi(*this, (uintptr)param1, XE_CPU, (uint32)param2);")
REAL["gen_op_invoke_CPU_im_im"] = emit("x86_call_3pii(*this, (uintptr)param1, XE_CPU, (uint32)param2, (uint32)param3);")
REAL["gen_op_invoke_CPU_A0_ret_A0"] = emit(
    "x86_call_2pp(*this, (uintptr)param1, XE_CPU, XE_T0);",
    "x86_mov_p_p(*this, XE_T0, XE_RAX);")
for _n in [n for n in list(REAL) if n.startswith("gen_op_invoke")]:
    REAL[_n.replace("gen_op_invoke", "gen_op_invoke_direct", 1)] = REAL[_n]

# Fixed prologue: 29B (0x1d) on x86_64+MEM_BULK, 19B (0x13) on x86_64, 17B (0x11) on x86_32
REAL["gen_op_execute"] = (
    "\tconst uint8 *prologue_start = code_ptr();\n"
    "#if defined(__x86_64__)\n"
    "\t// push rbx; push rbp; push r12..r15; sub rsp,8; mov rbp,rsi; [movabs rbx,VMBaseDiff;] jmp rdi\n"
    "\temit_8(0x53); emit_8(0x55);\n"
    "\temit_8(0x41); emit_8(0x54); emit_8(0x41); emit_8(0x55);\n"
    "\temit_8(0x41); emit_8(0x56); emit_8(0x41); emit_8(0x57);\n"
    "\temit_8(0x48); emit_8(0x83); emit_8(0xec); emit_8(0x08);\n"
    "\temit_8(0x48); emit_8(0x89); emit_8(0xf5);\n"
    "#if " + FASTMEM_COND + "\n"
    "\t{ uintptr vmbase = kpx_vm_base();\n"
    "#if !defined(REAL_ADDRESSING) || !REAL_ADDRESSING\n"
    "\t  if (!vmbase) kpx_jit_unimplemented_op(\"x86_64 fastmem: VMBaseDiff is 0\");\n"
    "#endif\n"
    "\t  x86_mov_p_imm(*this, XE_VMBASE, vmbase); }\n"
    "#endif\n"
    "\temit_8(0xff); emit_8(0xe7);\n"
    "\tassert((unsigned long)(code_ptr() - prologue_start) == op_exec_return_offset);\n"
    "\t// epilogue: add rsp,8; pop r15..r12; pop rbp; pop rbx; ret\n"
    "\temit_8(0x48); emit_8(0x83); emit_8(0xc4); emit_8(0x08);\n"
    "\temit_8(0x41); emit_8(0x5f); emit_8(0x41); emit_8(0x5e);\n"
    "\temit_8(0x41); emit_8(0x5d); emit_8(0x41); emit_8(0x5c);\n"
    "\temit_8(0x5d); emit_8(0x5b); emit_8(0xc3);\n"
    "#else\n"
    "\t// push ebp; push ebx; push esi; push edi; mov eax,[esp+20]; mov ebp,[esp+24]; sub esp,44; jmp eax (17 bytes)\n"
    "\temit_8(0x55); emit_8(0x53); emit_8(0x56); emit_8(0x57);\n"
    "\temit_8(0x8b); emit_8(0x44); emit_8(0x24); emit_8(0x14);\n"
    "\temit_8(0x8b); emit_8(0x6c); emit_8(0x24); emit_8(0x18);\n"
    "\temit_8(0x83); emit_8(0xec); emit_8(0x2c);\n"
    "\temit_8(0xff); emit_8(0xe0);\n"
    "\tassert((unsigned long)(code_ptr() - prologue_start) == op_exec_return_offset);\n"
    "\t// epilogue: add esp,44; pop edi; pop esi; pop ebx; pop ebp; ret\n"
    "\temit_8(0x83); emit_8(0xc4); emit_8(0x2c);\n"
    "\temit_8(0x5f); emit_8(0x5e); emit_8(0x5b); emit_8(0x5d); emit_8(0xc3);\n"
    "#endif\n"
)

REAL["gen_op_set_PC_im"] = emit(
    "x86_mov_m32_imm(*this, XE_CPU, (int32)kpx_jit_pc_offset(cpu()), (uint32)param1);")
REAL["gen_op_set_PC_T0"] = emit(
    "x86_mov_m32_r32(*this, XE_CPU, (int32)kpx_jit_pc_offset(cpu()), XE_T0);")
REAL["gen_op_inc_PC"] = emit(
    "x86_mov_r32_m32(*this, XE_RAX, XE_CPU, (int32)kpx_jit_pc_offset(cpu()));",
    "x86_alu_r32_imm(*this, 0, XE_RAX, (uint32)param1);",
    "x86_mov_m32_r32(*this, XE_CPU, (int32)kpx_jit_pc_offset(cpu()), XE_RAX);")
REAL["gen_op_spcflags_check"] = emit(
    "x86_mov_r32_m32(*this, XE_RAX, XE_CPU, (int32)kpx_jit_spcflags_offset(cpu()));",
    "x86_test_r32_r32(*this, XE_RAX, XE_RAX);",
    "x86_jcc_rel32(*this, XE_CC_E, 0);",
    "jmp_addr[0] = code_ptr() - 4;")
REAL["gen_op_spcflags_init"] = emit(
    "x86_call_2pi(*this, (uintptr)&kpx_op_spcflags_init, XE_CPU, (uint32)param1);")
REAL["gen_op_spcflags_set"] = emit(
    "x86_call_2pi(*this, (uintptr)&kpx_op_spcflags_set, XE_CPU, (uint32)param1);")
REAL["gen_op_spcflags_clear"] = emit(
    "x86_call_2pi(*this, (uintptr)&kpx_op_spcflags_clear, XE_CPU, (uint32)param1);")
REAL["gen_op_jump_next_A0"] = emit(
    "x86_mov_r32_m32(*this, XE_RAX, XE_CPU, (int32)kpx_jit_pc_offset(cpu()));",
    "x86_cmp_m32_r32(*this, XE_T0, (int32)kpx_jit_bi_pc_offset(), XE_RAX);",
    "uint8 *j_miss = code_ptr();",
    "x86_jcc_rel8(*this, XE_CC_NE, 0);",
    "x86_mov_p_mp(*this, XE_RAX, XE_T0, (int32)kpx_jit_bi_entry_offset());",
    "x86_jmp_r(*this, XE_RAX);",
    "{ intptr d = code_ptr() - (j_miss + 2); assert(d >= -128 && d <= 127); j_miss[1] = (uint8)d; }",
    "x86_call_2pp(*this, (uintptr)&kpx_jit_jump_next, XE_CPU, XE_T0);",
    "#if defined(__x86_64__)",
    "x86_rex(*this, true, XE_RAX, 0, XE_RAX); emit_8(0x85); x86_modrm_rr(*this, XE_RAX, XE_RAX);",
    "#else",
    "x86_test_r32_r32(*this, XE_RAX, XE_RAX);",
    "#endif",
    "x86_jcc_rel8(*this, XE_CC_E, 2);",
    "x86_jmp_r(*this, XE_RAX);")
REAL["gen_op_inc_32_mem"] = emit(
    "x86_mov_p_imm(*this, XE_RAX, (uintptr)param1);",
    "x86_mov_r32_m32(*this, XE_RCX, XE_RAX, 0);",
    "x86_alu_r32_imm(*this, 0, XE_RCX, 1);",
    "x86_mov_m32_r32(*this, XE_RAX, 0, XE_RCX);")
REAL["gen_op_emms"] = ""

# ------------------------------------------------------------------ moves

def moves(name):
    m = re.match(r"gen_op_(load|store)_(T[012])_GPR(\d+)$", name)
    if m:
        d, r, n = m.group(1), TREG[m.group(2)], int(m.group(3))
        off = "(int32)kpx_jit_gpr_offset(cpu(), %d)" % n
        if d == "load":
            return emit("x86_mov_r32_m32(*this, %s, XE_CPU, %s);" % (r, off))
        return emit("x86_mov_m32_r32(*this, XE_CPU, %s, %s);" % (off, r))
    m = re.match(r"gen_op_store_im_GPR(\d+)$", name)
    if m:
        off = "(int32)kpx_jit_gpr_offset(cpu(), %d)" % int(m.group(1))
        return emit("x86_mov_m32_imm(*this, XE_CPU, %s, (uint32)param1);" % off)
    m = re.match(r"gen_op_mov_32_(T[012])_(T[012])$", name)
    if m:
        return emit("x86_mov_r32_r32(*this, %s, %s);" % (TREG[m.group(1)], TREG[m.group(2)]))
    m = re.match(r"gen_op_mov_32_(T[012])_(im|0)$", name)
    if m:
        r = TREG[m.group(1)]
        if m.group(2) == "0":
            return emit("x86_xor_zero(*this, %s);" % r)
        return emit("x86_mov_r32_imm(*this, %s, (uint32)param1);" % r)
    m = re.match(r"gen_op_(s|z)e_(8|16)_32_(T[012])$", name)
    if m:
        s, w, r = m.group(1), m.group(2), TREG[m.group(3)]
        fn = "x86_mov%sx_r32_r%s" % (s, w)
        return emit("%s(*this, %s, %s);" % (fn, r, r))
    # SPRs + PC
    spr = {"LR": "lr", "CTR": "ctr", "CR": "cr", "VRSAVE": "vrsave", "PC": "pc"}
    m = re.match(r"gen_op_(load|store)_T0_(LR|CTR|CR|VRSAVE|PC)$", name)
    if m:
        d, fn = m.group(1), spr[m.group(2)]
        off = "(int32)kpx_jit_%s_offset(cpu())" % fn
        if d == "load":
            return emit("x86_mov_r32_m32(*this, XE_T0, XE_CPU, %s);" % off)
        return emit("x86_mov_m32_r32(*this, XE_CPU, %s, XE_T0);" % off)
    m = re.match(r"gen_op_load_T0_(LR|CTR)_aligned$", name)
    if m:
        off = "(int32)kpx_jit_%s_offset(cpu())" % spr[m.group(1)]
        return emit("x86_mov_r32_m32(*this, XE_T0, XE_CPU, %s);" % off,
                    "x86_alu_r32_imm(*this, 4, XE_T0, 0xfffffffcu);")
    if name == "gen_op_store_im_LR":
        return emit("x86_mov_m32_imm(*this, XE_CPU, (int32)kpx_jit_lr_offset(cpu()), (uint32)param1);")
    if name == "gen_op_load_T0_XER":
        return emit("x86_call_1p(*this, (uintptr)&kpx_op_load_xer, XE_CPU);",
                    "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")
    if name == "gen_op_store_T0_XER":
        return emit("x86_call_2pu(*this, (uintptr)&kpx_op_store_xer, XE_CPU, XE_T0);")
    return None

# ------------------------------------------------------------------ integer ALU

ALU_OP = {"add": 0, "or": 1, "and": 4, "sub": 5, "xor": 6}

def alu(name):
    m = re.match(r"gen_op_(add|sub|and|or|xor)_32_(T[012])_(T[012]|im|[1248])$", name)
    if m:
        op, dst, rhs = ALU_OP[m.group(1)], TREG[m.group(2)], m.group(3)
        if rhs in TREG:
            return emit("x86_alu_r32_r32(*this, %d, %s, %s);" % (op, dst, TREG[rhs]))
        v = "(uint32)param1" if rhs == "im" else rhs
        return emit("x86_alu_r32_imm(*this, %d, %s, %s);" % (op, dst, v))
    if name == "gen_op_andc_32_T0_T1":
        return emit("x86_mov_r32_r32(*this, XE_RAX, XE_T1);",
                    "x86_not_r32(*this, XE_RAX);",
                    "x86_alu_r32_r32(*this, 4, XE_T0, XE_RAX);")
    if name == "gen_op_orc_32_T0_T1":
        return emit("x86_mov_r32_r32(*this, XE_RAX, XE_T1);",
                    "x86_not_r32(*this, XE_RAX);",
                    "x86_alu_r32_r32(*this, 1, XE_T0, XE_RAX);")
    if name == "gen_op_nand_32_T0_T1":
        return emit("x86_alu_r32_r32(*this, 4, XE_T0, XE_T1);",
                    "x86_not_r32(*this, XE_T0);")
    if name == "gen_op_nor_32_T0_T1":
        return emit("x86_alu_r32_r32(*this, 1, XE_T0, XE_T1);",
                    "x86_not_r32(*this, XE_T0);")
    if name == "gen_op_eqv_32_T0_T1":
        return emit("x86_alu_r32_r32(*this, 6, XE_T0, XE_T1);",
                    "x86_not_r32(*this, XE_T0);")
    m = re.match(r"gen_op_not_32_(T[012])$", name)
    if m:
        r = TREG[m.group(1)]
        return emit("x86_xor_zero(*this, XE_RAX);",
                    "x86_test_r32_r32(*this, %s, %s);" % (r, r),
                    "x86_setcc(*this, XE_CC_E, XE_RAX);",
                    "x86_mov_r32_r32(*this, %s, XE_RAX);" % r)
    if name == "gen_op_bswap_32_T0":
        return emit("x86_bswap_r32(*this, XE_T0);")
    if name == "gen_op_bswap_16_T0":
        return emit("x86_bswap_r32(*this, XE_T0);",
                    "x86_shift_imm(*this, 5, XE_T0, 16);")
    if name == "gen_op_neg_32_T0":
        return emit("x86_neg_r32(*this, XE_T0);")
    if name == "gen_op_subf_T0_T1":
        return emit("x86_mov_r32_r32(*this, XE_RAX, XE_T1);",
                    "x86_alu_r32_r32(*this, 5, XE_RAX, XE_T0);",
                    "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")
    if name == "gen_op_cntlzw_32_T0":
        return emit(
            "x86_bsr_r32_r32(*this, XE_RCX, XE_T0);",
            "x86_mov_r32_imm(*this, XE_RAX, 31);",
            "x86_alu_r32_r32(*this, 5, XE_RAX, XE_RCX);",
            "x86_mov_r32_imm(*this, XE_RCX, 32);",
            "x86_test_r32_r32(*this, XE_T0, XE_T0);",
            "x86_cmovcc(*this, XE_CC_E, XE_RAX, XE_RCX);",
            "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")
    if name in ("gen_op_mul_32_T0_T1", "gen_op_smul_32_T0_T1", "gen_op_umul_32_T0_T1"):
        return emit("x86_imul_r32_r32(*this, XE_T0, XE_T1);")
    if name == "gen_op_mulhw_T0_T1":
        return emit("x86_mov_r32_r32(*this, XE_RAX, XE_T0);",
                    "x86_mul_edx_eax(*this, XE_T1, true);",
                    "x86_mov_r32_r32(*this, XE_T0, XE_RDX);")
    if name == "gen_op_mulhwu_T0_T1":
        return emit("x86_mov_r32_r32(*this, XE_RAX, XE_T0);",
                    "x86_mul_edx_eax(*this, XE_T1, false);",
                    "x86_mov_r32_r32(*this, XE_T0, XE_RDX);")
    if name == "gen_op_mulli_T0_im":
        return emit("x86_imul_r32_imm(*this, XE_T0, XE_T0, (uint32)param1);")
    if name == "gen_op_sdiv_32_T0_T1":
        return emit("x86_call_3puu(*this, (uintptr)&kpx_op_divw, XE_CPU, XE_T0, XE_T1);",
                    "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")
    if name == "gen_op_udiv_32_T0_T1":
        return emit("x86_call_3puu(*this, (uintptr)&kpx_op_divwu, XE_CPU, XE_T0, XE_T1);",
                    "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")
    if name == "gen_op_xchg_32_T0_T1":
        return emit("x86_mov_r32_r32(*this, XE_RAX, XE_T0);",
                    "x86_mov_r32_r32(*this, XE_T0, XE_T1);",
                    "x86_mov_r32_r32(*this, XE_T1, XE_RAX);")
    return None

# ------------------------------------------------------------------ shifts & rotates

SHIFT_OP = {"rol": 0, "ror": 1, "lsl": 4, "lsr": 5, "asr": 7}

def shifts(name):
    m = re.match(r"gen_op_(lsl|lsr|asr|rol|ror)_32_T0_(im|T1)$", name)
    if m:
        op, rhs = SHIFT_OP[m.group(1)], m.group(2)
        if rhs == "im":
            return emit("x86_shift_imm(*this, %d, XE_T0, (uint8)param1);" % op)
        return emit("x86_mov_r32_r32(*this, XE_RCX, XE_T1);",
                    "x86_shift_cl(*this, %d, XE_T0);" % op)
    if name == "gen_op_slw_T0_T1":
        return emit("x86_mov_r32_r32(*this, XE_RCX, XE_T1);",
                    "x86_shift_cl(*this, 4, XE_T0);",
                    "x86_xor_zero(*this, XE_RAX);",
                    "x86_test_r32_imm(*this, XE_RCX, 0x20);",
                    "x86_cmovcc(*this, XE_CC_NE, XE_T0, XE_RAX);")
    if name == "gen_op_srw_T0_T1":
        return emit("x86_mov_r32_r32(*this, XE_RCX, XE_T1);",
                    "x86_shift_cl(*this, 5, XE_T0);",
                    "x86_xor_zero(*this, XE_RAX);",
                    "x86_test_r32_imm(*this, XE_RCX, 0x20);",
                    "x86_cmovcc(*this, XE_CC_NE, XE_T0, XE_RAX);")
    if name == "gen_op_rlwinm_T0_T1":
        return emit("x86_shift_imm(*this, 0, XE_T0, (uint8)param1);",
                    "x86_alu_r32_imm(*this, 4, XE_T0, (uint32)param2);")
    if name == "gen_op_rlwimi_T0_T1":
        return emit("x86_mov_r32_r32(*this, XE_RAX, XE_T1);",
                    "x86_shift_imm(*this, 0, XE_RAX, (uint8)param1);",
                    "x86_alu_r32_imm(*this, 4, XE_RAX, (uint32)param2);",
                    "x86_alu_r32_imm(*this, 4, XE_T0, ~(uint32)param2);",
                    "x86_alu_r32_r32(*this, 1, XE_T0, XE_RAX);")
    if name == "gen_op_rlwnm_T0_T1":
        return emit("x86_mov_r32_r32(*this, XE_RCX, XE_T1);",
                    "x86_shift_cl(*this, 0, XE_T0);",
                    "x86_alu_r32_imm(*this, 4, XE_T0, (uint32)param1);")
    return None

# ------------------------------------------------------------------ XER / helper ALU

XER_HELPER_2 = {
    "addo_T0_T1": "kpx_op_addo",     "addc_T0_T1": "kpx_op_addc",
    "addco_T0_T1": "kpx_op_addco",   "adde_T0_T1": "kpx_op_adde",
    "addeo_T0_T1": "kpx_op_addeo",   "subfo_T0_T1": "kpx_op_subfo",
    "subfc_T0_T1": "kpx_op_subfc",   "subfco_T0_T1": "kpx_op_subfco",
    "subfe_T0_T1": "kpx_op_subfe",   "subfeo_T0_T1": "kpx_op_subfeo",
    "mullwo_T0_T1": "kpx_op_mullwo", "divw_T0_T1": "kpx_op_divw",
    "divwo_T0_T1": "kpx_op_divwo",   "divwu_T0_T1": "kpx_op_divwu",
    "divwuo_T0_T1": "kpx_op_divwuo", "sraw_T0_T1": "kpx_op_sraw",
}
XER_HELPER_1 = {
    "addme_T0": "kpx_op_addme",      "addmeo_T0": "kpx_op_addmeo",
    "addze_T0": "kpx_op_addze",      "addzeo_T0": "kpx_op_addzeo",
    "subfme_T0": "kpx_op_subfme",    "subfmeo_T0": "kpx_op_subfmeo",
    "subfze_T0": "kpx_op_subfze",    "subfzeo_T0": "kpx_op_subfzeo",
    "nego_T0": "kpx_op_nego",
}
XER_HELPER_IM = {
    "addc_T0_im": "kpx_op_addc_im",
    "subfc_T0_im": "kpx_op_subfc_im",
    "sraw_T0_im": "kpx_op_srawi",
}

def xer_ops(name):
    # Inline hot XER.CA (offset +2 within powerpc_xer_register) ops
    ca_off = "(int32)kpx_jit_xer_offset(cpu()) + 2"
    if name == "gen_op_addc_T0_T1":
        return emit("x86_alu_r32_r32(*this, 0, XE_T0, XE_T1);",
                    "x86_setcc_m8(*this, XE_CC_B, XE_CPU, %s);" % ca_off)
    if name == "gen_op_addc_T0_im":
        return emit("x86_alu_r32_imm(*this, 0, XE_T0, (uint32)param1);",
                    "x86_setcc_m8(*this, XE_CC_B, XE_CPU, %s);" % ca_off)
    if name == "gen_op_adde_T0_T1":
        return emit("x86_cmp_m8_imm(*this, XE_CPU, %s, 1);" % ca_off,
                    "x86_cmc(*this);",
                    "x86_alu_r32_r32(*this, 2, XE_T0, XE_T1);",
                    "x86_setcc_m8(*this, XE_CC_B, XE_CPU, %s);" % ca_off)
    if name == "gen_op_addze_T0":
        return emit("x86_cmp_m8_imm(*this, XE_CPU, %s, 1);" % ca_off,
                    "x86_cmc(*this);",
                    "x86_alu_r32_imm(*this, 2, XE_T0, 0);",
                    "x86_setcc_m8(*this, XE_CC_B, XE_CPU, %s);" % ca_off)
    if name == "gen_op_subfc_T0_T1":
        return emit("x86_mov_r32_r32(*this, XE_RAX, XE_T1);",
                    "x86_alu_r32_r32(*this, 5, XE_RAX, XE_T0);",
                    "x86_setcc_m8(*this, XE_CC_AE, XE_CPU, %s);" % ca_off,
                    "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")
    if name == "gen_op_subfc_T0_im":
        return emit("x86_mov_r32_imm(*this, XE_RAX, (uint32)param1);",
                    "x86_alu_r32_r32(*this, 5, XE_RAX, XE_T0);",
                    "x86_setcc_m8(*this, XE_CC_AE, XE_CPU, %s);" % ca_off,
                    "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")
    if name == "gen_op_subfe_T0_T1":
        return emit("x86_mov_r32_r32(*this, XE_RAX, XE_T1);",
                    "x86_cmp_m8_imm(*this, XE_CPU, %s, 1);" % ca_off,
                    "x86_alu_r32_r32(*this, 3, XE_RAX, XE_T0);",
                    "x86_setcc_m8(*this, XE_CC_AE, XE_CPU, %s);" % ca_off,
                    "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")
    short = name[len("gen_op_"):]
    if short in XER_HELPER_2:
        return emit("x86_call_3puu(*this, (uintptr)&%s, XE_CPU, XE_T0, XE_T1);" % XER_HELPER_2[short],
                    "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")
    if short in XER_HELPER_1:
        return emit("x86_call_2pu(*this, (uintptr)&%s, XE_CPU, XE_T0);" % XER_HELPER_1[short],
                    "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")
    if short in XER_HELPER_IM:
        return emit("x86_call_3pui(*this, (uintptr)&%s, XE_CPU, XE_T0, (uint32)param1);" % XER_HELPER_IM[short],
                    "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")
    return None

# ------------------------------------------------------------------ compares & CR

def _cmp_nibble(cmp_line, lt_cc, gt_cc):
    # Branchless PPC CR nibble in XE_T0: bit3=LT, bit2=GT, bit1=EQ, bit0=XER.SO
    return emit(
        "x86_mov_r32_imm(*this, XE_RAX, 2);",
        "x86_mov_r32_imm(*this, XE_RCX, 8);",
        "x86_mov_r32_imm(*this, XE_RDX, 4);",
        cmp_line,
        "x86_cmovcc(*this, %s, XE_RAX, XE_RCX);" % lt_cc,
        "x86_cmovcc(*this, %s, XE_RAX, XE_RDX);" % gt_cc,
        "x86_movzx_r32_m8(*this, XE_RCX, XE_CPU, (int32)kpx_jit_xer_offset(cpu()));",
        "x86_alu_r32_r32(*this, 1, XE_RAX, XE_RCX);",
        "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")

def compares(name):
    if name == "gen_op_compare_T0_T1":
        return _cmp_nibble("x86_alu_r32_r32(*this, 7, XE_T0, XE_T1);", "XE_CC_L", "XE_CC_G")
    if name == "gen_op_compare_T0_0":
        return _cmp_nibble("x86_alu_r32_imm(*this, 7, XE_T0, 0);", "XE_CC_L", "XE_CC_G")
    if name == "gen_op_compare_T0_im":
        return _cmp_nibble("x86_alu_r32_imm(*this, 7, XE_T0, (uint32)param1);", "XE_CC_L", "XE_CC_G")
    if name == "gen_op_compare_logical_T0_T1":
        return _cmp_nibble("x86_alu_r32_r32(*this, 7, XE_T0, XE_T1);", "XE_CC_B", "XE_CC_A")
    if name == "gen_op_compare_logical_T0_0":
        return _cmp_nibble("x86_alu_r32_imm(*this, 7, XE_T0, 0);", "XE_CC_B", "XE_CC_A")
    if name == "gen_op_compare_logical_T0_im":
        return _cmp_nibble("x86_alu_r32_imm(*this, 7, XE_T0, (uint32)param1);", "XE_CC_B", "XE_CC_A")
    if name == "gen_op_record_cr0_T0":
        return emit(
            "x86_mov_r32_imm(*this, XE_RAX, 2);",
            "x86_mov_r32_imm(*this, XE_RCX, 8);",
            "x86_mov_r32_imm(*this, XE_RDX, 4);",
            "x86_test_r32_r32(*this, XE_T0, XE_T0);",
            "x86_cmovcc(*this, XE_CC_L, XE_RAX, XE_RCX);",
            "x86_cmovcc(*this, XE_CC_G, XE_RAX, XE_RDX);",
            "x86_movzx_r32_m8(*this, XE_RCX, XE_CPU, (int32)kpx_jit_xer_offset(cpu()));",
            "x86_alu_r32_r32(*this, 1, XE_RAX, XE_RCX);",
            "x86_shift_imm(*this, 4, XE_RAX, 28);",
            "x86_mov_r32_m32(*this, XE_RCX, XE_CPU, (int32)kpx_jit_cr_offset(cpu()));",
            "x86_alu_r32_imm(*this, 4, XE_RCX, 0x0fffffffu);",
            "x86_alu_r32_r32(*this, 1, XE_RCX, XE_RAX);",
            "x86_mov_m32_r32(*this, XE_CPU, (int32)kpx_jit_cr_offset(cpu()), XE_RCX);")
    if name == "gen_op_record_cr1":
        return emit(
            "x86_mov_r32_m32(*this, XE_RAX, XE_CPU, (int32)kpx_jit_fpscr_offset(cpu()));",
            "x86_shift_imm(*this, 5, XE_RAX, 4);",
            "x86_alu_r32_imm(*this, 4, XE_RAX, 0x0f000000u);",
            "x86_mov_r32_m32(*this, XE_RCX, XE_CPU, (int32)kpx_jit_cr_offset(cpu()));",
            "x86_alu_r32_imm(*this, 4, XE_RCX, 0xf0ffffffu);",
            "x86_alu_r32_r32(*this, 1, XE_RCX, XE_RAX);",
            "x86_mov_m32_r32(*this, XE_CPU, (int32)kpx_jit_cr_offset(cpu()), XE_RCX);")
    return None

def cr_ops(name):
    m = re.match(r"gen_op_load_(T[012])_crb(\d+)$", name)
    if m:
        r, sh = TREG[m.group(1)], 31 - int(m.group(2))
        return emit("x86_mov_r32_m32(*this, %s, XE_CPU, (int32)kpx_jit_cr_offset(cpu()));" % r,
                    "x86_shift_imm(*this, 5, %s, %d);" % (r, sh),
                    "x86_alu_r32_imm(*this, 4, %s, 1);" % r)
    m = re.match(r"gen_op_store_(T[012])_crb(\d+)$", name)
    if m:
        r, sh = TREG[m.group(1)], 31 - int(m.group(2))
        return emit("x86_mov_r32_r32(*this, XE_RAX, %s);" % r,
                    "x86_alu_r32_imm(*this, 4, XE_RAX, 1);",
                    "x86_shift_imm(*this, 4, XE_RAX, %d);" % sh,
                    "x86_mov_r32_m32(*this, XE_RCX, XE_CPU, (int32)kpx_jit_cr_offset(cpu()));",
                    "x86_alu_r32_imm(*this, 4, XE_RCX, ~(1u << %d));" % sh,
                    "x86_alu_r32_r32(*this, 1, XE_RCX, XE_RAX);",
                    "x86_mov_m32_r32(*this, XE_CPU, (int32)kpx_jit_cr_offset(cpu()), XE_RCX);")
    m = re.match(r"gen_op_load_(T[012])_crf?(\d+)$", name)
    if m:
        r, sh = TREG[m.group(1)], 28 - 4 * int(m.group(2))
        return emit("x86_mov_r32_m32(*this, %s, XE_CPU, (int32)kpx_jit_cr_offset(cpu()));" % r,
                    "x86_shift_imm(*this, 5, %s, %d);" % (r, sh),
                    "x86_alu_r32_imm(*this, 4, %s, 0xf);" % r)
    m = re.match(r"gen_op_store_T0_crf?(\d+)$", name)
    if m:
        sh = 28 - 4 * int(m.group(1))
        return emit("x86_mov_r32_r32(*this, XE_RAX, XE_T0);",
                    "x86_alu_r32_imm(*this, 4, XE_RAX, 0xf);",
                    "x86_shift_imm(*this, 4, XE_RAX, %d);" % sh,
                    "x86_mov_r32_m32(*this, XE_RCX, XE_CPU, (int32)kpx_jit_cr_offset(cpu()));",
                    "x86_alu_r32_imm(*this, 4, XE_RCX, ~(0xfu << %d));" % sh,
                    "x86_alu_r32_r32(*this, 1, XE_RCX, XE_RAX);",
                    "x86_mov_m32_r32(*this, XE_CPU, (int32)kpx_jit_cr_offset(cpu()), XE_RCX);")
    if name == "gen_op_mtcrf_T0_im":
        return emit("x86_mov_r32_m32(*this, XE_RAX, XE_CPU, (int32)kpx_jit_cr_offset(cpu()));",
                    "x86_alu_r32_imm(*this, 4, XE_RAX, ~(uint32)param1);",
                    "x86_mov_r32_r32(*this, XE_RCX, XE_T0);",
                    "x86_alu_r32_imm(*this, 4, XE_RCX, (uint32)param1);",
                    "x86_alu_r32_r32(*this, 1, XE_RAX, XE_RCX);",
                    "x86_mov_m32_r32(*this, XE_CPU, (int32)kpx_jit_cr_offset(cpu()), XE_RAX);")
    return None

# ------------------------------------------------------------------ memory ops

def _ea_eax(kind):
    if kind == "0":
        return ["x86_mov_r32_r32(*this, XE_RAX, XE_T1);"]
    if kind == "T2":
        return ["x86_mov_r32_r32(*this, XE_RAX, XE_T1);",
                "x86_alu_r32_r32(*this, 0, XE_RAX, XE_T2);"]
    return ["x86_mov_r32_r32(*this, XE_RAX, XE_T1);",
            "if ((uint32)param1) x86_alu_r32_imm(*this, 0, XE_RAX, (uint32)param1);"]

def _fastmem_x64(ea_lines, hot_lines, cold_lines):
    # Under x86_64 + (MEM_BULK | DIRECT_ADDRESSING | REAL_ADDRESSING):
    # 32-bit EA in eax zero-extends into rax.
    # Coarse filter: ea >= 0x5ff80000 (matches arm64's ea >> 19 >= 0xbff);
    # on macOS x86_64 without MEM_BULK, vm.hpp also redirects ea < 0x3000 to
    # gZeroPage, so check (ea - 0x3000) >= (0x5ff80000 - 0x3000) in one compare.
    fast = (
        list(ea_lines)
        + ["#if defined(__APPLE__) && !defined(MEM_BULK)",
           "x86_mov_r32_r32(*this, XE_RCX, XE_RAX);",
           "x86_alu_r32_imm(*this, 5, XE_RCX, 0x3000u);",
           "x86_alu_r32_imm(*this, 7, XE_RCX, 0x5ff80000u - 0x3000u);",
           "#else",
           "x86_alu_r32_imm(*this, 7, XE_RAX, 0x5ff80000u);",
           "#endif",
           "uint8 *j_slow = code_ptr();",
           "x86_jcc_rel8(*this, XE_CC_AE, 0);"]
        + list(hot_lines)
        + ["uint8 *j_done = code_ptr();",
           "x86_jmp_rel8(*this, 0);",
           "{ intptr d = code_ptr() - (j_slow + 2); assert(d >= -128 && d <= 127); j_slow[1] = (uint8)d; }"]
        + list(cold_lines)
        + ["{ intptr d = code_ptr() - (j_done + 2); assert(d >= -128 && d <= 127); j_done[1] = (uint8)d; }"]
    )
    legacy = list(ea_lines) + list(cold_lines)
    return "#if " + FASTMEM_COND + "\n" + emit(*fast) + "#else\n" + emit(*legacy) + "#endif\n"

MEM_READ = {
    "u8":  ("kpx_vm_read_1", None,
            ["x86_movzx_r32_m8_bi(*this, XE_T0, XE_VMBASE, XE_RAX);"]),
    "s8":  ("kpx_vm_read_1", "x86_movsx_r32_r8(*this, XE_T0, XE_RAX);",
            ["x86_movsx_r32_m8_bi(*this, XE_T0, XE_VMBASE, XE_RAX);"]),
    "u16": ("kpx_vm_read_2", None,
            ["x86_movzx_r32_m16_bi(*this, XE_T0, XE_VMBASE, XE_RAX);",
             "x86_bswap_r32(*this, XE_T0);",
             "x86_shift_imm(*this, 5, XE_T0, 16);"]),
    "s16": ("kpx_vm_read_2", "x86_movsx_r32_r16(*this, XE_T0, XE_RAX);",
            ["x86_movzx_r32_m16_bi(*this, XE_T0, XE_VMBASE, XE_RAX);",
             "x86_bswap_r32(*this, XE_T0);",
             "x86_shift_imm(*this, 7, XE_T0, 16);"]),
    "u32": ("kpx_vm_read_4", None,
            ["x86_mov_r32_m32_bi(*this, XE_T0, XE_VMBASE, XE_RAX);",
             "x86_bswap_r32(*this, XE_T0);"]),
    "s32": ("kpx_vm_read_4", None,
            ["x86_mov_r32_m32_bi(*this, XE_T0, XE_VMBASE, XE_RAX);",
             "x86_bswap_r32(*this, XE_T0);"]),
}
MEM_WRITE = {
    "8":  ("kpx_vm_write_1",
           ["x86_mov_m8_r8_bi(*this, XE_VMBASE, XE_RAX, XE_T0);"]),
    "16": ("kpx_vm_write_2",
           ["x86_mov_r32_r32(*this, XE_RCX, XE_T0);",
            "x86_rol_r16_8(*this, XE_RCX);",
            "x86_mov_m16_r16_bi(*this, XE_VMBASE, XE_RAX, XE_RCX);"]),
    "32": ("kpx_vm_write_4",
           ["x86_mov_r32_r32(*this, XE_RCX, XE_T0);",
            "x86_bswap_r32(*this, XE_RCX);",
            "x86_mov_m32_r32_bi(*this, XE_VMBASE, XE_RAX, XE_RCX);"]),
}

def mem(name):
    m = re.match(r"gen_op_load_(u8|s8|u16|s16|u32|s32)_T0_T1_(0|im|T2)$", name)
    if m:
        helper, ext, hot = MEM_READ[m.group(1)]
        cold = ["x86_call_1u(*this, (uintptr)&%s, XE_RAX);" % helper,
                ext if ext else "x86_mov_r32_r32(*this, XE_T0, XE_RAX);"]
        return _fastmem_x64(_ea_eax(m.group(2)), hot, cold)
    m = re.match(r"gen_op_store_(8|16|32)_T0_T1_(0|im|T2)$", name)
    if m:
        helper, hot = MEM_WRITE[m.group(1)]
        cold = ["x86_call_2uu(*this, (uintptr)&%s, XE_RAX, XE_T0);" % helper]
        return _fastmem_x64(_ea_eax(m.group(2)), hot, cold)
    m = re.match(r"gen_op_(lmw|stmw)_T0_(im|\d+)$", name)
    if m:
        helper = "kpx_op_" + m.group(1)
        r = "(uint32)param1" if m.group(2) == "im" else m.group(2)
        return emit("x86_call_3pui(*this, (uintptr)&%s, XE_CPU, XE_T0, %s);" % (helper, r))
    if name == "gen_op_lwarx_T0_T1":
        return emit("x86_call_2pu(*this, (uintptr)&kpx_op_lwarx, XE_CPU, XE_T1);",
                    "x86_mov_r32_r32(*this, XE_T0, XE_RAX);")
    if name == "gen_op_stwcx_T0_T1":
        return emit("x86_call_3puu(*this, (uintptr)&kpx_op_stwcx, XE_CPU, XE_T0, XE_T1);")
    if name == "gen_op_dcbz_T0":
        return emit("x86_call_1u(*this, (uintptr)&kpx_op_dcbz, XE_T0);")
    return None

# ------------------------------------------------------------------ branches

def branches(name):
    m = re.match(r"gen_op_prep_branch_bo_([01x]{4})$", name)
    if m:
        b0, b1, b2, b3 = m.group(1)
        if b0 == "0" and b2 != "0":
            # Condition-only branch: T1 is already 0/1 from load_T1_crb*
            if b1 == "1":
                return ""
            return emit("x86_alu_r32_imm(*this, 6, XE_T1, 1);")
        lines = []
        if b0 == "0":
            lines.append("x86_mov_r32_r32(*this, XE_RDX, XE_T1);")
            if b1 == "0":
                lines.append("x86_alu_r32_imm(*this, 6, XE_RDX, 1);")
        if b2 == "0":
            # --CTR; ctr_ok = (CTR == 0) if b3 == '1' else (CTR != 0)
            # Note: sub sets ZF and mov [CPU+ctr], eax preserves flags
            lines += [
                "x86_xor_zero(*this, XE_RCX);",
                "x86_mov_r32_m32(*this, XE_RAX, XE_CPU, (int32)kpx_jit_ctr_offset(cpu()));",
                "x86_alu_r32_imm(*this, 5, XE_RAX, 1);",
                "x86_mov_m32_r32(*this, XE_CPU, (int32)kpx_jit_ctr_offset(cpu()), XE_RAX);",
                "x86_setcc(*this, %s, XE_RCX);" % ("XE_CC_E" if b3 == "1" else "XE_CC_NE"),
            ]
        if b0 == "0" and b2 == "0":
            lines += ["x86_alu_r32_r32(*this, 4, XE_RDX, XE_RCX);",
                      "x86_mov_r32_r32(*this, XE_T1, XE_RDX);"]
        elif b2 == "0":
            lines.append("x86_mov_r32_r32(*this, XE_T1, XE_RCX);")
        else:
            lines.append("x86_mov_r32_imm(*this, XE_T1, 1);")
        return emit(*lines)
    if name == "gen_op_branch_1_im":
        return emit("x86_mov_m32_imm(*this, XE_CPU, (int32)kpx_jit_pc_offset(cpu()), (uint32)param1);")
    if name == "gen_op_branch_1_T0":
        return emit("x86_mov_m32_r32(*this, XE_CPU, (int32)kpx_jit_pc_offset(cpu()), XE_T0);")
    if name == "gen_op_branch_2_im_im":
        return emit(
            "x86_mov_r32_imm(*this, XE_RAX, (uint32)param2);",
            "x86_mov_r32_imm(*this, XE_RCX, (uint32)param1);",
            "x86_test_r32_r32(*this, XE_T1, XE_T1);",
            "x86_cmovcc(*this, XE_CC_NE, XE_RAX, XE_RCX);",
            "x86_mov_m32_r32(*this, XE_CPU, (int32)kpx_jit_pc_offset(cpu()), XE_RAX);")
    if name == "gen_op_branch_2_T0_im":
        return emit(
            "x86_mov_r32_imm(*this, XE_RAX, (uint32)param1);",
            "x86_test_r32_r32(*this, XE_T1, XE_T1);",
            "x86_cmovcc(*this, XE_CC_NE, XE_RAX, XE_T0);",
            "x86_mov_m32_r32(*this, XE_CPU, (int32)kpx_jit_pc_offset(cpu()), XE_RAX);")
    if name == "gen_op_branch_chain_1":
        return emit("x86_jmp_rel32(*this, 0);",
                    "jmp_addr[0] = code_ptr() - 4;")
    if name == "gen_op_branch_chain_2":
        return emit("x86_test_r32_r32(*this, XE_T1, XE_T1);",
                    "x86_jcc_rel8(*this, XE_CC_E, 5);",
                    "x86_jmp_rel32(*this, 0);",
                    "jmp_addr[0] = code_ptr() - 4;",
                    "x86_jmp_rel32(*this, 0);",
                    "jmp_addr[1] = code_ptr() - 4;")
    return None

# ------------------------------------------------------------------ floating point

FP2 = {
    "fadd": "kpx_fp_fadd", "fadds": "kpx_fp_fadds",
    "fsub": "kpx_fp_fsub", "fsubs": "kpx_fp_fsubs",
    "fmul": "kpx_fp_fmul", "fmuls": "kpx_fp_fmuls",
    "fdiv": "kpx_fp_fdiv", "fdivs": "kpx_fp_fdivs",
}
FP3 = {
    "fmadd": "kpx_fp_fmadd",   "fmadds": "kpx_fp_fmadds",
    "fmsub": "kpx_fp_fmsub",   "fmsubs": "kpx_fp_fmsubs",
    "fnmadd": "kpx_fp_fnmadd", "fnmadds": "kpx_fp_fnmadds",
    "fnmsub": "kpx_fp_fnmsub", "fnmsubs": "kpx_fp_fnmsubs",
}

def fp(name):
    m = re.match(r"gen_op_load_(FD|F[012])_FPR(\d+)$", name)
    if m:
        return emit("x86_movsd_xmm_m(*this, %s, XE_CPU, (int32)kpx_jit_fpr_offset(cpu(), %s));"
                    % (FREG[m.group(1)], m.group(2)))
    m = re.match(r"gen_op_store_(FD|F[012])_FPR(\d+)$", name)
    if m:
        return emit("x86_movsd_m_xmm(*this, XE_CPU, (int32)kpx_jit_fpr_offset(cpu(), %s), %s);"
                    % (m.group(2), FREG[m.group(1)]))
    m = re.match(r"gen_op_load_(double|single)_FD_T1_(0|im|T2)$", name)
    if m:
        if m.group(1) == "double":
            hot = ["x86_mov_r64_m64_bi(*this, XE_RCX, XE_VMBASE, XE_RAX);",
                   "x86_bswap_r64(*this, XE_RCX);",
                   "x86_movq_xmm_r64(*this, XE_FD, XE_RCX);"]
            cold = ["x86_call_u64_to_xmm(*this, (uintptr)&kpx_vm_read_8, XE_RAX, XE_FD);"]
            return _fastmem_x64(_ea_eax(m.group(2)), hot, cold)
        lines = _ea_eax(m.group(2))
        lines.append("x86_call_u64_to_xmm(*this, (uintptr)&kpx_fp_load_single, XE_RAX, XE_FD);")
        return emit(*lines)
    m = re.match(r"gen_op_store_(double|single)_F0_T1_(0|im|T2)$", name)
    if m:
        if m.group(1) == "double":
            hot = ["x86_movq_r64_xmm(*this, XE_RCX, XE_F0);",
                   "x86_bswap_r64(*this, XE_RCX);",
                   "x86_mov_m64_r64_bi(*this, XE_VMBASE, XE_RAX, XE_RCX);"]
            cold = ["x86_call_u32_xmm64(*this, (uintptr)&kpx_vm_write_8, XE_RAX, XE_F0);"]
            return _fastmem_x64(_ea_eax(m.group(2)), hot, cold)
        lines = _ea_eax(m.group(2))
        lines.append("x86_call_u32_xmm64(*this, (uintptr)&kpx_fp_store_single, XE_RAX, XE_F0);")
        return emit(*lines)
    m = re.match(r"gen_op_fmov_(FD|F[012])_(FD|F[012])$", name)
    if m:
        return emit("x86_movsd_xmm_xmm(*this, %s, %s);" % (FREG[m.group(1)], FREG[m.group(2)]))
    if name == "gen_op_fmr_FD_F0":
        return emit("x86_movsd_xmm_xmm(*this, XE_FD, XE_F0);")
    if name == "gen_op_fabs_FD_F0":
        # Clear bit 63: movsd xmm7, xmm4; pcmpeqd xmm0, xmm0; psrlq xmm0, 1; pand xmm7, xmm0
        return emit("x86_movsd_xmm_xmm(*this, XE_FD, XE_F0);",
                    "x86_sse2_rr(*this, 0x76, 0, 0);",
                    "x86_psrlq_imm(*this, 0, 1);",
                    "x86_sse2_rr(*this, 0xdb, XE_FD, 0);")
    if name == "gen_op_fnabs_FD_F0":
        # Set bit 63: movsd xmm7, xmm4; pcmpeqd xmm0, xmm0; psllq xmm0, 63; por xmm7, xmm0
        return emit("x86_movsd_xmm_xmm(*this, XE_FD, XE_F0);",
                    "x86_sse2_rr(*this, 0x76, 0, 0);",
                    "x86_psllq_imm(*this, 0, 63);",
                    "x86_sse2_rr(*this, 0xeb, XE_FD, 0);")
    if name == "gen_op_fneg_FD_F0":
        # Flip bit 63: movsd xmm7, xmm4; pcmpeqd xmm0, xmm0; psllq xmm0, 63; pxor xmm7, xmm0
        return emit("x86_movsd_xmm_xmm(*this, XE_FD, XE_F0);",
                    "x86_sse2_rr(*this, 0x76, 0, 0);",
                    "x86_psllq_imm(*this, 0, 63);",
                    "x86_sse2_rr(*this, 0xef, XE_FD, 0);")
    m = re.match(r"gen_op_(f(?:add|sub|mul|div)s?)_FD_F0_F1$", name)
    if m and m.group(1) in FP2:
        return emit("x86_call_fp2(*this, (uintptr)&%s, XE_F0, XE_F1);" % FP2[m.group(1)])
    m = re.match(r"gen_op_(fn?m(?:add|sub)s?)_FD_F0_F1_F2$", name)
    if m and m.group(1) in FP3:
        return emit("x86_call_fp3(*this, (uintptr)&%s, XE_F0, XE_F1, XE_F2);" % FP3[m.group(1)])
    return None

# ------------------------------------------------------------------ AltiVec / SSE2

def _store_xmm_to_vd(xmm):
    return [
        "#if defined(__x86_64__)",
        "x86_movdqu_m_xmm(*this, XE_VD, 0, %d);" % xmm,
        "#else",
        "x86_load_vd(*this, XE_RAX);",
        "x86_movdqu_m_xmm(*this, XE_RAX, 0, %d);" % xmm,
        "#endif",
    ]

def _vec2_sse2(op_lines):
    lines = [
        "x86_movdqu_xmm_m(*this, 0, XE_T0, 0);",
        "x86_movdqu_xmm_m(*this, 1, XE_T1, 0);",
    ] + list(op_lines) + _store_xmm_to_vd(0)
    return emit(*lines)

SSE2_VEC2 = {
    "vaddfp_VD_V0_V1": ["x86_sse_rr(*this, 0x58, 0, 1);"],
    "vsubfp_VD_V0_V1": ["x86_sse_rr(*this, 0x5c, 0, 1);"],
    "vand_VD_V0_V1":   ["x86_sse2_rr(*this, 0xdb, 0, 1);"],
    "mmx_vand":        ["x86_sse2_rr(*this, 0xdb, 0, 1);"],
    "vandc_VD_V0_V1":  ["x86_sse2_rr(*this, 0xdf, 1, 0);", "x86_sse2_rr(*this, 0x6f, 0, 1);"],
    "mmx_vandc":       ["x86_sse2_rr(*this, 0xdf, 1, 0);", "x86_sse2_rr(*this, 0x6f, 0, 1);"],
    "vor_VD_V0_V1":    ["x86_sse2_rr(*this, 0xeb, 0, 1);"],
    "mmx_vor":         ["x86_sse2_rr(*this, 0xeb, 0, 1);"],
    "vxor_VD_V0_V1":   ["x86_sse2_rr(*this, 0xef, 0, 1);"],
    "mmx_vxor":        ["x86_sse2_rr(*this, 0xef, 0, 1);"],
    "vnor_VD_V0_V1":   ["x86_sse2_rr(*this, 0xeb, 0, 1);", "x86_sse2_rr(*this, 0x76, 1, 1);", "x86_sse2_rr(*this, 0xef, 0, 1);"],
    "mmx_vnor":        ["x86_sse2_rr(*this, 0xeb, 0, 1);", "x86_sse2_rr(*this, 0x76, 1, 1);", "x86_sse2_rr(*this, 0xef, 0, 1);"],
    "mmx_vaddubm":     ["x86_sse2_rr(*this, 0xfc, 0, 1);"],
    "mmx_vadduhm":     ["x86_sse2_rr(*this, 0xfd, 0, 1);"],
    "mmx_vadduwm":     ["x86_sse2_rr(*this, 0xfe, 0, 1);"],
    "mmx_vsububm":     ["x86_sse2_rr(*this, 0xf8, 0, 1);"],
    "mmx_vsubuhm":     ["x86_sse2_rr(*this, 0xf9, 0, 1);"],
    "mmx_vsubuwm":     ["x86_sse2_rr(*this, 0xfa, 0, 1);"],
    "mmx_vmaxsh":      ["x86_sse2_rr(*this, 0xee, 0, 1);"],
    "mmx_vmaxub":      ["x86_sse2_rr(*this, 0xde, 0, 1);"],
    "mmx_vminsh":      ["x86_sse2_rr(*this, 0xea, 0, 1);"],
    "mmx_vminub":      ["x86_sse2_rr(*this, 0xda, 0, 1);"],
    "mmx_vcmpequb":    ["x86_sse2_rr(*this, 0x74, 0, 1);"],
    "mmx_vcmpequh":    ["x86_sse2_rr(*this, 0x75, 0, 1);"],
    "mmx_vcmpequw":    ["x86_sse2_rr(*this, 0x76, 0, 1);"],
    "mmx_vcmpgtsb":    ["x86_sse2_rr(*this, 0x64, 0, 1);"],
    "mmx_vcmpgtsh":    ["x86_sse2_rr(*this, 0x65, 0, 1);"],
    "mmx_vcmpgtsw":    ["x86_sse2_rr(*this, 0x66, 0, 1);"],
}

def vec(name):
    m = re.match(r"gen_op_load_ad_(VD|V[012])_VR(\d+)$", name)
    if m:
        vr_off = "(int32)kpx_jit_vr_offset(cpu(), %s)" % m.group(2)
        if m.group(1) == "VD":
            return emit(
                "#if defined(__x86_64__)",
                "x86_lea_p(*this, XE_VD, XE_CPU, %s);" % vr_off,
                "#else",
                "x86_lea_p(*this, XE_RAX, XE_CPU, %s);" % vr_off,
                "x86_store_vd(*this, XE_RAX);",
                "#endif")
        dst = {"V0": "XE_T0", "V1": "XE_T1", "V2": "XE_T2"}[m.group(1)]
        return emit("x86_lea_p(*this, %s, XE_CPU, %s);" % (dst, vr_off))
    short = name[len("gen_op_"):]
    if short in SSE2_VEC2:
        return _vec2_sse2(SSE2_VEC2[short])
    if name == "gen_op_vmaddfp_VD_V0_V1_V2":
        return emit(
            "x86_movdqu_xmm_m(*this, 0, XE_T0, 0);",
            "x86_movdqu_xmm_m(*this, 1, XE_T2, 0);",
            "x86_sse_rr(*this, 0x59, 0, 1);",
            "x86_movdqu_xmm_m(*this, 2, XE_T1, 0);",
            "x86_sse_rr(*this, 0x58, 0, 2);",
            *_store_xmm_to_vd(0))
    if name == "gen_op_vnmsubfp_VD_V0_V1_V2":
        # -(vA * vC - vB) = vB - vA * vC
        return emit(
            "x86_movdqu_xmm_m(*this, 0, XE_T0, 0);",
            "x86_movdqu_xmm_m(*this, 1, XE_T2, 0);",
            "x86_sse_rr(*this, 0x59, 0, 1);",
            "x86_movdqu_xmm_m(*this, 2, XE_T1, 0);",
            "x86_sse_rr(*this, 0x5c, 2, 0);",
            *_store_xmm_to_vd(2))
    if name == "gen_op_record_cr6_VD":
        # CR6 (bits 7..4): bit7 = all 1s (pmovmskb == 0xffff), bit5 = all 0s (pmovmskb == 0)
        return emit(
            "#if defined(__x86_64__)",
            "x86_movdqu_xmm_m(*this, 0, XE_VD, 0);",
            "#else",
            "x86_load_vd(*this, XE_RAX);",
            "x86_movdqu_xmm_m(*this, 0, XE_RAX, 0);",
            "#endif",
            "x86_pmovmskb(*this, XE_RDX, 0);",
            "x86_xor_zero(*this, XE_RAX);",
            "x86_xor_zero(*this, XE_RCX);",
            "x86_alu_r32_imm(*this, 7, XE_RDX, 0xffffu);",
            "x86_setcc(*this, XE_CC_E, XE_RAX);",
            "x86_shift_imm(*this, 4, XE_RAX, 7);",
            "x86_test_r32_r32(*this, XE_RDX, XE_RDX);",
            "x86_setcc(*this, XE_CC_E, XE_RCX);",
            "x86_shift_imm(*this, 4, XE_RCX, 5);",
            "x86_alu_r32_r32(*this, 1, XE_RAX, XE_RCX);",
            "x86_mov_r32_m32(*this, XE_RCX, XE_CPU, (int32)kpx_jit_cr_offset(cpu()));",
            "x86_alu_r32_imm(*this, 4, XE_RCX, ~0xf0u);",
            "x86_alu_r32_r32(*this, 1, XE_RCX, XE_RAX);",
            "x86_mov_m32_r32(*this, XE_CPU, (int32)kpx_jit_cr_offset(cpu()), XE_RCX);")
    if name == "gen_op_mfvscr_VD":
        return emit(
            "x86_load_vd(*this, XE_RAX);",
            "x86_mov_r32_m32(*this, XE_RCX, XE_CPU, (int32)kpx_jit_vscr_offset(cpu()));",
            "x86_mov_m32_r32(*this, XE_RAX, 12, XE_RCX);",
            "x86_mov_m32_imm(*this, XE_RAX, 0, 0);",
            "x86_mov_m32_imm(*this, XE_RAX, 4, 0);",
            "x86_mov_m32_imm(*this, XE_RAX, 8, 0);")
    if name == "gen_op_mtvscr_V0":
        return emit(
            "x86_load_vd(*this, XE_RAX);",
            "x86_mov_r32_m32(*this, XE_RCX, XE_RAX, 12);",
            "x86_mov_m32_r32(*this, XE_CPU, (int32)kpx_jit_vscr_offset(cpu()), XE_RCX);")
    if name == "gen_op_load_vect_VD_T0":
        return emit("x86_load_vd(*this, XE_RAX);",
                    "x86_call_3ppu(*this, (uintptr)&kpx_op_load_vect, XE_CPU, XE_RAX, XE_T0);")
    if name == "gen_op_store_vect_VD_T0":
        return emit("x86_load_vd(*this, XE_RAX);",
                    "x86_call_3ppu(*this, (uintptr)&kpx_op_store_vect, XE_CPU, XE_RAX, XE_T0);")
    if name == "gen_op_load_word_VD_T0":
        return emit("x86_load_vd(*this, XE_RAX);",
                    "x86_call_3ppu(*this, (uintptr)&kpx_op_load_word_vect, XE_CPU, XE_RAX, XE_T0);")
    if name == "gen_op_store_word_VD_T0":
        return emit("x86_load_vd(*this, XE_RAX);",
                    "x86_call_3ppu(*this, (uintptr)&kpx_op_store_word_vect, XE_CPU, XE_RAX, XE_T0);")
    return None

def body_for(name):
    if name in REAL:
        return REAL[name]
    for fn in (moves, alu, shifts, xer_ops, compares, cr_ops, mem, branches, fp, vec):
        b = fn(name)
        if b is not None:
            return b
    return None

def load_manifest(path):
    sections = {"basic": [], "ppc": []}
    cur = None
    with open(path) as f:
        for raw in f:
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            if line == "[basic]":
                cur = "basic"
            elif line == "[ppc]":
                cur = "ppc"
            elif cur is not None:
                nm, args = line.split("|", 1)
                sections[cur].append((nm, args))
    return sections

def convert(ops, dst_path, dst_name, is_basic):
    out = [HEADER % dst_name]
    if is_basic: out.append(CST)
    real = stub = 0
    for nm, args in ops:
        gate = "#ifdef DYNGEN_IMPL\n"
        if nm == "gen_op_spcflags_check":
            gate += "#define HAVE_gen_op_spcflags_check\n"
        out.append("\nDEFINE_GEN(%s,void,(%s))\n%s{\n" % (nm, args, gate))
        b = body_for(nm)
        if b is not None:
            out.append(b); real += 1
        else:
            out.append('\tkpx_jit_unimplemented_op("%s");\n' % nm); stub += 1
        out.append("}\n#endif\n")
    out.append(FOOTER)
    open(dst_path, "w").write("".join(out))
    print("%s: %d ops (%d real, %d stub)" % (dst_name, len(ops), real, stub))

if __name__ == "__main__":
    ap = argparse.ArgumentParser(description="Generate x86_64/x86_32 Kheperix dyngen ops headers.")
    ap.add_argument("--outdir", default=".", help="Directory to write basic-dyngen-ops.hpp and ppc-dyngen-ops.hpp")
    ap.add_argument("--manifest", default=MANIFEST, help="Path to dyngen-ops-list.txt")
    args = ap.parse_args()
    os.makedirs(args.outdir, exist_ok=True)
    sections = load_manifest(args.manifest)
    convert(sections["basic"], os.path.join(args.outdir, "basic-dyngen-ops.hpp"), "basic-dyngen-ops.hpp", True)
    convert(sections["ppc"], os.path.join(args.outdir, "ppc-dyngen-ops.hpp"), "ppc-dyngen-ops.hpp", False)
