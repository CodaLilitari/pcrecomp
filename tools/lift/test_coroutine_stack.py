"""General coroutine stack save/restore lifting: resumable inner call stacks.

Verifies `stack_loop_kind`, `coroutine_cluster_plan`, `lift_function_linear`,
`disasm32._TABLE_JMP` (including `cs:[reg*4 + table]`), and the
`RECOMP_CORO_EH_FRAME` / `RECOMP_CALL_CORO` runtime contract on synthetic
x86-32 machine code:

  - A coroutine dispatcher pushes callee-saved registers, saves its frame
    `esp` into a state struct, and dispatches on `state` through a `cs:`
    jump table.
  - State 0 enters nested helper calls (`state0 -> outer -> inner`) that
    compute values, save the inner guest stack via a `pop`-loop helper
    (`save_stack`), and yield through a separate shared epilogue.
  - Subsequent calls enter State 1, which restores the saved guest stack via
    a `push`-loop helper (`restore_stack`) and resumes mid-way inside `inner`.
  - When `inner` executes `ret`, the restored caller (`outer`) is on the guest
    stack only (not the host C stack); `ret` must dispatch to the real
    restored return VA with CPU flags (`CF`) intact, continue `outer` (which
    makes another normal call and yields a second time), then return to
    `state0` and finish cleanly through the shared epilogue.

Run: python3 tools/lift/test_coroutine_stack.py
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "disasm"))

from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from disasm32 import _TABLE_JMP, table_entries, table_va
from generate import (alias_stub, coroutine_cluster_plan,
                      linear_disassemble_function, lift_function_linear,
                      shared_epilogue_plan, stack_loop_kind, stack_profile)
from lift32 import Lifter


def rel32(at, size, target):
    return struct.pack("<i", target - (at + size))


def build_synthetic_image():
    base = 0x00401000
    buf = bytearray(b"\x90" * 0x300)

    def put(va, data):
        buf[va - base:va - base + len(data)] = data

    # State struct at [esi] (esi = 0x2000):
    #   +0x00: state (0 = start, 1 = resume)
    #   +0x04: saved_esp_base (dispatcher's esp after pushing callee-saved regs)
    #   +0x08: saved_stack_count (dwords)
    #   +0x0C: saved_stack_end (last dword ptr in save area)
    #   +0x10: scratch return addr for restore_stack
    #   +0x14: saved eax, +0x18: ebx, +0x1C: ecx, +0x20: edx, +0x24: ebp, +0x28: edi
    #   +0x30: output count, +0x34..: output log dwords
    #   +0x80..+0xFC: saved coroutine stack buffer
    # Jump table at 0x2100: [0]=0x401040 (state0), [1]=0x401070 (state1)

    # 0x401000 (dispatcher):
    #   push ebp; mov ebp, esp; push ebx; push esi; push edi
    #   mov esi, [ebp+8]
    #   mov [esi+4], esp
    #   mov ebx, [esi]
    #   jmp dword ptr cs:[ebx*4 + 0x2100]
    p = bytearray()
    p += b"\x55\x89\xe5\x53\x56\x57"                   # push ebp; mov ebp,esp; push ebx; push esi; push edi
    p += b"\x8b\x75\x08"                               # mov esi, [ebp+8]
    p += b"\x89\x66\x04"                               # mov [esi+4], esp
    p += b"\x8b\x1e"                                   # mov ebx, [esi]
    p += b"\x2e\xff\x24\x9d" + struct.pack("<I", 0x2100)  # jmp dword ptr cs:[ebx*4 + 0x2100]
    put(0x401000, p)

    # 0x401040 (state0):
    #   mov eax, 0x10; call 0x401090 (outer)
    #   jc 0x401053 (check CF returned from outer!)
    #   mov eax, 0xBAD00001; jmp 0x4011A0
    # 0x401053:
    #   add eax, 0x1000; jmp 0x4011A0
    p = bytearray()
    p += b"\xb8" + struct.pack("<I", 0x10)             # mov eax, 0x10
    p += b"\xe8" + rel32(0x401040 + len(p), 5, 0x401090)  # call outer
    # at 0x40104A: jc +7 -> 0x401053 (7 bytes: mov eax, imm32 (5) + jmp rel8 (2))
    p += b"\x72\x07"                                   # jc +7
    p += b"\xb8" + struct.pack("<I", 0xBAD00001)       # mov eax, 0xBAD00001
    p += b"\xeb\x05"                                   # jmp +5 (to jmp 0x4011A0)
    p += b"\x05" + struct.pack("<I", 0x1000)           # add eax, 0x1000
    p += b"\xe9" + rel32(0x401040 + len(p), 5, 0x4011A0)  # jmp shared_epilogue
    put(0x401040, p)

    # 0x401070 (state1 - resume):
    #   call 0x401160 (restore_stack)
    #   jmp 0x4010F0 (inner_resume)
    p = bytearray()
    p += b"\xe8" + rel32(0x401070, 5, 0x401160)        # call restore_stack
    p += b"\xe9" + rel32(0x401075, 5, 0x4010F0)        # jmp inner_resume
    put(0x401070, p)

    # 0x401090 (outer):
    #   push ebx
    #   mov ebx, eax           (ebx = 0x10)
    #   add eax, 1             (0x11)
    #   call 0x4010D0          (inner -> yields once, returns with eax=0x111)
    #   add ebx, eax           (ebx = 0x10 + 0x111 = 0x121)
    #   mov eax, 0x20
    #   call 0x4010D0          (inner -> yields a 2nd time, returns with eax=0x120)
    #   add eax, ebx           (eax = 0x241)
    #   pop ebx
    #   stc                    (set CF=1 to verify flags survive resumed ret!)
    #   ret
    p = bytearray()
    p += b"\x53"                                       # push ebx
    p += b"\x89\xc3"                                   # mov ebx, eax
    p += b"\x83\xc0\x01"                               # add eax, 1
    p += b"\xe8" + rel32(0x401090 + len(p), 5, 0x4010D0)  # call inner
    p += b"\x01\xc3"                                   # add ebx, eax
    p += b"\xb8" + struct.pack("<I", 0x20)             # mov eax, 0x20
    p += b"\xe8" + rel32(0x401090 + len(p), 5, 0x4010D0)  # call inner
    p += b"\x01\xd8"                                   # add eax, ebx
    p += b"\x5b"                                       # pop ebx
    p += b"\xf9"                                       # stc
    p += b"\xc3"                                       # ret
    put(0x401090, p)

    # 0x4010D0 (inner):
    #   push eax               (save input across yield)
    #   mov dword [esi], 1     (state = 1)
    #   call 0x401120          (save_stack)
    #   mov eax, 0x7777        (yield return code)
    #   jmp 0x401180           (shared_epilogue)
    # 0x4010F0 (inner_resume):
    #   pop eax
    #   add eax, 0x100
    #   ret
    p = bytearray()
    p += b"\x50"                                       # push eax
    p += b"\xc7\x06" + struct.pack("<I", 1)            # mov dword [esi], 1
    p += b"\xe8" + rel32(0x4010D0 + len(p), 5, 0x401120)  # call save_stack
    p += b"\xb8" + struct.pack("<I", 0x7777)           # mov eax, 0x7777
    p += b"\xe9" + rel32(0x4010D0 + len(p), 5, 0x4011A0)  # jmp shared_epilogue
    put(0x4010D0, p)

    p2 = bytearray()
    p2 += b"\x58"                                      # pop eax
    p2 += b"\x05" + struct.pack("<I", 0x100)           # add eax, 0x100
    p2 += b"\xc3"                                      # ret
    put(0x4010F0, p2)

    # 0x401120 (save_stack - pop_loop + jmp ebx):
    #   mov [esi+0x14], eax; mov [esi+0x18], ebx; mov [esi+0x1C], ecx;
    #   mov [esi+0x24], ebp; mov [esi+0x28], edi;
    #   pop ebx
    #   mov ecx, [esi+4]; sub ecx, esp; shr ecx, 2; mov [esi+8], ecx
    #   lea edi, [esi+0x80]
    # loop: pop eax; mov [edi], eax; add edi, 4; dec ecx; jne loop
    #   sub edi, 4; mov [esi+0xC], edi
    #   jmp ebx
    p = bytearray()
    p += b"\x89\x46\x14\x89\x5e\x18\x89\x4e\x1c\x89\x6e\x24\x89\x7e\x28"
    p += b"\x5b"                                       # pop ebx
    p += b"\x8b\x4e\x04\x29\xe1\xc1\xe9\x02\x89\x4e\x08"
    p += b"\x8d\xbe" + struct.pack("<I", 0x80)         # lea edi, [esi+0x80]
    loop_off = len(p)
    p += b"\x58\x89\x07\x83\xc7\x04\x49"               # pop eax; mov [edi],eax; add edi,4; dec ecx
    p += b"\x75" + struct.pack("<b", loop_off - (len(p) + 2))  # jne loop
    p += b"\x83\xef\x04\x89\x7e\x0c"                   # sub edi, 4; mov [esi+0xC], edi
    p += b"\xff\xe3"                                   # jmp ebx
    put(0x401120, p)

    # 0x401160 (restore_stack - push_loop + jmp [esi+0x10]):
    #   pop dword [esi+0x10]
    #   mov ebx, [esi+0xC]; mov ecx, [esi+8]
    # loop: push dword [ebx]; sub ebx, 4; dec ecx; jne loop
    #   mov eax, [esi+0x14]; mov ebx, [esi+0x18]; mov ecx, [esi+0x1C];
    #   mov ebp, [esi+0x24]; mov edi, [esi+0x28]
    #   jmp dword [esi+0x10]
    p = bytearray()
    p += b"\x8f\x46\x10"                               # pop dword [esi+0x10]
    p += b"\x8b\x5e\x0c\x8b\x4e\x08"                   # mov ebx, [esi+0xC]; mov ecx, [esi+8]
    loop_off = len(p)
    p += b"\xff\x33\x83\xeb\x04\x49"                   # push dword [ebx]; sub ebx,4; dec ecx
    p += b"\x75" + struct.pack("<b", loop_off - (len(p) + 2))  # jne loop
    p += b"\x8b\x46\x14\x8b\x5e\x18\x8b\x4e\x1c\x8b\x6e\x24\x8b\x7e\x28"
    p += b"\xff\x66\x10"                               # jmp dword [esi+0x10]
    put(0x401160, p)

    # 0x4011A0 (shared_epilogue): pop edi; pop esi; pop ebx; pop ebp; ret
    put(0x4011A0, b"\x5f\x5e\x5b\x5d\xc3")

    bounds = [
        (0x401000, 0x401016),
        (0x401040, 0x40105D),
        (0x401070, 0x40107A),
        (0x401090, 0x4010AC),
        (0x4010D0, 0x4010F7),
        (0x401120, 0x401152),
        (0x401160, 0x401183),
        (0x4011A0, 0x4011A5),
    ]
    return base, bytes(buf), bounds


def lift_all():
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    base, code, bounds = build_synthetic_image()

    # Check cs:[ebx*4 + 0x2100] matches _TABLE_JMP
    disp_insns = list(md.disasm(code[:0x16], 0x401000))
    jmp_ins = disp_insns[-1]
    m = _TABLE_JMP.search(jmp_ins.op_str)
    assert m is not None and table_va(m) == 0x2100, (jmp_ins.op_str, m)

    entries = {s for s, _ in bounds} | {0x4010F0}
    lifter = Lifter(iat_map={}, lifted=entries, precise_carry=True, precise_sbb=True)

    dis, prepared_insns, profiles, owner, ind_targets = {}, {}, {}, {}, {}
    for s, e in bounds:
        insns, leaders = linear_disassemble_function(md, code, base, s, e)
        dis[s] = (insns, leaders)
        prepared_insns[s] = insns
        profiles[s] = stack_profile(insns, s)
        for i in insns:
            owner[i.address] = s
    ind_targets[0x401000] = {0x401040, 0x401070}

    assert stack_loop_kind(prepared_insns[0x401120], 0x401120) == {"pop_loop"}
    assert stack_loop_kind(prepared_insns[0x401160], 0x401160) == {"push_loop"}

    epilogues, eh_owners = shared_epilogue_plan(profiles, owner)
    coro_bodies, coro_dispatchers, stack_switchers, coro_ret_aliases = coroutine_cluster_plan(
        prepared_insns, profiles, eh_owners, ind_targets, owner
    )
    assert 0x401000 in coro_dispatchers, coro_dispatchers
    assert stack_switchers == {0x401120, 0x401160}, stack_switchers
    assert {0x401000, 0x401040, 0x401070, 0x401090, 0x4010D0, 0x401120, 0x401160, 0x4011A0} <= coro_bodies
    eh_owners -= stack_switchers

    bodies = {}
    alias_map = {0x4010F0: 0x4010D0}
    for b, raddrs in coro_ret_aliases.items():
        for ra in raddrs:
            if ra not in dis:
                alias_map[ra] = b

    for s, (insns, leaders) in dis.items():
        aliases = sorted({a for a, h in alias_map.items() if h == s})
        bodies[s] = lift_function_linear(
            lifter, f"sub_{s:08X}", insns, leaders, s,
            indirect_targets=ind_targets.get(s),
            alias_entries=aliases,
            eh_ret=(s in eh_owners),
            unwind_ret=(s in epilogues),
            coro=(s in coro_bodies),
            coro_dispatcher=(s in coro_dispatchers),
            stack_switcher=(s in stack_switchers),
        )
    for a, h in sorted(alias_map.items()):
        bodies[a] = alias_stub(f"sub_{a:08X}", a, f"sub_{h:08X}")

    assert "RECOMP_CORO_EH_FRAME();" in bodies[0x401000], bodies[0x401000]
    assert "RECOMP_CALL_CORO(" in bodies[0x401090], bodies[0x401090]
    return sorted(bodies), bodies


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

static void call1(recomp_func_t fn, uint32_t arg0) {{
    g_esp -= 4; MEM32(g_esp) = arg0;
    g_esp -= 4; MEM32(g_esp) = RECOMP_RETADDR;
    fn();
    g_esp += 4;
}}

int main(void) {{
    memset(guest_mem, 0, sizeof guest_mem);
    g_mem_base = (ptrdiff_t)(uintptr_t)guest_mem - 0x2000;
    MEM32(0x2100) = 0x00401040u;
    MEM32(0x2104) = 0x00401070u;

    g_esp = 0x5000u;
    g_ebp = 0x11110001u; g_ebx = 0x22220002u; g_esi = 0x33330003u; g_edi = 0x44440004u;
    g_coro_ret_esp = 0xCAFEBABEu;

    /* Call 1: enters state0 -> outer -> inner -> yields (0x7777) */
    call1(sub_00401000, 0x2000u);
    if (g_eax != 0x7777u || g_esp != 0x5000u || t_frames != NULL || g_coro_ret_esp != 0xCAFEBABEu) {{
        fprintf(stderr, "call1 fail eax=%X esp=%X coro=%X\\n", g_eax, g_esp, g_coro_ret_esp);
        return 1;
    }}
    if (g_ebp != 0x11110001u || g_ebx != 0x22220002u || g_esi != 0x33330003u || g_edi != 0x44440004u) {{
        fprintf(stderr, "call1 regs clobbered\\n");
        return 2;
    }}

    /* Call 2: resumes state1 -> restores stack -> inner returns to outer -> outer calls inner again -> yields 2nd time */
    call1(sub_00401000, 0x2000u);
    if (g_eax != 0x7777u || g_esp != 0x5000u || t_frames != NULL || g_coro_ret_esp != 0xCAFEBABEu) {{
        fprintf(stderr, "call2 fail eax=%X esp=%X coro=%X\\n", g_eax, g_esp, g_coro_ret_esp);
        return 3;
    }}
    if (g_ebp != 0x11110001u || g_ebx != 0x22220002u || g_esi != 0x33330003u || g_edi != 0x44440004u) {{
        fprintf(stderr, "call2 regs clobbered\\n");
        return 4;
    }}

    /* Call 3: resumes state1 -> inner returns to outer -> outer returns (with CF=1!) to state0 -> adds 0x1000 -> 0x1241 */
    call1(sub_00401000, 0x2000u);
    if (g_eax != 0x1241u || g_esp != 0x5000u || t_frames != NULL || g_coro_ret_esp != 0xCAFEBABEu) {{
        fprintf(stderr, "call3 fail eax=%X esp=%X coro=%X\\n", g_eax, g_esp, g_coro_ret_esp);
        return 5;
    }}
    if (g_ebp != 0x11110001u || g_ebx != 0x22220002u || g_esi != 0x33330003u || g_edi != 0x44440004u) {{
        fprintf(stderr, "call3 regs clobbered\\n");
        return 6;
    }}
    return 0;
}}
"""
    with tempfile.TemporaryDirectory() as td:
        src = os.path.join(td, "coro_stack_test.c")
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
    print("coroutine_stack: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
