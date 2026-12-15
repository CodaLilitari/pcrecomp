/*
 * comctl32_ps.c - COMCTL32 PropertySheetA / CreatePropertySheetPageA /
 * DestroyPropertySheetPage modal tabbed property sheet implementation.
 *
 * Phase 2 Slice A stub (contract locked in win32hle.h).
 */
#include "win32hle.h"

static void ps_CreatePropertySheetPageA(void) { RET(0, 1); }
static void ps_DestroyPropertySheetPage(void) { RET(1, 1); }
static void ps_PropertySheetA(void)           { RET(0, 1); }

const win32hle_shim win32hle_comctl32_ps[] = {
    { "CreatePropertySheetPageA", ps_CreatePropertySheetPageA },
    { "DestroyPropertySheetPage", ps_DestroyPropertySheetPage },
    { "PropertySheetA",           ps_PropertySheetA },
    { 0, 0 }
};

void hle_comctl32_ps_register(void) {
    win32hle_register(win32hle_comctl32_ps);
}
