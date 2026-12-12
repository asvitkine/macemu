#!/usr/bin/env python3
"""Compile and run BasiliskII's x86/x86-64 JIT assembler verifier.

Compiles BasiliskII/src/uae_cpu/compiler/test_codegen_x86.cpp against cxmon's
bundled i386-dis.c disassembler with -Wall -Wextra -Werror, without requiring
./autogen.sh or an x86 host.

Suites that rely on SSE3/SSSE3 or newer binutils pushq/popq mnemonics are
excluded when running against cxmon's older i386-dis.c, while a full syntax
check verifies the entire file compiles warning-free.
"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

SHIM_SYSDEPS_H = """\
#ifndef TEST_CODEGEN_SYSDEPS_H
#define TEST_CODEGEN_SYSDEPS_H

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef int8_t int8;
typedef uint8_t uint8;
typedef int16_t int16;
typedef uint16_t uint16;
typedef int32_t int32;
typedef uint32_t uint32;
typedef int64_t int64;
typedef uint64_t uint64;
typedef uintptr_t uintptr;

typedef int8 uae_s8;
typedef uint8 uae_u8;
typedef int16 uae_s16;
typedef uint16 uae_u16;
typedef int32 uae_s32;
typedef uint32 uae_u32;
typedef int64 uae_s64;
typedef uint64 uae_u64;

#define UVAL64(a) (a##ULL)
#define VAL64(a) (a##LL)

#endif
"""


class CodegenX86Tests(unittest.TestCase):
    def _setup_work_dir(self, work: Path):
        (work / "sysdeps.h").write_text(SHIM_SYSDEPS_H)
        cc = os.environ.get("CC", "cc")
        dis_obj = work / "i386-dis.o"
        subprocess.run([
            cc, "-O2", "-w",
            "-I" + str(work),
            "-I" + str(ROOT / "cxmon/src/disass"),
            "-c", str(ROOT / "cxmon/src/disass/i386-dis.c"),
            "-o", str(dis_obj),
        ], check=True)
        return dis_obj

    def _compile_and_run(self, work: Path, dis_obj: Path, name: str, defines: list[str]):
        cxx = os.environ.get("CXX", "c++")
        binary = work / name
        subprocess.run([
            cxx, "-O2", "-Wall", "-Wextra", "-Werror",
            *defines,
            "-I" + str(work),
            "-I" + str(ROOT / "BasiliskII/src/uae_cpu"),
            "-I" + str(ROOT / "cxmon/src"),
            str(ROOT / "BasiliskII/src/uae_cpu/compiler/test_codegen_x86.cpp"),
            str(dis_obj),
            "-o", str(binary),
        ], check=True)
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr + "\n" + result.stdout)
        self.assertIn(", 0 failures\n", result.stdout)

    def test_full_file_compiles_warning_free(self):
        cxx = os.environ.get("CXX", "c++")
        with tempfile.TemporaryDirectory(prefix="macemu-codegen-x86-") as directory:
            work = Path(directory)
            (work / "sysdeps.h").write_text(SHIM_SYSDEPS_H)
            for target_64 in (0, 1):
                with self.subTest(target_64=target_64):
                    subprocess.run([
                        cxx, "-fsyntax-only", "-Wall", "-Wextra", "-Werror",
                        f"-DX86_TARGET_64BIT={target_64}",
                        "-I" + str(work),
                        "-I" + str(ROOT / "BasiliskII/src/uae_cpu"),
                        "-I" + str(ROOT / "cxmon/src"),
                        str(ROOT / "BasiliskII/src/uae_cpu/compiler/test_codegen_x86.cpp"),
                    ], check=True)

    def test_codegen_x86_64(self):
        with tempfile.TemporaryDirectory(prefix="macemu-codegen-x86-64-") as directory:
            work = Path(directory)
            dis_obj = self._setup_work_dir(work)
            self._compile_and_run(work, dis_obj, "test_codegen_x86_64", [
                "-DX86_TARGET_64BIT=1",
                "-DTEST_INST_ALU_REG=0",
                "-DTEST_INST_FPU_MEM=0",
                "-DTEST_INST_MMX=0",
                "-DTEST_INST_SSE=0",
            ])

    def test_codegen_x86_32(self):
        with tempfile.TemporaryDirectory(prefix="macemu-codegen-x86-32-") as directory:
            work = Path(directory)
            dis_obj = self._setup_work_dir(work)
            self._compile_and_run(work, dis_obj, "test_codegen_x86_32", [
                "-DX86_TARGET_64BIT=0",
                "-DTEST_INST_FPU_MEM=0",
                "-DTEST_INST_MMX=0",
                "-DTEST_INST_SSE=0",
            ])


if __name__ == "__main__":
    unittest.main(verbosity=2)
