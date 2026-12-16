/*
 * seh.c - portable guest SEH dispatch and EH landing-pad stack for win32hle.
 *
 * Implements:
 *   1. The recomp_types.h EH landing-pad stack (recomp_eh_push/pop/owner/resume
 *      and recomp_eh_find) plus recomp_eh_jump_hook and recomp_trap_hook.
 *   2. Guest RaiseException walking the guest's own fs:[0] chain (in the
 *      simulated TIB at g_fs_base), calling each handler as lifted guest code
 *      with portable 32-bit EXCEPTION_RECORD and CONTEXT structures in guest
 *      stack memory (works identically on 32-bit flat and 64-bit HLE_BASED=1).
 *   3. Guest RtlUnwind calling inner handlers with EXCEPTION_UNWINDING (0x2),
 *      unlinking their records from fs:[0], and either returning to the caller
 *      (MSVC _except_handler3 / __global_unwind2 style, which then enters the
 *      __except block via RECOMP_EH_MISS -> recomp_eh_jump_hook) or resuming
 *      directly when TargetIp names a landing pad's resume address.
 *   4. SetUnhandledExceptionFilter / UnhandledExceptionFilter.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include "win32hle.h"

/* Win32 x86-32 SEH constants */
#define SEH_NONCONTINUABLE      0x00000001u
#define SEH_UNWINDING           0x00000002u
#define SEH_EXIT_UNWIND         0x00000004u
#define SEH_STATUS_UNWIND       0xC0000027u

#define SEH_DISP_CONTINUE_EXEC  0u
#define SEH_DISP_CONTINUE_SRCH  1u

#define SEH_FILTER_CONT_EXEC    0xFFFFFFFFu /* EXCEPTION_CONTINUE_EXECUTION (-1) */
#define SEH_FILTER_CONT_SRCH    0u          /* EXCEPTION_CONTINUE_SEARCH */
#define SEH_FILTER_EXEC_HNDLR   1u          /* EXCEPTION_EXECUTE_HANDLER */

/* Portable x86-32 EXCEPTION_RECORD (80 bytes) and CONTEXT (716 bytes) layouts
 * stored directly in guest stack memory so 64-bit HLE_BASED=1 matches Win32. */
#define SEH_ER_SIZE             80u
#define SEH_ER_CODE             0x00u
#define SEH_ER_FLAGS            0x04u
#define SEH_ER_RECORD           0x08u
#define SEH_ER_ADDR             0x0Cu
#define SEH_ER_NPARAMS          0x10u
#define SEH_ER_INFO             0x14u
#define SEH_MAX_PARAMS          15u

#define SEH_CTX_SIZE            0x2CCu      /* 716 bytes */
#define SEH_CTX_FLAGS           0x00u
#define SEH_CTX_SEG_GS          0x8Cu
#define SEH_CTX_SEG_FS          0x90u
#define SEH_CTX_SEG_ES          0x94u
#define SEH_CTX_SEG_DS          0x98u
#define SEH_CTX_EDI             0x9Cu
#define SEH_CTX_ESI             0xA0u
#define SEH_CTX_EBX             0xA4u
#define SEH_CTX_EDX             0xA8u
#define SEH_CTX_ECX             0xACu
#define SEH_CTX_EAX             0xB0u
#define SEH_CTX_EBP             0xB4u
#define SEH_CTX_EIP             0xB8u
#define SEH_CTX_SEG_CS          0xBCu
#define SEH_CTX_EFLAGS          0xC0u
#define SEH_CTX_ESP             0xC4u
#define SEH_CTX_SEG_SS          0xC8u
#define SEH_CTX_I386_FULL       0x00010007u /* CONTEXT_i386 | CONTROL | INTEGER */

static __thread recomp_ehframe_t *t_frames;
static __thread uint32_t t_unwind_target;
static __thread uint32_t t_trap_va;
static uint32_t g_unhandled_filter;
static int g_seh_trace = -1;

static int seh_trace_on(void) {
    if (g_seh_trace < 0)
        g_seh_trace = (getenv("WIN32HLE_TRACE_SEH") != NULL || getenv("NATIVE32_TRACE_EH") != NULL);
    return g_seh_trace;
}

/* ------------------------------------------------- EH landing-pad stack */

void recomp_eh_push(recomp_ehframe_t *f) {
    f->prev = t_frames;
    t_frames = f;
}

void recomp_eh_pop(recomp_ehframe_t *f) {
    for (recomp_ehframe_t *p = t_frames; p; p = p->prev) {
        if (p == f) {
            t_frames = f->prev;
            return;
        }
    }
}

recomp_ehframe_t *recomp_eh_owner(uint32_t esp) {
    for (recomp_ehframe_t *f = t_frames; f; f = f->prev)
        if (f->entry_esp > esp) return f;
    return NULL;
}

void recomp_eh_resume(recomp_ehframe_t *f, uint32_t resume) {
    t_frames = f;
    f->resume = resume;
    g_cur_func = f->func;
    longjmp(f->jb, 1);
}

static int frame_lists_va(const recomp_ehframe_t *f, uint32_t va) {
    if (!f || !f->resume_at) return 0;
    for (const uint32_t *r = f->resume_at; *r; r++)
        if (*r == va) return 1;
    return 0;
}

recomp_ehframe_t *recomp_eh_find(uint32_t va, uint32_t ebp) {
    for (recomp_ehframe_t *f = t_frames; f; f = f->prev) {
        if (f->entry_esp == ebp + f->off && frame_lists_va(f, va))
            return f;
    }
    return NULL;
}

/* Locate a frame matching an RtlUnwind TargetIp (only if TargetIp explicitly
 * names a resume point in a frame's resume_at list, so MSVC __global_unwind2's
 * local return label does not spuriously trigger a longjmp). */
static recomp_ehframe_t *find_unwind_resume(uint32_t target, uint32_t target_ip) {
    if (!target_ip) return NULL;
    if (target) {
        recomp_ehframe_t *owner = recomp_eh_owner(target);
        if (owner && frame_lists_va(owner, target_ip)) return owner;
    }
    for (recomp_ehframe_t *f = t_frames; f; f = f->prev) {
        if (target && f->entry_esp <= target) continue;
        if (frame_lists_va(f, target_ip)) return f;
    }
    return NULL;
}

/* recomp_eh_jump_hook: invoked on ICALL/ITAIL dispatch misses when a guest
 * exception handler (_except_handler3, __CxxFrameHandler/_JumpToContinuation)
 * transfers control to an __except or catch continuation inside an owning
 * lifted function. */
static int hle_eh_jump(uint32_t va) {
    if (seh_trace_on())
        fprintf(stderr, "[win32hle/seh] miss at 0x%08X (ebp=0x%08X, unwind_target=0x%08X)\n",
                va, g_ebp, t_unwind_target);
    recomp_ehframe_t *f = recomp_eh_find(va, g_ebp);
    if (!f && t_unwind_target) {
        recomp_ehframe_t *owner = recomp_eh_owner(t_unwind_target);
        if (owner && frame_lists_va(owner, va)) f = owner;
    }
    if (!f) return 0;
    t_unwind_target = 0;
    if (seh_trace_on())
        fprintf(stderr, "[win32hle/seh] resume 0x%08X in sub_%08X (ebp=0x%08X)\n",
                va, f->func, g_ebp);
    recomp_eh_resume(f, va);
    return 0;
}

/* ------------------------------------------------- guest SEH invocation */

/* Allocate EXCEPTION_RECORD32 + CONTEXT32 below g_esp (16-byte aligned),
 * moving g_esp down past them so guest handlers run beneath. */
static uint32_t seh_build_records(uint32_t code, uint32_t flags, uint32_t n,
                                  uint32_t args, uint32_t ctx_esp, uint32_t *out_ctx) {
    uint32_t total = SEH_ER_SIZE + SEH_CTX_SIZE + 64u;
    g_esp = (g_esp - total) & ~15u;
    uint32_t er = g_esp;
    uint32_t ctx = er + SEH_ER_SIZE;
    memset(hle_ptr(er), 0, SEH_ER_SIZE + SEH_CTX_SIZE);

    if (n > SEH_MAX_PARAMS) n = SEH_MAX_PARAMS;
    MEM32(er + SEH_ER_CODE)    = code;
    MEM32(er + SEH_ER_FLAGS)   = flags;
    MEM32(er + SEH_ER_RECORD)  = 0;
    MEM32(er + SEH_ER_ADDR)    = t_trap_va ? t_trap_va : g_cur_func;
    MEM32(er + SEH_ER_NPARAMS) = args ? n : 0;
    for (uint32_t i = 0; args && i < n; i++)
        MEM32(er + SEH_ER_INFO + 4u * i) = MEM32(args + 4u * i);

    MEM32(ctx + SEH_CTX_FLAGS)  = SEH_CTX_I386_FULL;
    MEM32(ctx + SEH_CTX_SEG_GS) = g_seg_gs;
    MEM32(ctx + SEH_CTX_SEG_FS) = g_seg_fs;
    MEM32(ctx + SEH_CTX_SEG_ES) = g_seg_es;
    MEM32(ctx + SEH_CTX_SEG_DS) = g_seg_ds;
    MEM32(ctx + SEH_CTX_EDI)    = g_edi;
    MEM32(ctx + SEH_CTX_ESI)    = g_esi;
    MEM32(ctx + SEH_CTX_EBX)    = g_ebx;
    MEM32(ctx + SEH_CTX_EDX)    = g_edx;
    MEM32(ctx + SEH_CTX_ECX)    = g_ecx;
    MEM32(ctx + SEH_CTX_EAX)    = g_eax;
    MEM32(ctx + SEH_CTX_EBP)    = g_ebp;
    MEM32(ctx + SEH_CTX_EIP)    = t_trap_va ? t_trap_va : g_cur_func;
    MEM32(ctx + SEH_CTX_SEG_CS) = g_seg_cs;
    MEM32(ctx + SEH_CTX_EFLAGS) = RECOMP_EFLAGS_FIXED;
    MEM32(ctx + SEH_CTX_ESP)    = ctx_esp;
    MEM32(ctx + SEH_CTX_SEG_SS) = g_seg_ss;

    *out_ctx = ctx;
    return er;
}

static void seh_apply_context(uint32_t ctx) {
    g_edi = MEM32(ctx + SEH_CTX_EDI);
    g_esi = MEM32(ctx + SEH_CTX_ESI);
    g_ebx = MEM32(ctx + SEH_CTX_EBX);
    g_edx = MEM32(ctx + SEH_CTX_EDX);
    g_ecx = MEM32(ctx + SEH_CTX_ECX);
    g_eax = MEM32(ctx + SEH_CTX_EAX);
    g_ebp = MEM32(ctx + SEH_CTX_EBP);
    g_esp = MEM32(ctx + SEH_CTX_ESP);
}

/* Call a guest SEH handler: EXCEPTION_DISPOSITION __cdecl h(er, reg, ctx, 0).
 * Builds the two-level ExecuteHandler2 frame so both cdecl [esp+4..16] handlers
 * (MSVC _except_handler3 / __CxxFrameHandler) and [ebp+8..20] handlers work. */
static uint32_t seh_call_handler(uint32_t handler, uint32_t er, uint32_t reg, uint32_t ctx) {
    recomp_func_t fn = recomp_resolve(handler);
    if (!fn) {
        fprintf(stderr, "[win32hle/seh] handler 0x%08X of frame 0x%08X is not lifted\n",
                handler, reg);
        return SEH_DISP_CONTINUE_SRCH;
    }
    uint32_t esp = g_esp, ebp = g_ebp, ebx = g_ebx, esi = g_esi, edi = g_edi, cur = g_cur_func;
    for (int pass = 0; pass < 2; pass++) {
        PUSH32(g_esp, 0u);
        PUSH32(g_esp, ctx);
        PUSH32(g_esp, reg);
        PUSH32(g_esp, er);
        if (pass == 0) {
            PUSH32(g_esp, 0u);          /* ExecuteHandler2 return address */
            PUSH32(g_esp, g_ebp);
            g_ebp = g_esp;
        }
    }
    PUSH32(g_esp, RECOMP_RETADDR);
    fn();
    uint32_t disp = g_eax;
    if (seh_trace_on())
        fprintf(stderr, "[win32hle/seh]   handler 0x%08X (frame 0x%08X%s) -> %u\n",
                handler, reg, (MEM32(er + SEH_ER_FLAGS) & SEH_UNWINDING) ? ", unwind" : "", disp);
    g_esp = esp; g_ebp = ebp; g_ebx = ebx; g_esi = esi; g_edi = edi; g_cur_func = cur;
    return disp;
}

/* Walk guest fs:[0] to dispatch an exception. Returns 1 if a handler took it
 * and asked to continue execution (with CONTEXT applied to guest registers),
 * or 0 if no frame handled it. Unwinding handlers longjmp out and do not return. */
static int seh_dispatch(uint32_t code, uint32_t flags, uint32_t n, uint32_t args, uint32_t resume_esp) {
    uint32_t reg = g_fs_base ? MEM32(g_fs_base) : 0xFFFFFFFFu;
    uint32_t saved_esp = g_esp;
    uint32_t ctx = 0;
    uint32_t er = seh_build_records(code, flags, n, args, resume_esp, &ctx);

    if (seh_trace_on())
        fprintf(stderr, "[win32hle/seh] raise 0x%08X (flags=0x%X, n=%u) from sub_%08X, head=0x%08X\n",
                code, flags, n, g_cur_func, reg);

    for (int guard = 0; reg && reg != 0xFFFFFFFFu && guard < 1024; guard++) {
        uint32_t next = MEM32(reg);
        uint32_t handler = MEM32(reg + 4u);
        uint32_t disp = seh_call_handler(handler, er, reg, ctx);
        if (disp == SEH_DISP_CONTINUE_EXEC && !(flags & SEH_NONCONTINUABLE)) {
            seh_apply_context(ctx);
            return 1;
        }
        if (next == reg) break;         /* cycle guard */
        reg = next;
    }

    /* No frame in fs:[0] handled it: consult SetUnhandledExceptionFilter. */
    if (g_unhandled_filter) {
        uint32_t ep = (g_esp - 16u) & ~15u;
        g_esp = ep;
        MEM32(ep + 0u) = er;
        MEM32(ep + 4u) = ctx;
        uint32_t farg[1] = { ep };
        uint32_t fres = hle_call_guest(g_unhandled_filter, 1, farg);
        if (fres == SEH_FILTER_CONT_EXEC && !(flags & SEH_NONCONTINUABLE)) {
            seh_apply_context(ctx);
            return 1;
        }
        if (fres == SEH_FILTER_EXEC_HNDLR)
            hle_exit(code);
    }

    g_esp = saved_esp;
    return 0;
}

static void hle_seh_trap(uint32_t code, uint32_t va) {
    t_trap_va = va;
    int handled = seh_dispatch(code, 0u, 0u, 0u, g_esp);
    t_trap_va = 0;
    if (!handled && seh_trace_on())
        fprintf(stderr, "[win32hle/seh] unhandled trap 0x%08X at 0x%08X\n", code, va);
}

/* ------------------------------------------------- Win32 API shims */

void hle_seh_SetUnhandledExceptionFilter(void) {
    uint32_t prev = g_unhandled_filter;
    g_unhandled_filter = A32(0);
    RET(prev, 1);
}

void hle_seh_UnhandledExceptionFilter(void) {
    uint32_t ep = A32(0);
    if (g_unhandled_filter && ep) {
        uint32_t farg[1] = { ep };
        uint32_t r = hle_call_guest(g_unhandled_filter, 1, farg);
        RET(r, 1);
    }
    RET(SEH_FILTER_CONT_SRCH, 1);
}

/* RtlUnwind(TargetFrame, TargetIp, ExceptionRecord, ReturnValue), stdcall. */
void hle_seh_RtlUnwind(void) {
    uint32_t target    = A32(0);
    uint32_t target_ip = A32(1);
    uint32_t er        = A32(2);
    uint32_t ret_val   = A32(3);
    uint32_t esp_after = g_esp + 4u + 4u * 4u;

    uint32_t ctx = 0;
    uint32_t synth_er = seh_build_records(SEH_STATUS_UNWIND, 0u, 0u, 0u, esp_after, &ctx);
    if (!er) er = synth_er;
    MEM32(er + SEH_ER_FLAGS) |= SEH_UNWINDING | (target ? 0u : SEH_EXIT_UNWIND);

    if (seh_trace_on())
        fprintf(stderr, "[win32hle/seh] RtlUnwind(target=0x%08X, ip=0x%08X, er=0x%08X, ret=0x%08X)\n",
                target, target_ip, er, ret_val);

    uint32_t reg = g_fs_base ? MEM32(g_fs_base) : 0xFFFFFFFFu;
    for (int guard = 0; reg && reg != 0xFFFFFFFFu && reg != target && guard < 1024; guard++) {
        uint32_t next = MEM32(reg);
        uint32_t handler = MEM32(reg + 4u);
        seh_call_handler(handler, er, reg, ctx);
        if (g_fs_base) MEM32(g_fs_base) = next;
        if (next == reg) break;
        reg = next;
    }

    t_unwind_target = target;
    g_esp = esp_after;
    g_eax = ret_val;

    /* If TargetIp explicitly names a resume address in an active ancestor
     * landing pad, jump straight there (direct RtlUnwind unwind). Otherwise
     * return to the caller (MSVC __global_unwind2 passes its own next-insn
     * label and then lets _except_handler3 run _local_unwind2 and jump). */
    recomp_ehframe_t *f = find_unwind_resume(target, target_ip);
    if (f) {
        t_unwind_target = 0;
        if (seh_trace_on())
            fprintf(stderr, "[win32hle/seh] RtlUnwind resuming 0x%08X in sub_%08X\n",
                    target_ip, f->func);
        recomp_eh_resume(f, target_ip);
    }
}

/* RaiseException(dwExceptionCode, dwExceptionFlags, nNumberOfArguments, lpArguments), stdcall. */
void hle_seh_RaiseException(void) {
    uint32_t code  = A32(0);
    uint32_t flags = A32(1);
    uint32_t n     = A32(2);
    uint32_t args  = A32(3);
    uint32_t post_esp = g_esp + 4u + 4u * 4u;

    if (seh_dispatch(code, flags, n, args, post_esp))
        return;

    fprintf(stderr, "[win32hle] unhandled RaiseException(0x%08X) from guest 0x%08X\n",
            code, g_cur_func);
    hle_exit(3);
}

void hle_seh_init(void) {
    recomp_eh_jump_hook = hle_eh_jump;
    recomp_trap_hook    = hle_seh_trap;
}

__attribute__((constructor)) static void install_seh_hooks(void) {
    hle_seh_init();
}
