/*
 * dplay1_sp.c - DirectPlay 1.0 Service Provider (dpwsock.dll / dpsocket.dll)
 * for native32 Windows hosts.
 *
 * Phase 2 Slice C stub (contract locked in runtime/native32/dplay1_sp.h).
 */
#include "dplay1_sp.h"
#include <string.h>

#ifdef _WIN32
static const char *base_name(const char *p) {
    if (!p) return "";
    const char *b = p + strlen(p);
    while (b > p && b[-1] != '\\' && b[-1] != '/' && b[-1] != ':') b--;
    return b;
}

int dplay1_sp_is_dll(const char *name) {
    const char *b = base_name(name);
    return _stricmp(b, "dpwsock.dll") == 0 || _stricmp(b, "dpsocket.dll") == 0 ||
           _stricmp(b, "dpwsock") == 0     || _stricmp(b, "dpsocket") == 0;
}

void *__cdecl dplay1_sp_create(const GUID *guid) {
    (void)guid;
    return NULL;
}

void dplay1_sp_set_config(const char *host, uint16_t port) {
    (void)host;
    (void)port;
}
#endif
