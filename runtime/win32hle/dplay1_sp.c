/*
 * dplay1_sp.c - DirectPlay 1.0 Service Provider (dpwsock.dll / dpsocket.dll)
 * exporting __cdecl CreateNewDirectPlay(LPGUID) returning the 24-slot inner
 * CImpIDirectPlay COM object over POSIX TCP star + UDP LAN discovery.
 *
 * Phase 2 Slice C stub (contract locked in win32hle.h).
 */
#include "win32hle.h"

/* CreateNewDirectPlay is __cdecl (1 arg popped by caller -> RET(val, 0)). */
static void dp1_CreateNewDirectPlay(void) {
    RET(0, 0);
}

const win32hle_shim win32hle_dplay1[] = {
    { "CreateNewDirectPlay", dp1_CreateNewDirectPlay },
    { 0, 0 }
};

void hle_dplay1_register(void) {
    hle_module_register_synth("dpwsock");
    hle_module_register_synth("dpsocket");
    win32hle_register(win32hle_dplay1);
}

void hle_dplay1_set_config(const char *host, uint16_t port) {
    (void)host;
    (void)port;
}
