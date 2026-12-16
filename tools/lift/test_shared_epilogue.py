"""General shared-epilogue lifting: non-local return across nested lifted frames.

Verifies `stack_profile`, `shared_epilogue_plan`, `lift_function_linear`, and
the `RECOMP_EH_RET_FRAME` / `RECOMP_EH_RET_CHECK` runtime contract on four
synthetic x86-32 scenarios:

  1. Coroutine/dispatcher with no own `ret` (pushes regs, saves `esp`, exits
     via jump table -> helper restores `esp` and jumps to a separate shared
     epilogue `pop ...; ret`): must unwind straight to the dispatcher's caller
     without resuming the intermediate caller after `call helper`.
  2. Ancestor WITH its own normal `ret` that calls a helper which conditionally
     restores `esp` and jumps to a shared epilogue: normal path executes code
     after `call`, bailout path skips it and unwinds to the ancestor's caller.
  3. Nested / recursive calls: an inner unwind pops only the inner landing pad
     and leaves the outer frame's landing pad and registers intact.
  4. Plain 1-hop sibling tail-jump to a shared epilogue (no landing pad): still
     returns normally.

Run: python3 tools/lift/test_shared_epilogue.py
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from generate import (linear_disassemble_function, lift_function_linear,
                      shared_epilogue_plan, stack_profile)
from lift32 import Lifter


def rel32(at, size, target):
    return struct.pack("<i", target - (at + size))


def build_synthetic_image():
    base = 0x00401000
    buf = bytearray(b"\x90" * 0x400)

    def put(va, data):
        buf[va - base:va - base + len(data)] = data

    # --- Case 1: dispatcher without `ret` -> jump table -> state0 -> helper -> shared_epilogue ---
    # 0x401000: push ebp; mov ebp, esp; push ebx; push esi;
    #           mov [0x2000], esp; mov eax, [ebp+8]; jmp dword ptr [eax*4 + 0x2100]
    p = bytearray()
    p += b"\x55\x89\xe5\x53\x56"                       # push ebp; mov ebp,esp; push ebx; push esi
    p += b"\x89\x25" + struct.pack("<I", 0x2000)       # mov [0x2000], esp
    p += b"\x8b\x45\x08"                               # mov eax, [ebp+8]
    p += b"\xff\x24\x85" + struct.pack("<I", 0x2100)   # jmp [eax*4 + 0x2100]
    put(0x401000, p)

    # 0x401040 (state0): call 0x401060; mov dword [0x2008], 0xDEAD; jmp 0x401080
    p = bytearray()
    p += b"\xe8" + rel32(0x401040, 5, 0x401060)
    p += b"\xc7\x05" + struct.pack("<II", 0x2008, 0xDEAD)
    p += b"\xe9" + rel32(0x401040 + len(p), 5, 0x401080)
    put(0x401040, p)

    # 0x401060 (helper): mov esp, [0x2000]; mov eax, 0x12345678; jmp 0x401080
    p = bytearray()
    p += b"\x8b\x25" + struct.pack("<I", 0x2000)       # mov esp, [0x2000]
    p += b"\xb8" + struct.pack("<I", 0x12345678)       # mov eax, 0x12345678
    p += b"\xe9" + rel32(0x401060 + len(p), 5, 0x401080)
    put(0x401060, p)

    # 0x401070 (state1): mov eax, 0xCAFE; jmp 0x401080
    p = bytearray()
    p += b"\xb8" + struct.pack("<I", 0xCAFE)
    p += b"\xe9" + rel32(0x401070 + len(p), 5, 0x401080)
    put(0x401070, p)

    # 0x401080 (shared_epilogue): pop esi; pop ebx; pop ebp; ret
    put(0x401080, b"\x5e\x5b\x5d\xc3")

    # --- Case 2 & 3: ancestor WITH own `ret` -> calls helper2 (conditional bailout) ---
    # 0x401100 (ancestor2):
    #   push ebx; push esi;
    #   mov ebx, [0x2010]; push ebx;           (save previous slot on stack for recursion!)
    #   mov [0x2010], esp;
    #   call 0x401140;
    #   mov dword [0x2014], 0xBEEF;
    #   pop ebx; mov [0x2010], ebx;
    #   pop esi; pop ebx; ret
    p = bytearray()
    p += b"\x53\x56"                                   # push ebx; push esi
    p += b"\x8b\x1d" + struct.pack("<I", 0x2010)       # mov ebx, [0x2010]
    p += b"\x53"                                       # push ebx
    p += b"\x89\x25" + struct.pack("<I", 0x2010)       # mov [0x2010], esp
    p += b"\xe8" + rel32(0x401100 + len(p), 5, 0x401140)
    p += b"\xc7\x05" + struct.pack("<II", 0x2014, 0xBEEF)
    p += b"\x5b"                                       # pop ebx
    p += b"\x89\x1d" + struct.pack("<I", 0x2010)       # mov [0x2010], ebx
    p += b"\x5e\x5b\xc3"                               # pop esi; pop ebx; ret
    put(0x401100, p)

    # 0x401140 (helper2):
    #   test eax, eax; jne bail; mov eax, 7; ret
    #   bail: mov esp, [0x2010]; pop ebx; mov [0x2010], ebx; mov eax, 99; jmp 0x401180
    p = bytearray()
    p += b"\x85\xc0"                                   # test eax, eax
    p += b"\x75\x06"                                   # jne +6 (over mov eax,7; ret)
    p += b"\xb8" + struct.pack("<I", 7)                # mov eax, 7
    p += b"\xc3"                                       # ret
    p += b"\x8b\x25" + struct.pack("<I", 0x2010)       # mov esp, [0x2010]
    p += b"\x5b"                                       # pop ebx
    p += b"\x89\x1d" + struct.pack("<I", 0x2010)       # mov [0x2010], ebx
    p += b"\xb8" + struct.pack("<I", 99)               # mov eax, 99
    p += b"\xe9" + rel32(0x401140 + len(p), 5, 0x401180)
    put(0x401140, p)

    # 0x401180 (shared_epi2): pop esi; pop ebx; ret
    put(0x401180, b"\x5e\x5b\xc3")

    # --- Case 4: plain 1-hop sibling tail-jump (no own ret, pushes 2 regs -> shared_epi2) ---
    # 0x401200: push ebx; push esi; mov eax, 42; jmp 0x401180
    p = bytearray()
    p += b"\x53\x56"
    p += b"\xb8" + struct.pack("<I", 42)
    p += b"\xe9" + rel32(0x401200 + len(p), 5, 0x401180)
    put(0x401200, p)

    # --- Case 3 helper: outer calls ancestor2(eax=1) recursively, then returns normally ---
    # 0x401240 (outer_rec):
    #   push ebx; push esi;
    #   mov ebx, 0x11223344; mov esi, 0x55667788;
    #   mov eax, 1; call 0x401100;
    #   add eax, ebx;  (must observe eax=99 and preserved ebx=0x11223344 -> 0x112233A7)
    #   pop esi; pop ebx; ret
    p = bytearray()
    p += b"\x53\x56"
    p += b"\xbb" + struct.pack("<I", 0x11223344)
    p += b"\xbe" + struct.pack("<I", 0x55667788)
    p += b"\xb8" + struct.pack("<I", 1)
    p += b"\xe8" + rel32(0x401240 + len(p), 5, 0x401100)
    p += b"\x01\xd8"                                   # add eax, ebx
    p += b"\x5e\x5b\xc3"
    put(0x401240, p)

    bounds = [
        (0x401000, 0x401020),
        (0x401040, 0x401058),
        (0x401060, 0x401070),
        (0x401070, 0x401080),
        (0x401080, 0x401084),
        (0x401100, 0x40112A),
        (0x401140, 0x401165),
        (0x401180, 0x401183),
        (0x401200, 0x401210),
        (0x401240, 0x40125C),
    ]
    return base, bytes(buf), bounds


def lift_all():
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    base, code, bounds = build_synthetic_image()
    entries = {s for s, _ in bounds}
    lifter = Lifter(iat_map={}, lifted=entries, precise_carry=True, precise_sbb=True)

    dis = {}
    profiles = {}
    owner = {}
    for s, e in bounds:
        insns, leaders = linear_disassemble_function(md, code, base, s, e)
        dis[s] = (insns, leaders)
        profiles[s] = stack_profile(insns, s)
        for i in insns:
            owner[i.address] = s

    epilogues, eh_owners = shared_epilogue_plan(profiles, owner)
    assert 0x401080 in epilogues, epilogues
    assert 0x401180 in epilogues, epilogues
    assert 0x401000 in eh_owners, eh_owners
    assert 0x401100 in eh_owners, eh_owners

    bodies = {}
    for s, (insns, leaders) in dis.items():
        bodies[s] = lift_function_linear(
            lifter, f"sub_{s:08X}", insns, leaders, s,
            eh_ret=(s in eh_owners), unwind_ret=(s in epilogues),
        )

    assert "RECOMP_EH_RET_FRAME();" in bodies[0x401000], bodies[0x401000]
    assert "RECOMP_ITAIL_CALL(" in bodies[0x401000], bodies[0x401000]
    assert "RECOMP_EH_RET_FRAME();" in bodies[0x401100], bodies[0x401100]
    assert "RECOMP_EH_RET_CHECK(_re);" in bodies[0x401080], bodies[0x401080]
    assert "RECOMP_EH_RET_CHECK(_re);" in bodies[0x401180], bodies[0x401180]
    return sorted(entries), bodies


def check_runtime(entries, bodies):
    compilers = [c for c in ("gcc", "clang") if shutil.which(c)]
    if not compilers:
        print("note: no C compiler found; codegen checked only")
        return

    root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    inc = os.path.join(root, "runtime", "recomp32")

    decls = "\n".join(f"void sub_{a:08X}(void);" for a in entries)
    table = "\n".join(f"    {{ 0x{a:08X}u, sub_{a:08X} }}," for a in entries)
    code = "\n\n".join(bodies[a] for a in entries)

    src_text = f"""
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

static _Thread_local recomp_ehframe_t *t_frames;
void recomp_eh_push(recomp_ehframe_t *f) {{ f->prev = t_frames; t_frames = f; }}
void recomp_eh_pop(recomp_ehframe_t *f) {{
    for (recomp_ehframe_t *p = t_frames; p; p = p->prev)
        if (p == f) {{ t_frames = f->prev; return; }}
}}
recomp_ehframe_t *recomp_eh_owner(uint32_t sp) {{
    for (recomp_ehframe_t *f = t_frames; f; f = f->prev)
        if (f->entry_esp > sp) return f;
    return NULL;
}}
void recomp_eh_resume(recomp_ehframe_t *f, uint32_t resume) {{
    t_frames = f;
    f->resume = resume;
    g_cur_func = f->func;
    longjmp(f->jb, 1);
}}

{decls}

const recomp_dispatch_entry_t recomp_dispatch_table[] = {{
{table}
}};
const uint32_t recomp_dispatch_count = {len(entries)}u;

recomp_func_t recomp_lookup(uint32_t va) {{
    for (uint32_t i = 0; i < recomp_dispatch_count; i++)
        if (recomp_dispatch_table[i].address == va) return recomp_dispatch_table[i].func;
    return NULL;
}}
recomp_func_t recomp_lookup_manual(uint32_t va) {{ (void)va; return NULL; }}
recomp_func_t recomp_lookup_import(uint32_t va) {{ (void)va; return NULL; }}

{code}

static uint8_t guest_mem[0x4000];

static void call0(recomp_func_t fn) {{
    g_esp -= 4;
    MEM32(g_esp) = RECOMP_RETADDR;
    fn();
}}

int main(void) {{
    memset(guest_mem, 0, sizeof guest_mem);
    g_mem_base = (ptrdiff_t)(uintptr_t)guest_mem - 0x2000;
    /* Jump table at 0x2100 */
    MEM32(0x2100) = 0x00401040u;
    MEM32(0x2104) = 0x00401070u;

    /* Case 1a: dispatcher -> state0 -> helper -> shared_epilogue (non-local unwind) */
    g_esp = 0x5000u;
    g_ebp = 0xAAAA0001u; g_ebx = 0xBBBB0002u; g_esi = 0xCCCC0003u;
    g_esp -= 4; MEM32(g_esp) = 0u; /* arg0 = 0 (state0) */
    call0(sub_00401000);
    if (g_eax != 0x12345678u) {{ fprintf(stderr, "1a eax=%08X\\n", g_eax); return 1; }}
    if (g_ebp != 0xAAAA0001u || g_ebx != 0xBBBB0002u || g_esi != 0xCCCC0003u) {{ fprintf(stderr, "1a regs\\n"); return 2; }}
    if (g_esp != 0x4FFCu) {{ fprintf(stderr, "1a esp=%08X\\n", g_esp); return 3; }}
    if (MEM32(0x2008) != 0u) {{ fprintf(stderr, "1a state0 resumed! %08X\\n", MEM32(0x2008)); return 4; }}
    if (t_frames != NULL) {{ fprintf(stderr, "1a leaked frame\\n"); return 5; }}

    /* Case 1b: dispatcher -> state1 -> shared_epilogue (1-hop tail) */
    g_esp = 0x5000u;
    g_esp -= 4; MEM32(g_esp) = 1u; /* arg0 = 1 (state1) */
    call0(sub_00401000);
    if (g_eax != 0xCAFEu || g_esp != 0x4FFCu || t_frames != NULL) {{ fprintf(stderr, "1b fail\\n"); return 6; }}

    /* Case 2a: ancestor2 with own ret, normal return path */
    g_esp = 0x5000u;
    MEM32(0x2014) = 0u;
    g_eax = 0u; g_ebx = 0x1111u; g_esi = 0x2222u;
    call0(sub_00401100);
    if (g_eax != 7u || MEM32(0x2014) != 0xBEEFu || g_ebx != 0x1111u || g_esi != 0x2222u || g_esp != 0x5000u || t_frames != NULL) {{
        fprintf(stderr, "2a fail eax=%u mem=%X esp=%X\\n", g_eax, MEM32(0x2014), g_esp);
        return 7;
    }}

    /* Case 2b: ancestor2 with own ret, bailout through helper2 -> shared_epi2 */
    g_esp = 0x5000u;
    MEM32(0x2014) = 0u;
    g_eax = 1u; g_ebx = 0x3333u; g_esi = 0x4444u;
    call0(sub_00401100);
    if (g_eax != 99u || MEM32(0x2014) != 0u || g_ebx != 0x3333u || g_esi != 0x4444u || g_esp != 0x5000u || t_frames != NULL) {{
        fprintf(stderr, "2b fail eax=%u mem=%X esp=%X\\n", g_eax, MEM32(0x2014), g_esp);
        return 8;
    }}

    /* Case 3: nested/recursive call where inner unwinds and outer resumes cleanly */
    g_esp = 0x5000u;
    MEM32(0x2014) = 0u;
    g_ebx = 0x7777u; g_esi = 0x8888u;
    call0(sub_00401240);
    if (g_eax != 0x112233A7u || g_ebx != 0x7777u || g_esi != 0x8888u || g_esp != 0x5000u || t_frames != NULL) {{
        fprintf(stderr, "3 fail eax=%08X ebx=%08X esp=%08X\\n", g_eax, g_ebx, g_esp);
        return 9;
    }}

    /* Case 4: plain 1-hop sibling tail-jump */
    g_esp = 0x5000u;
    g_ebx = 0x9999u; g_esi = 0xAAAAu;
    call0(sub_00401200);
    if (g_eax != 42u || g_ebx != 0x9999u || g_esi != 0xAAAAu || g_esp != 0x5000u || t_frames != NULL) {{
        fprintf(stderr, "4 fail\\n");
        return 10;
    }}
    return 0;
}}
"""
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "shared_epi_test.c")
        with open(src, "w", newline="\n") as f:
            f.write(src_text)
        for cc in compilers:
            for extra in ([], ["-DRECOMP_LOCAL_REGS"]):
                exe = os.path.join(td, f"test_{cc}_{len(extra)}")
                cmd = [cc, "-O2", "-Wall", "-Wno-unused-variable", "-Wno-unused-label",
                       f"-I{inc}", *extra, src, "-lm", "-o", exe]
                subprocess.run(cmd, check=True)
                subprocess.run([exe], check=True)


def main():
    entries, bodies = lift_all()
    check_runtime(entries, bodies)
    print("shared_epilogue: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
