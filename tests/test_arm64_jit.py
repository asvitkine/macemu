#!/usr/bin/env python3
"""Verify the SheepShaver PPC-to-ARM64 JIT backend.

1. On all hosts: verifies that gen-arm64-ops.py reproduces the committed
   basic-dyngen-ops-arm64.hpp and ppc-dyngen-ops-arm64.hpp with zero stubs.
2. On arm64/aarch64 hosts: compiles and executes a lockstep differential test
   harness comparing the Kheperix ARM64 JIT against the interpreter across
   integer, carry/XER, shift/rotate, branch/loop chaining, memory, FP, and
   AltiVec/NEON instructions, plus the W^X code-memory self-test.
"""
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KPX = ROOT / "SheepShaver/src/kpx_cpu"
DYNGEN_DIR = ROOT / "SheepShaver/src/Unix/dyngen_precompiled"

SHIM_CONFIG_H = """\
#ifndef CONFIG_H
#define CONFIG_H
#define ENABLE_DYNGEN 1
#define EMULATED_PPC 1
#define HAVE_MMAP_VM 1
#define HAVE_MMAP_ANON 1
#define HAVE_SIGSEGV_SKIP_INSTRUCTION 0
#define SIZEOF_SHORT 2
#define SIZEOF_INT 4
#define SIZEOF_LONG 8
#define SIZEOF_LONG_LONG 8
#define SIZEOF_FLOAT 4
#define SIZEOF_DOUBLE 8
#define SIZEOF_VOID_P 8
#define WORDS_BIGENDIAN 0
#define REAL_ADDRESSING 0
#define DIRECT_ADDRESSING 1
#define MEM_BULK 1
#define HAVE_FENV_H 1
#endif
"""

SHIM_SYSDEPS_H = """\
#ifndef SYSDEPS_H
#define SYSDEPS_H

#include "config.h"
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <math.h>
#include <fenv.h>
#include <unistd.h>
#include <sys/mman.h>

typedef int8_t int8;
typedef uint8_t uint8;
typedef int16_t int16;
typedef uint16_t uint16;
typedef int32_t int32;
typedef uint32_t uint32;
typedef int64_t int64;
typedef uint64_t uint64;
typedef uintptr_t uintptr;
typedef intptr_t intptr;

#define VAL64(a) (a##LL)
#define UVAL64(a) (a##ULL)

#define PPC_ENABLE_JIT 1
#define PPC_REENTRANT_JIT 0
#define PPC_CHECK_INTERRUPTS 0
#define PPC_DECODE_CACHE 0
#define PPC_FLIGHT_RECORDER 0
#define KPX_MAX_CPUS 1

#define X86_FLAT_REGISTERS 0
#define USE_PREFETCH_BUFFER 0

extern uint32 ROMBase;
extern uint32 TBFreq;
extern bool PrefsFindBool(const char *);
extern void QuitEmulator(void);
extern void ErrorAlert(const char *);
static inline uint64 GetTicks_usec(void) { return 0; }

static inline uint16 bswap_16(uint16 x) { return __builtin_bswap16(x); }
static inline uint32 bswap_32(uint32 x) { return __builtin_bswap32(x); }
static inline uint64 bswap_64(uint64 x) { return __builtin_bswap64(x); }

#define do_get_mem_byte(a) (*(uint8 *)(a))
#define do_get_mem_word(a) bswap_16(*(uint16 *)(a))
#define do_get_mem_long(a) bswap_32(*(uint32 *)(a))
#define do_put_mem_byte(a, v) (*(uint8 *)(a) = (v))
#define do_put_mem_word(a, v) (*(uint16 *)(a) = bswap_16(v))
#define do_put_mem_long(a, v) (*(uint32 *)(a) = bswap_32(v))

#endif
"""

HARNESS_CPP = r"""
#include "sysdeps.h"
#include "vm_alloc.h"
#include "cpu/ppc/ppc-cpu.hpp"
#include "cpu/ppc/ppc-operations.hpp"
#include "cpu/jit/jit-wx.hpp"
#include <vector>

uint32 ROMBase = 0xf0000000u;
uint32 TBFreq = 1000000;
uint32 PVR = 0x000c0000u;
uintptr VMBaseDiff = 0;
uint8 gZeroPage[0x3000];
uint8 gKernelData[0x2000];
bool PrefsFindBool(const char *) { return false; }
void HandleInterrupt(powerpc_registers *) {}
void QuitEmulator(void) { fprintf(stderr, "Unexpected QuitEmulator\n"); abort(); }
void ErrorAlert(const char *s) { fprintf(stderr, "ErrorAlert: %s\n", s); }

// Minimal POSIX vm_alloc implementation for the standalone test binary
int vm_init(void) { return 0; }
void vm_exit(void) {}
int vm_get_page_size(void) { return (int)sysconf(_SC_PAGESIZE); }
void *vm_acquire(size_t size, int options) {
    (void)options;
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return (p == MAP_FAILED) ? VM_MAP_FAILED : p;
}
int vm_release(void *addr, size_t size) { return munmap(addr, size); }
int vm_protect(void *addr, size_t size, int prot) {
    int p = 0;
    if (prot & VM_PAGE_READ) p |= PROT_READ;
    if (prot & VM_PAGE_WRITE) p |= PROT_WRITE;
    if (prot & VM_PAGE_EXECUTE) p |= PROT_EXEC;
    return mprotect(addr, size, p);
}

// Minimal test CPU that registers major opcode 6 (SHEEP):
//   op == 1 (0x18000001): EXEC_RETURN (stop execution)
//   op == 3 (0x18000003): continuable EmulOp (r30 += 1, pc += 4)
class test_ppc_cpu : public powerpc_cpu {
public:
    test_ppc_cpu() {
        static const instr_info_t sheep_ii = {
            "sheep",
            (execute_pmf)&test_ppc_cpu::execute_test_sheep,
            PPC_I(MAX),
            D_form, 6, 0, CFLOW_JUMP | CFLOW_TRAP
        };
        init_decoder_entry(&sheep_ii);
    }
    void execute_test_sheep(uint32 opcode) {
        uint32 op = opcode & 0x3f;
        if (op == 1) {
            jit_regs().spcflags.set(SPCFLAG_CPU_EXEC_RETURN);
            return;
        }
        if (op == 3) {
            jit_regs().gpr[30] += 1;
            jit_regs().pc += 4;
            return;
        }
        fprintf(stderr, "Unknown test sheep op %u\n", op);
        abort();
    }
    void set_gpr(int r, uint32 v) { jit_regs().gpr[r] = v; }
    uint32 get_gpr(int r) const { return const_cast<test_ppc_cpu *>(this)->jit_regs().gpr[r]; }
    uint32 get_cr() const { return const_cast<test_ppc_cpu *>(this)->jit_regs().cr.get(); }
    uint32 get_xer() const { return const_cast<test_ppc_cpu *>(this)->jit_regs().xer.get(); }
    uint32 get_lr() const { return const_cast<test_ppc_cpu *>(this)->jit_regs().lr; }
    uint32 get_ctr() const { return const_cast<test_ppc_cpu *>(this)->jit_regs().ctr; }
    void set_fpr(int r, double v) { jit_regs().fpr[r].d = v; }
    double get_fpr(int r) const { return const_cast<test_ppc_cpu *>(this)->jit_regs().fpr[r].d; }
    uint32 get_fpscr() const { return const_cast<test_ppc_cpu *>(this)->jit_regs().fpscr; }
    void set_vr(int r, uint32 w0, uint32 w1, uint32 w2, uint32 w3) {
        jit_regs().vr[r].w[0] = w0; jit_regs().vr[r].w[1] = w1;
        jit_regs().vr[r].w[2] = w2; jit_regs().vr[r].w[3] = w3;
    }
    powerpc_vr get_vr(int r) const { return const_cast<test_ppc_cpu *>(this)->jit_regs().vr[r]; }
    uint32 get_vscr() const { return const_cast<test_ppc_cpu *>(this)->jit_regs().vscr.get(); }
    void set_vscr(uint32 v) { jit_regs().vscr.set(v); }
    void reset_state() {
        for (int i = 0; i < 32; i++) {
            jit_regs().gpr[i] = 0;
            jit_regs().fpr[i].d = 0.0;
            set_vr(i, 0, 0, 0, 0);
        }
        jit_regs().cr.set(0);
        jit_regs().xer.set(0);
        jit_regs().lr = 0;
        jit_regs().ctr = 0;
        jit_regs().fpscr = 0;
        jit_regs().vscr.set(0);
        jit_regs().spcflags.init();
    }
};

// Big-endian PPC instruction encoders
static uint32 enc_addi(int rd, int ra, int16 simm) { return (14u<<26)|(rd<<21)|(ra<<16)|(uint16)simm; }
static uint32 enc_addis(int rd, int ra, int16 simm) { return (15u<<26)|(rd<<21)|(ra<<16)|(uint16)simm; }
static uint32 enc_ori(int ra, int rs, uint16 uimm) { return (24u<<26)|(rs<<21)|(ra<<16)|uimm; }
static uint32 enc_xo(int rd, int ra, int rb, int xo, int rc=0) { return (31u<<26)|(rd<<21)|(ra<<16)|(rb<<11)|(xo<<1)|rc; }
static uint32 enc_x(int rs, int ra, int rb, int xo, int rc=0) { return (31u<<26)|(rs<<21)|(ra<<16)|(rb<<11)|(xo<<1)|rc; }
static uint32 enc_rlwinm(int ra, int rs, int sh, int mb, int me, int rc=0) {
    return (21u<<26)|(rs<<21)|(ra<<16)|(sh<<11)|(mb<<6)|(me<<1)|rc;
}
static uint32 enc_rlwimi(int ra, int rs, int sh, int mb, int me, int rc=0) {
    return (20u<<26)|(rs<<21)|(ra<<16)|(sh<<11)|(mb<<6)|(me<<1)|rc;
}
static uint32 enc_lwz(int rd, int ra, int16 d) { return (32u<<26)|(rd<<21)|(ra<<16)|(uint16)d; }
static uint32 enc_stw(int rs, int ra, int16 d) { return (36u<<26)|(rs<<21)|(ra<<16)|(uint16)d; }
static uint32 enc_lbz(int rd, int ra, int16 d) { return (34u<<26)|(rd<<21)|(ra<<16)|(uint16)d; }
static uint32 enc_stb(int rs, int ra, int16 d) { return (38u<<26)|(rs<<21)|(ra<<16)|(uint16)d; }
static uint32 enc_lha(int rd, int ra, int16 d) { return (42u<<26)|(rd<<21)|(ra<<16)|(uint16)d; }
static uint32 enc_sth(int rs, int ra, int16 d) { return (44u<<26)|(rs<<21)|(ra<<16)|(uint16)d; }
static uint32 enc_mtctr(int rs) { return (31u<<26)|(rs<<21)|(9u<<16)|(467u<<1); }
static uint32 enc_bdnz(int16 disp_bytes) { return (16u<<26)|(16u<<21)|(0u<<16)|((uint16)disp_bytes & 0xfffc); }
static uint32 enc_b(int32 disp_bytes, int lk=0) { return (18u<<26)|((uint32)disp_bytes & 0x03fffffc)|lk; }
static uint32 enc_blr() { return (19u<<26)|(20u<<21)|(16u<<1); }
static uint32 enc_cmpw(int crf, int ra, int rb) { return (31u<<26)|(crf<<23)|(ra<<16)|(rb<<11)|(0u<<1); }
static uint32 enc_lfs(int fd, int ra, int16 d) { return (48u<<26)|(fd<<21)|(ra<<16)|(uint16)d; }
static uint32 enc_lfd(int fd, int ra, int16 d) { return (50u<<26)|(fd<<21)|(ra<<16)|(uint16)d; }
static uint32 enc_stfs(int fs, int ra, int16 d) { return (52u<<26)|(fs<<21)|(ra<<16)|(uint16)d; }
static uint32 enc_stfd(int fs, int ra, int16 d) { return (54u<<26)|(fs<<21)|(ra<<16)|(uint16)d; }
static uint32 enc_fadd(int fd, int fa, int fb) { return (63u<<26)|(fd<<21)|(fa<<16)|(fb<<11)|(21u<<1); }
static uint32 enc_fmul(int fd, int fa, int fc) { return (63u<<26)|(fd<<21)|(fa<<16)|(fc<<6)|(25u<<1); }
static uint32 enc_fmadd(int fd, int fa, int fb, int fc) { return (63u<<26)|(fd<<21)|(fa<<16)|(fb<<11)|(fc<<6)|(29u<<1); }
static uint32 enc_vx(int vd, int va, int vb, int xo) { return (4u<<26)|(vd<<21)|(va<<16)|(vb<<11)|xo; }
static uint32 enc_va(int vd, int va, int vb, int vc, int xo) { return (4u<<26)|(vd<<21)|(va<<16)|(vb<<11)|(vc<<6)|xo; }
static const uint32 PPC_STOP = (6u << 26) | 1u;
static const uint32 PPC_EMULOP_INC_R30 = (6u << 26) | 3u;

static void write_prog(uint8 *mem, const std::vector<uint32> &insns) {
    for (size_t i = 0; i < insns.size(); i++)
        do_put_mem_long(mem + i * 4, insns[i]);
}

static const uint32 GUEST_CODE_BASE = 0x00010000u;
static const uint32 GUEST_DATA_BASE = 0x00012000u;

static int compare_run(const char *name, uint8 *arena,
                       const std::vector<uint32> &prog,
                       void (*init_fn)(test_ppc_cpu &, uint8 *) = nullptr) {
    uint8 *code_mem = arena + GUEST_CODE_BASE;
    uint8 *data_mem = arena + GUEST_DATA_BASE;
    uint8 data_interp[256], data_jit[256];

    write_prog(code_mem, prog);

    memset(data_mem, 0, 256);
    test_ppc_cpu cpu_interp;
    cpu_interp.reset_state();
    cpu_interp.set_gpr(1, GUEST_DATA_BASE);
    if (init_fn) init_fn(cpu_interp, data_mem);
    cpu_interp.execute(GUEST_CODE_BASE);
    memcpy(data_interp, data_mem, 256);

    memset(data_mem, 0, 256);
    test_ppc_cpu cpu_jit;
    cpu_jit.enable_jit();
    if (!cpu_jit.jit_enabled()) {
        fprintf(stderr, "FAIL [%s]: enable_jit() did not activate JIT\n", name);
        return 1;
    }
    cpu_jit.reset_state();
    cpu_jit.set_gpr(1, GUEST_DATA_BASE);
    if (init_fn) init_fn(cpu_jit, data_mem);
    cpu_jit.execute(GUEST_CODE_BASE);
    memcpy(data_jit, data_mem, 256);

    int errs = 0;
    for (int i = 0; i < 32; i++) {
        if (i == 1) continue; // base data ptr differs between runs
        if (cpu_interp.get_gpr(i) != cpu_jit.get_gpr(i)) {
            fprintf(stderr, "FAIL [%s] r%d: interp=0x%08x jit=0x%08x\n",
                    name, i, cpu_interp.get_gpr(i), cpu_jit.get_gpr(i));
            errs++;
        }
    }
    if (cpu_interp.get_cr() != cpu_jit.get_cr()) {
        fprintf(stderr, "FAIL [%s] CR: interp=0x%08x jit=0x%08x\n", name, cpu_interp.get_cr(), cpu_jit.get_cr());
        errs++;
    }
    if (cpu_interp.get_xer() != cpu_jit.get_xer()) {
        fprintf(stderr, "FAIL [%s] XER: interp=0x%08x jit=0x%08x\n", name, cpu_interp.get_xer(), cpu_jit.get_xer());
        errs++;
    }
    if (cpu_interp.get_lr() != cpu_jit.get_lr()) {
        fprintf(stderr, "FAIL [%s] LR: interp=0x%08x jit=0x%08x\n", name, cpu_interp.get_lr(), cpu_jit.get_lr());
        errs++;
    }
    if (cpu_interp.get_ctr() != cpu_jit.get_ctr()) {
        fprintf(stderr, "FAIL [%s] CTR: interp=0x%08x jit=0x%08x\n", name, cpu_interp.get_ctr(), cpu_jit.get_ctr());
        errs++;
    }
    if (cpu_interp.get_fpscr() != cpu_jit.get_fpscr()) {
        fprintf(stderr, "FAIL [%s] FPSCR: interp=0x%08x jit=0x%08x\n", name, cpu_interp.get_fpscr(), cpu_jit.get_fpscr());
        errs++;
    }
    if (cpu_interp.get_vscr() != cpu_jit.get_vscr()) {
        fprintf(stderr, "FAIL [%s] VSCR: interp=0x%08x jit=0x%08x\n", name, cpu_interp.get_vscr(), cpu_jit.get_vscr());
        errs++;
    }
    for (int i = 0; i < 32; i++) {
        uint64 a, b;
        double da = cpu_interp.get_fpr(i), db = cpu_jit.get_fpr(i);
        memcpy(&a, &da, 8); memcpy(&b, &db, 8);
        if (a != b) {
            fprintf(stderr, "FAIL [%s] f%d: interp=%g (0x%016llx) jit=%g (0x%016llx)\n",
                    name, i, da, (unsigned long long)a, db, (unsigned long long)b);
            errs++;
        }
    }
    for (int i = 0; i < 32; i++) {
        powerpc_vr va = cpu_interp.get_vr(i), vb = cpu_jit.get_vr(i);
        if (memcmp(&va, &vb, sizeof(va)) != 0) {
            fprintf(stderr, "FAIL [%s] v%d: interp=%08x.%08x.%08x.%08x jit=%08x.%08x.%08x.%08x\n",
                    name, i, va.w[0], va.w[1], va.w[2], va.w[3], vb.w[0], vb.w[1], vb.w[2], vb.w[3]);
            errs++;
        }
    }
    if (memcmp(data_interp, data_jit, sizeof(data_interp)) != 0) {
        fprintf(stderr, "FAIL [%s] data memory mismatch\n", name);
        errs++;
    }
    if (errs == 0)
        printf("PASS [%s]\n", name);
    return errs;
}

int main() {
    vm_init();

    if (!jit_wx_selftest()) {
        fprintf(stderr, "FAIL: jit_wx_selftest() failed\n");
        return 1;
    }
    printf("PASS [jit_wx_selftest]\n");

    uint8 *arena = (uint8 *)mmap(NULL, 128 * 1024,
                                 PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANON, -1, 0);
    if (arena == MAP_FAILED) {
        fprintf(stderr, "FAIL: could not map test arena\n");
        return 1;
    }
    VMBaseDiff = (uintptr)arena;

    int failures = 0;

    // 1. Integer arithmetic, carry/XER, multiply, divide, shifts, rotates
    failures += compare_run("integer_alu_xer_rot", arena, {
        enc_addis(3, 0, (int16)0x7fff),
        enc_ori(3, 3, 0xffff),
        enc_addi(4, 0, 12345),
        enc_xo(5, 3, 4, 10, 1),          // addc. r5, r3, r4 (sets CA + CR0)
        enc_xo(6, 5, 4, 138, 1),         // adde. r6, r5, r4
        enc_xo(7, 4, 3, 8, 1),           // subfc. r7, r4, r3
        enc_xo(8, 7, 4, 136, 1),         // subfe. r8, r7, r4
        enc_xo(9, 4, 5, 235, 0),         // mullw r9, r4, r5
        enc_xo(10, 4, 5, 75, 0),         // mulhw r10, r4, r5
        enc_xo(11, 4, 5, 11, 0),         // mulhwu r11, r4, r5
        enc_xo(12, 3, 4, 491, 0),        // divw r12, r3, r4
        enc_xo(13, 3, 4, 459, 0),        // divwu r13, r3, r4
        enc_x(3, 14, 0, 26, 1),          // cntlzw. r14, r3
        enc_rlwinm(15, 3, 7, 4, 27, 1),  // rlwinm.
        enc_rlwimi(15, 4, 13, 8, 23, 0), // rlwimi
        enc_cmpw(2, 12, 13),             // cmpw cr2, r12, r13
        PPC_STOP,
    });

    // 2. Loop + block chaining + bl/blr + continuable EmulOp trap chaining
    failures += compare_run("branch_loop_and_trap_chaining", arena, {
        enc_addi(3, 0, 0),
        enc_addi(4, 0, 100),
        enc_mtctr(4),
        // loop: r3 += r4; EmulOp(r30++); r4 -= 1; bdnz -12
        enc_xo(3, 3, 4, 266, 0),         // add r3, r3, r4
        PPC_EMULOP_INC_R30,              // continuable EmulOp inside loop
        enc_addi(4, 4, -1),
        enc_bdnz(-12),
        enc_b(8, 1),                     // bl +8 (skip stop)
        PPC_STOP,
        enc_addi(3, 3, 77),              // callee: r3 += 77; blr
        enc_blr(),
    });

    // 3. Memory loads/stores (byte, signed half, word, big-endian)
    failures += compare_run("memory_ops", arena, {
        enc_addis(3, 0, (int16)0xdead),
        enc_ori(3, 3, 0xbeef),
        enc_stw(3, 1, 0),
        enc_lwz(4, 1, 0),
        enc_lbz(5, 1, 1),
        enc_lha(6, 1, 2),
        enc_sth(3, 1, 8),
        enc_stb(3, 1, 12),
        PPC_STOP,
    });

    // 4. Floating-point loads/stores + arithmetic
    failures += compare_run("fp_arith_mem", arena, {
        enc_lfd(1, 1, 0),
        enc_lfd(2, 1, 8),
        enc_fadd(3, 1, 2),
        enc_fmul(4, 1, 2),
        enc_fmadd(5, 1, 2, 3),
        enc_stfd(5, 1, 16),
        enc_stfs(3, 1, 24),
        enc_lfs(6, 1, 24),
        PPC_STOP,
    }, [](test_ppc_cpu &, uint8 *data) {
        double a = 3.25, b = -1.5;
        uint64 ua, ub;
        memcpy(&ua, &a, 8); memcpy(&ub, &b, 8);
        do_put_mem_long(data + 0, (uint32)(ua >> 32));
        do_put_mem_long(data + 4, (uint32)ua);
        do_put_mem_long(data + 8, (uint32)(ub >> 32));
        do_put_mem_long(data + 12, (uint32)ub);
    });

    // 5. AltiVec / NEON vector ops + mfvscr/mtvscr
    failures += compare_run("altivec_neon", arena, {
        enc_vx(3, 1, 2, 0),              // vaddubm v3, v1, v2
        enc_vx(4, 1, 2, 128),            // vadduwm v4, v1, v2
        enc_vx(5, 1, 2, 1152),           // vsubuwm v5, v1, v2
        enc_vx(6, 1, 2, 1156),           // vor v6, v1, v2
        enc_va(7, 1, 2, 3, 42),          // vsel v7, v1, v2, v3
        enc_vx(0, 0, 0, 1540),           // mfvscr v0
        PPC_STOP,
    }, [](test_ppc_cpu &cpu, uint8 *) {
        cpu.set_vr(1, 0x01020304, 0x10203040, 0xaabbccdd, 0x11223344);
        cpu.set_vr(2, 0x05060708, 0x01010101, 0x00ff00ff, 0x01020304);
        cpu.set_vscr(0x00010001);
    });

    munmap(arena, 128 * 1024);
    printf("Done: %d failures\n", failures);
    return failures == 0 ? 0 : 1;
}
"""


class Arm64JitTests(unittest.TestCase):
    def test_gen_arm64_ops_zero_stubs_and_up_to_date(self):
        gen = KPX / "src/cpu/jit/arm64/gen-arm64-ops.py"
        with tempfile.TemporaryDirectory(prefix="macemu-arm64-gen-") as tmpdir:
            tmp = Path(tmpdir)
            # Run generator in an isolated copy of the directory layout so we
            # don't mutate the working tree while verifying reproducibility.
            dyngen_copy = tmp / "Unix/dyngen_precompiled"
            arm64_copy = tmp / "kpx_cpu/src/cpu/jit/arm64"
            dyngen_copy.mkdir(parents=True)
            arm64_copy.mkdir(parents=True)
            for name in ("basic-dyngen-ops-x86_64_macos.hpp", "ppc-dyngen-ops-x86_64_macos.hpp"):
                shutil.copy2(DYNGEN_DIR / name, dyngen_copy / name)
            gen_copy = arm64_copy / "gen-arm64-ops.py"
            shutil.copy2(gen, gen_copy)

            res = subprocess.run([sys.executable, str(gen_copy)], capture_output=True, text=True, check=True)
            lines = [ln for ln in res.stdout.splitlines() if ln.strip()]
            self.assertEqual(len(lines), 2, res.stdout)
            for ln in lines:
                self.assertIn("0 stub", ln)
            for out_name in ("basic-dyngen-ops-arm64.hpp", "ppc-dyngen-ops-arm64.hpp"):
                self.assertEqual(
                    (DYNGEN_DIR / out_name).read_text(),
                    (dyngen_copy / out_name).read_text(),
                    f"{out_name} is out of sync with gen-arm64-ops.py",
                )

    @unittest.skipUnless(platform.machine().lower() in ("arm64", "aarch64"), "ARM64 host required")
    def test_arm64_jit_lockstep_execution(self):
        cxx = os.environ.get("CXX", "c++")
        with tempfile.TemporaryDirectory(prefix="macemu-arm64-jit-") as tmpdir:
            work = Path(tmpdir)
            (work / "config.h").write_text(SHIM_CONFIG_H)
            (work / "sysdeps.h").write_text(SHIM_SYSDEPS_H)
            harness = work / "harness.cpp"
            harness.write_text(HARNESS_CPP)

            # Generate ppc-execute-impl.cpp
            genexec = KPX / "src/cpu/ppc/genexec.pl"
            ppc_decode = KPX / "src/cpu/ppc/ppc-decode.cpp"
            inc_flags = [
                "-I" + str(work),
                "-I" + str(DYNGEN_DIR),
                "-I" + str(KPX / "include"),
                "-I" + str(KPX / "src"),
                "-I" + str(ROOT / "SheepShaver/src/include"),
                "-I" + str(ROOT / "BasiliskII/src/CrossPlatform"),
            ]
            pre = subprocess.run(
                [cxx, "-E", "-DGENEXEC", *inc_flags, str(ppc_decode)],
                capture_output=True, text=True,
            )
            self.assertEqual(pre.returncode, 0, pre.stderr)
            gen = subprocess.run(
                ["perl", str(genexec)],
                input=pre.stdout, capture_output=True, text=True,
            )
            self.assertEqual(gen.returncode, 0, gen.stderr)
            (work / "ppc-execute-impl.cpp").write_text(gen.stdout)

            sources = [
                harness,
                KPX / "src/mathlib/ieeefp.cpp",
                KPX / "src/mathlib/mathlib.cpp",
                KPX / "src/cpu/ppc/ppc-cpu.cpp",
                KPX / "src/cpu/ppc/ppc-decode.cpp",
                KPX / "src/cpu/ppc/ppc-execute.cpp",
                KPX / "src/cpu/ppc/ppc-translate.cpp",
                KPX / "src/cpu/ppc/ppc-dyngen.cpp",
                KPX / "src/cpu/ppc/ppc-jit.cpp",
                KPX / "src/cpu/jit/jit-cache.cpp",
                KPX / "src/cpu/jit/basic-dyngen.cpp",
                KPX / "src/cpu/jit/arm64/arm64-helpers.cpp",
                KPX / "src/utils/utils-cpuinfo.cpp",
            ]
            binary = work / "arm64_jit_test"
            comp = subprocess.run(
                [cxx, "-O2", "-std=c++17", "-DSHEEPSHAVER", "-DUSE_JIT", *inc_flags, *[str(s) for s in sources], "-o", str(binary)],
                capture_output=True, text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stderr)
            res = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            self.assertEqual(res.returncode, 0, res.stderr + "\n" + res.stdout)
            self.assertIn("Done: 0 failures\n", res.stdout)


if __name__ == "__main__":
    unittest.main(verbosity=2)
