/*
 * smack.c - Clean-room pure-C Smacker (SMK2) video + audio decoder and
 * SMACKW32.DLL 13-ordinal __cdecl shim layer.
 *
 * All 13 SMACKW32.DLL (1995) exports are undecorated __cdecl (caller cleans
 * stack), so every shim returns with RET(val, 0).
 *
 * Phase 2 Slice B stub (contract locked in win32hle.h).
 */
#include "win32hle.h"

static void smk_cdecl_zero(void) { RET(0, 0); }

const win32hle_shim win32hle_smack[] = {
    /* 13 ordinals imported by HELLBEND.EXE (pe_loader binds "smackw32.dll#<ord>") */
    { "smackw32.dll#1",         smk_cdecl_zero }, /* _SmackBufferBlit */
    { "smackw32.dll#3",         smk_cdecl_zero }, /* _SmackBufferClose */
    { "smackw32.dll#7",         smk_cdecl_zero }, /* _SmackBufferNewPalette */
    { "smackw32.dll#8",         smk_cdecl_zero }, /* _SmackBufferOpen */
    { "smackw32.dll#9",         smk_cdecl_zero }, /* _SmackBufferFocused */
    { "smackw32.dll#10",        smk_cdecl_zero }, /* _SmackBufferSetPalette */
    { "smackw32.dll#14",        smk_cdecl_zero }, /* _SmackClose */
    { "smackw32.dll#15",        smk_cdecl_zero }, /* _SmackColorRemap */
    { "smackw32.dll#17",        smk_cdecl_zero }, /* _SmackDoFrame */
    { "smackw32.dll#21",        smk_cdecl_zero }, /* _SmackNextFrame */
    { "smackw32.dll#22",        smk_cdecl_zero }, /* _SmackOpen */
    { "smackw32.dll#28",        smk_cdecl_zero }, /* _SmackToBuffer */
    { "smackw32.dll#32",        smk_cdecl_zero }, /* _SmackWait */
    /* Undecorated symbol names for GetProcAddress / name-based imports */
    { "SmackBufferBlit",        smk_cdecl_zero },
    { "SmackBufferClose",       smk_cdecl_zero },
    { "SmackBufferNewPalette",  smk_cdecl_zero },
    { "SmackBufferOpen",        smk_cdecl_zero },
    { "SmackBufferFocused",     smk_cdecl_zero },
    { "SmackBufferSetPalette",  smk_cdecl_zero },
    { "SmackClose",             smk_cdecl_zero },
    { "SmackColorRemap",        smk_cdecl_zero },
    { "SmackDoFrame",           smk_cdecl_zero },
    { "SmackNextFrame",         smk_cdecl_zero },
    { "SmackOpen",              smk_cdecl_zero },
    { "SmackToBuffer",          smk_cdecl_zero },
    { "SmackWait",              smk_cdecl_zero },
    { 0, 0 }
};

void hle_smack_register(void) {
    win32hle_register(win32hle_smack);
}
