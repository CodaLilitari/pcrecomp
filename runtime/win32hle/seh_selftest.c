/*
 * seh_selftest.c - verify win32hle guest SEH (RaiseException, RtlUnwind,
 * SetUnhandledExceptionFilter, RECOMP_EH_FRAME / RECOMP_EH_RET_FRAME) and
 * default C: drive path fallback on both 32-bit flat and 64-bit HLE_BASED=1.
 */
#define _GNU_SOURCE
#define RECOMP_GENERATED_CODE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"
#include "host.h"

static int fails;
#define CHECK(label, cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s\n", label); fails++; } \
} while (0)

#define LIFT_LOCALS uint32_t _flag_k = FK_NONE, _flag_a = 0, _flag_b = 0, _cf = 0; \
    (void)_flag_k; (void)_flag_a; (void)_flag_b; (void)_cf;

/* ---- synthetic lifted guest VAs ---- */
#define VA_FN_CONT_EXEC     0x00401000u
#define VA_HDL_CONT_EXEC    0x00401040u
#define VA_FN_SEARCH_OUTER  0x00401100u
#define VA_FN_SEARCH_INNER  0x00401140u
#define VA_HDL_SEARCH_INNER 0x00401180u
#define VA_HDL_SEARCH_OUTER 0x004011C0u
#define VA_FN_MSVC_TRY      0x00402000u
#define VA_MSVC_EXCEPT_VA   0x00402099u /* NOT in dispatch table: EH resume target */
#define VA_FN_MSVC_MID      0x00402100u
#define VA_FN_MSVC_RAISER   0x00402140u
#define VA_HDL_MSVC_MID     0x00402180u
#define VA_HDL_MSVC_OUTER   0x004021C0u
#define VA_FN_DIRECT_OUTER  0x00403000u
#define VA_DIRECT_RESUME_VA 0x00403088u /* NOT in dispatch table: RtlUnwind TargetIp */
#define VA_FN_DIRECT_INNER  0x00403100u
#define VA_HDL_DIRECT_INNER 0x00403140u
#define VA_HDL_DIRECT_OUTER 0x00403180u
#define VA_FN_UNHANDLED     0x00404000u
#define VA_HDL_UNHANDLED    0x00404040u
#define VA_FN_EPI_ANCESTOR  0x00405000u
#define VA_FN_EPI_MID       0x00405040u
#define VA_FN_EPI_HELPER    0x00405080u
#define VA_FN_EPI_SHARED    0x004050C0u

static uint32_t va_RaiseException, va_RtlUnwind, va_SetUnhandled;

/* Observed test state */
static int g_cont_seen, g_cont_code_ok, g_cont_params_ok;
static uint32_t g_cont_eax_after;

static int g_search_order[4], g_search_n;
static uint32_t g_search_eax_after;

static int g_msvc_mid_first, g_msvc_mid_unwound, g_msvc_except_ran, g_msvc_poison;
static uint32_t g_msvc_saved_esp, g_msvc_unwind_ret, g_msvc_fs_after_unwind;

static int g_direct_inner_unwound, g_direct_resumed, g_direct_poison;
static uint32_t g_direct_resumed_eax;

static int g_unhandled_called;
static uint32_t g_unhandled_eax_after;

static uint32_t g_epi_saved_esp;
static int g_epi_poison;

/* Helper: invoke stdcall import VA with 4 args */
static void call_std4(uint32_t fn_va, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    LIFT_LOCALS
    PUSH32(g_esp, a3);
    PUSH32(g_esp, a2);
    PUSH32(g_esp, a1);
    PUSH32(g_esp, a0);
    RECOMP_ICALL(fn_va);
}

/* ---- Test 1: EXCEPTION_CONTINUE_EXECUTION + CONTEXT register edit ---- */
static void hdl_cont_exec(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_HDL_CONT_EXEC);
    uint32_t er  = MEM32(g_esp + 4u);
    uint32_t ctx = MEM32(g_esp + 12u);
    g_cont_seen++;
    g_cont_code_ok = (MEM32(er + 0x00u) == 0x11223344u);
    g_cont_params_ok = (MEM32(er + 0x10u) == 2u &&
                        MEM32(er + 0x14u) == 0xCAFEu &&
                        MEM32(er + 0x18u) == 0xBABEu);
    MEM32(ctx + 0xB0u) = 0x778899AAu;   /* CONTEXT32.Eax */
    g_eax = 0u;                         /* ExceptionContinueExecution */
    g_esp += 4u;
}

static void fn_cont_exec(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_FN_CONT_EXEC);
    uint32_t prev = MEM32(g_fs_base);
    PUSH32(g_esp, VA_HDL_CONT_EXEC);
    PUSH32(g_esp, prev);
    uint32_t reg = g_esp;
    MEM32(g_fs_base) = reg;

    PUSH32(g_esp, 0xBABEu);
    PUSH32(g_esp, 0xCAFEu);
    uint32_t params = g_esp;
    g_eax = 0x11111111u;
    call_std4(va_RaiseException, 0x11223344u, 0u, 2u, params);
    g_cont_eax_after = g_eax;

    g_esp += 8u;                        /* pop params */
    MEM32(g_fs_base) = prev;
    g_esp += 8u;                        /* pop SEH record */
    g_esp += 4u;                        /* ret */
}

/* ---- Test 2: EXCEPTION_CONTINUE_SEARCH chain ---- */
static void hdl_search_inner(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_HDL_SEARCH_INNER);
    if (g_search_n < 4) g_search_order[g_search_n++] = 1;
    g_eax = 1u;                         /* ExceptionContinueSearch */
    g_esp += 4u;
}

static void hdl_search_outer(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_HDL_SEARCH_OUTER);
    uint32_t ctx = MEM32(g_esp + 12u);
    if (g_search_n < 4) g_search_order[g_search_n++] = 2;
    MEM32(ctx + 0xB0u) = 0x55AAu;
    g_eax = 0u;                         /* ExceptionContinueExecution */
    g_esp += 4u;
}

static void fn_search_inner(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_FN_SEARCH_INNER);
    uint32_t prev = MEM32(g_fs_base);
    PUSH32(g_esp, VA_HDL_SEARCH_INNER);
    PUSH32(g_esp, prev);
    MEM32(g_fs_base) = g_esp;

    call_std4(va_RaiseException, 0x22334455u, 0u, 0u, 0u);
    g_search_eax_after = g_eax;

    MEM32(g_fs_base) = prev;
    g_esp += 8u;
    g_esp += 4u;
}

static void fn_search_outer(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_FN_SEARCH_OUTER);
    uint32_t prev = MEM32(g_fs_base);
    PUSH32(g_esp, VA_HDL_SEARCH_OUTER);
    PUSH32(g_esp, prev);
    MEM32(g_fs_base) = g_esp;

    RECOMP_CALL(fn_search_inner);

    MEM32(g_fs_base) = prev;
    g_esp += 8u;
    g_esp += 4u;
}

/* ---- Test 3: MSVC _except_handler3-style RtlUnwind + RECOMP_EH_MISS resume ---- */
static void hdl_msvc_mid(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_HDL_MSVC_MID);
    uint32_t er = MEM32(g_esp + 4u);
    uint32_t fl = MEM32(er + 4u);
    if (fl & 2u) g_msvc_mid_unwound++;
    else         g_msvc_mid_first++;
    g_eax = 1u;                         /* ExceptionContinueSearch */
    g_esp += 4u;
}

static void hdl_msvc_outer(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_HDL_MSVC_OUTER);
    uint32_t er  = MEM32(g_esp + 4u);
    uint32_t reg = MEM32(g_esp + 8u);
    uint32_t fl  = MEM32(er + 4u);
    if (fl & 2u) { g_eax = 1u; g_esp += 4u; return; }

    /* Pass a non-resume local label as TargetIp, like MSVC __global_unwind2:
     * RtlUnwind must unwind inner frames and RETURN to us. */
    call_std4(va_RtlUnwind, reg, 0x00409999u, er, 0x1234u);
    g_msvc_unwind_ret = g_eax;
    g_msvc_fs_after_unwind = MEM32(g_fs_base);

    /* Now transfer into the __except block inside fn_msvc_try, just like
     * MSVC _except_handler3: set ebp = reg + 16, restore esp, ICALL resume VA. */
    g_ebp = reg + 16u;
    g_esp = g_msvc_saved_esp;
    g_eax = 0xFEEDFACEu;
    RECOMP_ICALL(VA_MSVC_EXCEPT_VA);    /* misses dispatch -> RECOMP_EH_MISS -> longjmp! */
    g_msvc_poison = 1;                  /* must never execute */
    g_esp += 4u;
}

static void fn_msvc_raiser(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_FN_MSVC_RAISER);
    call_std4(va_RaiseException, 0xE0000001u, 0u, 0u, 0u);
    g_msvc_poison = 2;                  /* must never execute */
    g_esp += 4u;
}

static void fn_msvc_mid(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_FN_MSVC_MID);
    uint32_t prev = MEM32(g_fs_base);
    PUSH32(g_esp, VA_HDL_MSVC_MID);
    PUSH32(g_esp, prev);
    MEM32(g_fs_base) = g_esp;

    RECOMP_CALL(fn_msvc_raiser);
    g_msvc_poison = 3;                  /* must never execute */

    MEM32(g_fs_base) = prev;
    g_esp += 8u;
    g_esp += 4u;
}

static void fn_msvc_try(void) {
    LIFT_LOCALS
    uint32_t _itail_tgt = 0;
    static const uint32_t _eh_at[] = { VA_MSVC_EXCEPT_VA, 0u };
    RECOMP_ENTER(VA_FN_MSVC_TRY);
    RECOMP_EH_FRAME(4u, _eh_at);

    /* Standard MSVC _except_handler3 prologue: push ebp; mov ebp, esp;
     * push trylevel(-1); push scopetable(0); push handler; push fs:[0]
     * => reg is at ebp - 16, so reg + 16 == ebp == entry_esp - 4. */
    PUSH32(g_esp, g_ebp);
    g_ebp = g_esp;
    uint32_t prev = MEM32(g_fs_base);
    PUSH32(g_esp, 0xFFFFFFFFu);         /* ebp - 4: trylevel */
    PUSH32(g_esp, 0u);                  /* ebp - 8: scopetable */
    PUSH32(g_esp, VA_HDL_MSVC_OUTER);   /* ebp - 12: handler */
    PUSH32(g_esp, prev);                /* ebp - 16: prev (reg) */
    MEM32(g_fs_base) = g_esp;
    g_msvc_saved_esp = g_esp;

    RECOMP_CALL(fn_msvc_mid);
    g_msvc_poison = 4;                  /* must never execute */
    goto L_done;

L_00402099:
    g_msvc_except_ran = 1;
    CHECK("msvc except preserved eax", g_eax == 0xFEEDFACEu);
    goto L_done;

L_done:
    MEM32(g_fs_base) = MEM32(g_ebp - 16u);
    g_esp = g_ebp;
    g_ebp = POP32_VAL(g_esp);
    g_esp += 4u;
    RECOMP_EH_LEAVE();
    return;

  _ljump:
    switch (_itail_tgt) {
      case VA_MSVC_EXCEPT_VA: goto L_00402099;
      default: RECOMP_EH_LEAVE(); return;
    }
}

/* ---- Test 4: Direct RtlUnwind(target, resume_va, er, ret_val) ---- */
static void hdl_direct_inner(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_HDL_DIRECT_INNER);
    uint32_t er = MEM32(g_esp + 4u);
    if (MEM32(er + 4u) & 2u) g_direct_inner_unwound++;
    g_eax = 1u;
    g_esp += 4u;
}

static void hdl_direct_outer(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_HDL_DIRECT_OUTER);
    uint32_t er  = MEM32(g_esp + 4u);
    uint32_t reg = MEM32(g_esp + 8u);
    if (MEM32(er + 4u) & 2u) { g_eax = 1u; g_esp += 4u; return; }
    call_std4(va_RtlUnwind, reg, VA_DIRECT_RESUME_VA, er, 0x4242u);
    g_direct_poison = 1;                /* must never execute */
    g_esp += 4u;
}

static void fn_direct_inner(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_FN_DIRECT_INNER);
    uint32_t prev = MEM32(g_fs_base);
    PUSH32(g_esp, VA_HDL_DIRECT_INNER);
    PUSH32(g_esp, prev);
    MEM32(g_fs_base) = g_esp;

    call_std4(va_RaiseException, 0xE0000002u, 0u, 0u, 0u);
    g_direct_poison = 2;

    MEM32(g_fs_base) = prev;
    g_esp += 8u;
    g_esp += 4u;
}

static void fn_direct_outer(void) {
    LIFT_LOCALS
    uint32_t _itail_tgt = 0;
    static const uint32_t _eh_at[] = { VA_DIRECT_RESUME_VA, 0u };
    RECOMP_ENTER(VA_FN_DIRECT_OUTER);
    RECOMP_EH_FRAME(4u, _eh_at);

    PUSH32(g_esp, g_ebp);
    g_ebp = g_esp;
    uint32_t prev = MEM32(g_fs_base);
    PUSH32(g_esp, VA_HDL_DIRECT_OUTER);
    PUSH32(g_esp, prev);
    MEM32(g_fs_base) = g_esp;

    RECOMP_CALL(fn_direct_inner);
    g_direct_poison = 3;
    goto L_done;

L_00403088:
    g_direct_resumed = 1;
    g_direct_resumed_eax = g_eax;
    goto L_done;

L_done:
    MEM32(g_fs_base) = MEM32(g_ebp - 8u);
    g_esp = g_ebp;
    g_ebp = POP32_VAL(g_esp);
    g_esp += 4u;
    RECOMP_EH_LEAVE();
    return;

  _ljump:
    switch (_itail_tgt) {
      case VA_DIRECT_RESUME_VA: goto L_00403088;
      default: RECOMP_EH_LEAVE(); return;
    }
}

/* ---- Test 5: SetUnhandledExceptionFilter ---- */
static void hdl_unhandled(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_HDL_UNHANDLED);
    uint32_t ep  = MEM32(g_esp + 4u);
    uint32_t er  = MEM32(ep + 0u);
    uint32_t ctx = MEM32(ep + 4u);
    if (MEM32(er + 0u) == 0x33445566u) {
        g_unhandled_called++;
        MEM32(ctx + 0xB0u) = 0x9988u;
        g_eax = 0xFFFFFFFFu;            /* EXCEPTION_CONTINUE_EXECUTION */
    } else {
        g_eax = 0u;
    }
    g_esp += 8u;                        /* stdcall 1 arg + ret */
}

static void fn_unhandled(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_FN_UNHANDLED);
    PUSH32(g_esp, VA_HDL_UNHANDLED);
    RECOMP_ICALL(va_SetUnhandled);
    CHECK("SetUnhandledExceptionFilter initial prev == 0", g_eax == 0u);

    call_std4(va_RaiseException, 0x33445566u, 0u, 0u, 0u);
    g_unhandled_eax_after = g_eax;

    PUSH32(g_esp, 0u);
    RECOMP_ICALL(va_SetUnhandled);
    CHECK("SetUnhandledExceptionFilter restores previous", g_eax == VA_HDL_UNHANDLED);
    g_esp += 4u;
}

/* ---- Test 6: Shared-epilogue RECOMP_EH_RET_FRAME + RECOMP_EH_RET_CHECK ---- */
static void fn_epi_shared(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_FN_EPI_SHARED);
    g_esi = POP32_VAL(g_esp);
    g_ebx = POP32_VAL(g_esp);
    { uint32_t _re = g_esp; g_esp += 4u; RECOMP_EH_RET_CHECK(_re); return; }
}

static void fn_epi_helper(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_FN_EPI_HELPER);
    g_esp = g_epi_saved_esp;
    g_eax = 0xABCD1234u;
    RECOMP_ITAIL(VA_FN_EPI_SHARED);
    return;
}

static void fn_epi_mid(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_FN_EPI_MID);
    RECOMP_CALL(fn_epi_helper);
    g_epi_poison = 1;
    g_esp += 4u;
}

static void fn_epi_ancestor(void) {
    LIFT_LOCALS
    RECOMP_ENTER(VA_FN_EPI_ANCESTOR);
    RECOMP_EH_RET_FRAME();
    PUSH32(g_esp, g_ebx);
    PUSH32(g_esp, g_esi);
    g_epi_saved_esp = g_esp;
    RECOMP_ITAIL_CALL(VA_FN_EPI_MID);
    RECOMP_EH_LEAVE();
}

const recomp_dispatch_entry_t recomp_dispatch_table[] = {
    { VA_FN_CONT_EXEC,     fn_cont_exec },
    { VA_HDL_CONT_EXEC,    hdl_cont_exec },
    { VA_FN_SEARCH_OUTER,  fn_search_outer },
    { VA_FN_SEARCH_INNER,  fn_search_inner },
    { VA_HDL_SEARCH_INNER, hdl_search_inner },
    { VA_HDL_SEARCH_OUTER, hdl_search_outer },
    { VA_FN_MSVC_TRY,      fn_msvc_try },
    { VA_FN_MSVC_MID,      fn_msvc_mid },
    { VA_FN_MSVC_RAISER,   fn_msvc_raiser },
    { VA_HDL_MSVC_MID,     hdl_msvc_mid },
    { VA_HDL_MSVC_OUTER,   hdl_msvc_outer },
    { VA_FN_DIRECT_OUTER,  fn_direct_outer },
    { VA_FN_DIRECT_INNER,  fn_direct_inner },
    { VA_HDL_DIRECT_INNER, hdl_direct_inner },
    { VA_HDL_DIRECT_OUTER, hdl_direct_outer },
    { VA_FN_UNHANDLED,     fn_unhandled },
    { VA_HDL_UNHANDLED,    hdl_unhandled },
    { VA_FN_EPI_ANCESTOR,  fn_epi_ancestor },
    { VA_FN_EPI_MID,       fn_epi_mid },
    { VA_FN_EPI_HELPER,    fn_epi_helper },
    { VA_FN_EPI_SHARED,    fn_epi_shared },
};
const uint32_t recomp_dispatch_count = (uint32_t)(sizeof recomp_dispatch_table / sizeof recomp_dispatch_table[0]);

int main(void) {
    recomp_host_init();
    va_RaiseException = hle_resolve("RaiseException");
    va_RtlUnwind      = hle_resolve("RtlUnwind");
    va_SetUnhandled   = hle_resolve("SetUnhandledExceptionFilter");
    CHECK("SEH imports registered", va_RaiseException && va_RtlUnwind && va_SetUnhandled);

    /* Test 1 */
    hle_call_guest(VA_FN_CONT_EXEC, 0, NULL);
    CHECK("cont_exec handler ran once", g_cont_seen == 1);
    CHECK("cont_exec exception code", g_cont_code_ok);
    CHECK("cont_exec exception params", g_cont_params_ok);
    CHECK("cont_exec CONTEXT.Eax applied", g_cont_eax_after == 0x778899AAu);

    /* Test 2 */
    hle_call_guest(VA_FN_SEARCH_OUTER, 0, NULL);
    CHECK("continue_search ran inner then outer",
          g_search_n == 2 && g_search_order[0] == 1 && g_search_order[1] == 2);
    CHECK("continue_search outer resumed eax", g_search_eax_after == 0x55AAu);

    /* Test 3 */
    hle_call_guest(VA_FN_MSVC_TRY, 0, NULL);
    CHECK("msvc mid first-chance ran", g_msvc_mid_first == 1);
    CHECK("msvc mid unwind pass ran", g_msvc_mid_unwound == 1);
    CHECK("msvc RtlUnwind returned ret_val to handler", g_msvc_unwind_ret == 0x1234u);
    CHECK("msvc RtlUnwind unlinked inner frame", g_msvc_fs_after_unwind != 0 && g_msvc_fs_after_unwind != 0xFFFFFFFFu);
    CHECK("msvc __except block ran via RECOMP_EH_MISS", g_msvc_except_ran == 1);
    CHECK("msvc skipped intermediate frames", g_msvc_poison == 0);

    /* Test 4 */
    hle_call_guest(VA_FN_DIRECT_OUTER, 0, NULL);
    CHECK("direct RtlUnwind unwound inner handler", g_direct_inner_unwound == 1);
    CHECK("direct RtlUnwind resumed TargetIp", g_direct_resumed == 1);
    CHECK("direct RtlUnwind set eax", g_direct_resumed_eax == 0x4242u);
    CHECK("direct RtlUnwind skipped intermediate code", g_direct_poison == 0);

    /* Test 5 */
    hle_call_guest(VA_FN_UNHANDLED, 0, NULL);
    CHECK("unhandled filter invoked", g_unhandled_called == 1);
    CHECK("unhandled filter continued with eax", g_unhandled_eax_after == 0x9988u);

    /* Test 6 */
    mach_enter();
    uint32_t sp0 = g_esp;
    g_ebx = 0x13572468u; g_esi = 0x24681357u;
    PUSH32(g_esp, RECOMP_RETADDR);
    fn_epi_ancestor();
    CHECK("shared epilogue unwound eax", g_eax == 0xABCD1234u);
    CHECK("shared epilogue restored regs", g_ebx == 0x13572468u && g_esi == 0x24681357u);
    CHECK("shared epilogue balanced esp", g_esp == sp0);
    CHECK("shared epilogue skipped mid", g_epi_poison == 0);
    CHECK("shared epilogue popped EH frame", recomp_eh_owner(0) == NULL);
    mach_leave();

    /* Test 7: default unmapped C: drive resolves to a writable path while unmapped Q: still fails */
    {
        char out[1024];
        hle_set_drive('C', NULL);
        hle_host_path_for_write("C:\\hle_seh_default_c_check.txt", out, sizeof out, 0);
        CHECK("default C: produces non-empty host path", out[0] != 0 && strstr(out, "hle_seh_default_c_check.txt") != NULL);
        out[0] = 0;
        hle_host_path("Q:\\should_fail.txt", out, sizeof out);
        CHECK("unmapped Q: still yields empty path", out[0] == 0);
    }

    if (!fails) puts("seh selftest: PASS");
    return fails != 0;
}
