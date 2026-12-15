/*
 * dplay1_sp.h - DirectPlay 1.0 Service Provider (dpwsock.dll / dpsocket.dll)
 * for native32 Windows hosts.
 *
 * Exposes __cdecl dplay1_sp_create(const GUID *guid) returning the 24-slot
 * inner CImpIDirectPlay COM object over Winsock2 TCP star + UDP LAN discovery,
 * wire-compatible with runtime/win32hle/dplay1_sp.c.
 */
#pragma once
#include <stdint.h>

#ifdef _WIN32
#include <windows.h>
#ifdef __cplusplus
extern "C" {
#endif
void *__cdecl dplay1_sp_create(const GUID *guid);
int           dplay1_sp_is_dll(const char *name);
void          dplay1_sp_set_config(const char *host, uint16_t port);
void          dplay1_sp_set_bind(const char *bind_addr);
#ifdef __cplusplus
}
#endif
#endif
