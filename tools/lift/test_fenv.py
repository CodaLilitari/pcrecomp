"""Protected-mode 28-byte x87 environment save/restore (fnstenv/fstenv/fldenv).

Checks both lifters (lift32 and lift32_cpu):
  - fnstenv/fstenv writes the 28-byte 32-bit protected-mode FPU environment
    (FCW, FSW, FTW, FIP, FCS/FOP, FDP, FDS) with the pre-mask control word,
    then masks all six x87 exception bits (FCW |= 0x003F).
  - fldenv restores FCW and the FSW condition-code bits (C3/C2/C1/C0) from the
    28-byte environment, so CRT idioms that modify [esp+4] between fnstenv and
    fldenv observe the updated status word and original control word.

Run: python3 tools/lift/test_fenv.py
"""
import os
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import capstone

from generate import LinearInstruction
from lift32 import Lifter as Lifter32
from lift32_cpu import Lifter as LifterCpu


def lift_global(enc):
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.detail = True
    lifter = Lifter32()
    out = []
    for raw in md.disasm(enc, 0x1000):
        out.extend(lifter.lift_instruction(LinearInstruction(raw)))
    return "\n".join(out)


def lift_cpu(enc):
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.detail = True
    lifter = LifterCpu.__new__(LifterCpu)
    lifter.md = md
    out = []
    for raw in md.disasm(enc, 0x1000):
        if raw.mnemonic == "wait":
            out.append("/* wait */")
        else:
            out.extend(lifter.fpu(raw))
    return "\n".join(out)


def check_codegen():
    # D9 34 24: fnstenv [esp]
    # 9B D9 34 24: fstenv [esp] (wait + fnstenv)
    # D9 24 24: fldenv [esp]
    # D9 30 / D9 20: fnstenv [eax] / fldenv [eax]
    for enc in (b"\xd9\x34\x24", b"\x9b\xd9\x34\x24", b"\xd9\x30"):
        c = lift_global(enc)
        assert "UNIMPLEMENTED" not in c, c
        assert "fp_stenv(" in c and "_fpu_cw |= 0x003Fu" in c, c
        cc = lift_cpu(enc)
        assert "RECOMP_TODO" not in cc and "fstenv_op(c," in cc, cc

    for enc in (b"\xd9\x24\x24", b"\xd9\x20"):
        c = lift_global(enc)
        assert "UNIMPLEMENTED" not in c, c
        assert "fp_ldenv(" in c and "_fpu_cmp = (int)(0x10000u |" in c, c
        cc = lift_cpu(enc)
        assert "RECOMP_TODO" not in cc and "fldenv_op(c," in cc, cc

    # lift32_cpu control-word instructions also track fpu_cw cleanly
    assert "fpu_get_cw(c)" in lift_cpu(b"\xd9\x38")          # fnstcw [eax]
    assert "c->fpu_cw = " in lift_cpu(b"\xd9\x28")           # fldcw [eax]
    assert "c->fpu_cw = 0x037Fu" in lift_cpu(b"\xdb\xe3")    # fninit


def check_runtime():
    cc = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
    if not cc:
        print("note: no C compiler found; codegen checked only")
        return

    # Lift a synthetic CRT-style sequence through lift32:
    #   fnstenv [esp]
    #   and dword ptr [esp + 4], 0xbcff
    #   or  dword ptr [esp + 4], eax
    #   fldenv  [esp]
    #   fnstsw  ax
    seq = (
        b"\xd9\x34\x24"                  # fnstenv [esp]
        b"\x81\x64\x24\x04\xff\xbc\x00\x00"  # and dword ptr [esp+4], 0xbcff
        b"\x09\x44\x24\x04"              # or  dword ptr [esp+4], eax
        b"\xd9\x24\x24"                  # fldenv  [esp]
        b"\xdf\xe0"                      # fnstsw  ax
    )
    body = lift_global(seq)
    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    inc = os.path.join(root, "runtime", "recomp32")

    harness = f"""
#define RECOMP_GENERATED_CODE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "recomp_types.h"

uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp;
double g_st[8];
int g_fp_top;
uint16_t g_fpu_cw = 0x027Fu;
uint16_t g_seg_cs, g_seg_ds, g_seg_es, g_seg_fs, g_seg_gs, g_seg_ss;
uint64_t g_mm[8];
xmm_t g_xmm[8];
uint32_t g_mxcsr;
ptrdiff_t g_mem_base;
uint32_t g_fs_base, g_gs_base, g_cur_func;
uint32_t g_icall_trace[ICALL_TRACE_SIZE], g_icall_from[ICALL_TRACE_SIZE];
uint32_t g_icall_trace_idx, g_icall_count;
const recomp_dispatch_entry_t recomp_dispatch_table[] = {{ {{0, 0}} }};
const uint32_t recomp_dispatch_count = 0;
recomp_func_t recomp_lookup(uint32_t va) {{ (void)va; return 0; }}
recomp_func_t recomp_lookup_manual(uint32_t va) {{ (void)va; return 0; }}
recomp_func_t recomp_lookup_import(uint32_t va) {{ (void)va; return 0; }}

static uint8_t stack_buf[64];

int main(void) {{
    int _fpu_cmp = 0; /* C3=1 -> SW=0x4000 */
    uint32_t _cf = 0;
    int _df = 1;
    uint32_t _flag_k = FK_NONE, _flag_a = 0, _flag_b = 0;
    g_mem_base = (ptrdiff_t)(uintptr_t)stack_buf - 0x1000;
    esp = 0x1000u;

    /* Check fnstenv layout & exception masking in isolation first */
    _fpu_cw = 0x027Au;
    memset(stack_buf, 0xAA, 28);
    fp_stenv((uint8_t*)ADDR(esp), _fpu_cw, 0x4000u);
    _fpu_cw |= 0x003Fu;
    if (MEM32(esp + 0x00) != 0xFFFF027Au) {{ fprintf(stderr, "bad +00: %08X\\n", MEM32(esp)); return 1; }}
    if (MEM32(esp + 0x04) != 0xFFFF4000u) {{ fprintf(stderr, "bad +04: %08X\\n", MEM32(esp + 4)); return 2; }}
    if (MEM32(esp + 0x08) != 0xFFFFFFFFu) {{ fprintf(stderr, "bad +08: %08X\\n", MEM32(esp + 8)); return 3; }}
    if (MEM32(esp + 0x0C) != 0u || MEM32(esp + 0x10) != 0u || MEM32(esp + 0x14) != 0u) return 4;
    if (MEM32(esp + 0x18) != 0xFFFF0000u) {{ fprintf(stderr, "bad +18: %08X\\n", MEM32(esp + 0x18)); return 5; }}
    if (_fpu_cw != 0x027Fu) {{ fprintf(stderr, "fnstenv did not mask exceptions: %04X\\n", _fpu_cw); return 6; }}

    /* Now run the lifted CRT round-trip with C2=1 preserved and C3/C1/C0 replaced */
    _fpu_cw = 0x027Au;
    _fpu_cmp = 0x10400; /* C2=1 */
    eax = 0x4200u;      /* set C3 | C1 */
    memset(stack_buf, 0x55, 28);
{body}
    if (_fpu_cw != 0x027Au) {{ fprintf(stderr, "fldenv did not restore CW: %04X\\n", _fpu_cw); return 7; }}
    if ((eax & 0xFFFFu) != 0x4600u) {{ fprintf(stderr, "expected SW=0x4600, got %04X\\n", eax & 0xFFFFu); return 8; }}
    return 0;
}}
"""
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "fenv_check.c")
        exe = os.path.join(td, "fenv_check")
        with open(src, "w", newline="\n") as f:
            f.write(harness)
        subprocess.run([cc, "-O1", f"-I{inc}", src, "-lm", "-o", exe], check=True)
        subprocess.run([exe], check=True)


def main():
    check_codegen()
    check_runtime()
    print("fenv: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
