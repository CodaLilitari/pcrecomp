/*
 * dplayx.c - DirectPlay, the local session only.
 *
 * Enough of IDirectPlay / IDirectPlay4A and IDirectPlayLobbyA for a title
 * that creates DirectPlay at startup and offers multiplayer from its menus
 * (Galactic Battlegrounds refuses to run without it): one session object
 * with a local player, no connections, no sessions, no messages. Methods
 * with nothing to do return DP_OK; ones that need a network return
 * DPERR_UNSUPPORTED. The real wire implementation is native32's dplay32.c.
 * HLE_DPTRACE=1 logs every call, so a title that needs more names it.
 *
 * The era's games import dplayx.dll by ordinal (1 DirectPlayCreate,
 * 2 DirectPlayEnumerateA, 4 DirectPlayLobbyCreateA), hence the dll#n aliases.
 * QueryInterface on the session swaps in the IDirectPlay4 vtable whatever
 * was asked for, as hle_com_QueryInterface serves one interface per object;
 * DirectPlayCreate hands out the version-1 layout first, as the real one
 * does.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"

#define DP_OK                    0u
#define DPERR_GENERIC            0x80004005u
#define DPERR_UNSUPPORTED        0x80004001u
#define DPERR_INVALIDPARAMS      0x80070057u
#define DPERR_NOMESSAGES         0x887700BEu
#define DPERR_NOSESSIONS         0x887700BCu
#define DPERR_BUFFERTOOSMALL     0x8877001Eu
#define DPERR_NOTLOBBIED         0x8877042Eu    /* MAKE_DPHRESULT(1070) */

static int trace(void) { static int on = -1; if (on < 0) on = getenv("HLE_DPTRACE") != NULL; return on; }
#define LOG(...) do { if (trace()) { fprintf(stderr, "[dplay] " __VA_ARGS__); } } while (0)

static uint32_t g_vt_dp1, g_vt_dp4, g_vt_lobby;

#define UNSUP(name, nargs) static void name(void) { LOG("%s: unsupported\n", #name); RET(DPERR_UNSUPPORTED, nargs); }
UNSUP(dp_GetPlayerAddress, 4)
UNSUP(dp_AddGroupToGroup, 3)
UNSUP(dp_CreateGroupInGroup, 7)
UNSUP(dp_DeleteGroupFromGroup, 3)
UNSUP(dp_EnumGroupsInGroup, 6)
UNSUP(dp_GetGroupConnectionSettings, 5)
UNSUP(dp_SecureOpen, 5)
UNSUP(dp_SendChatMessage, 5)
UNSUP(dp_SetGroupConnectionSettings, 4)
UNSUP(dp_StartSession, 3)
UNSUP(dp_GetGroupParent, 3)
UNSUP(dp_GetPlayerAccount, 5)
UNSUP(dp_GetGroupOwner, 3)
UNSUP(dp_SetGroupOwner, 3)
UNSUP(dp1_EnumSessions, 6)
UNSUP(dp1_Open, 2)
UNSUP(lb_CreateAddress, 7)
UNSUP(lb_EnumAddress, 5)
UNSUP(lb_EnumLocalApplications, 4)
UNSUP(lb_ReceiveLobbyMessage, 6)
UNSUP(lb_RunApplication, 5)
UNSUP(lb_SendLobbyMessage, 5)
UNSUP(lb_SetLobbyMessageEvent, 4)
UNSUP(lb_CreateCompoundAddress, 5)
UNSUP(lb_ConnectEx, 5)
UNSUP(lb_RegisterApplication, 3)
UNSUP(lb_UnregisterApplication, 3)
UNSUP(lb_WaitForConnectionSettings, 2)   /* (this, flags) */

/* Not started by a lobby: what a title asks at startup to decide whether to
 * join a lobby's session or show its own menus. */
static void lb_GetConnectionSettings(void) {     /* (this, appid, data, &size) */
    LOG("IDirectPlayLobby::GetConnectionSettings: not lobbied\n");
    if (A32(3)) MEM32(A32(3)) = 0;
    RET(DPERR_NOTLOBBIED, 4);
}

#define OK(name, nargs) static void name(void) { LOG("%s\n", #name); RET(DP_OK, nargs); }
OK(dp_AddPlayerToGroup, 3)
OK(dp_Close, 1)
OK(dp_DeletePlayerFromGroup, 3)
OK(dp_Destroy, 2)
OK(dp_Initialize, 2)
OK(dp_Open, 3)
OK(dp_Send, 6)
OK(dp_SendEx, 10)
OK(dp_SetData, 5)
OK(dp_SetName, 4)
OK(dp_SetSessionDesc, 3)
OK(dp_InitializeConnection, 3)
OK(dp_CancelMessage, 3)
OK(dp_CancelPriority, 4)
OK(dp1_EnableNewPlayers, 2)
OK(dp1_SaveSession, 2)
OK(lb_SetConnectionSettings, 4)
OK(lb_EnumAddressTypes, 5)

/* QueryInterface on the session: the version-4 vtable answers (slot layout
 * of 2 and 3 is its prefix). */
static void dp_QueryInterface(void) {            /* (this, iid, &out) */
    uint32_t self = A32(0);
    LOG("IDirectPlay::QueryInterface\n");
    if (!A32(2)) RET(DPERR_INVALIDPARAMS, 3);
    MEM32(self) = g_vt_dp4;
    MEM32(A32(2)) = self;
    MEM32(self + 4)++;
    RET(DP_OK, 3);
}

static void dp_CreateEntity(void) {              /* CreatePlayer/CreateGroup, v2+: (&id, ...) */
    static uint32_t next_id = 1;
    LOG("IDirectPlay::Create*\n");
    if (A32(1)) MEM32(A32(1)) = next_id++;
    RET(DP_OK, 7);
}
static void dp_CreateGroup4(void) {              /* CreateGroup has one arg fewer */
    static uint32_t next_id = 1000;
    if (A32(1)) MEM32(A32(1)) = next_id++;
    RET(DP_OK, 6);
}
static void dp1_CreatePlayer(void) {             /* (&id, friendly, formal, &event) */
    static uint32_t next_id = 1;
    if (A32(1)) MEM32(A32(1)) = next_id++;
    if (A32(4)) MEM32(A32(4)) = 0;
    RET(DP_OK, 5);
}
static void dp1_CreateGroup(void) {              /* (&id, friendly, formal) */
    static uint32_t next_id = 1000;
    if (A32(1)) MEM32(A32(1)) = next_id++;
    RET(DP_OK, 4);
}

static void dp_GetCaps(void) {                   /* (this, DPCAPS*, flags) - v2+ */
    uint32_t c = A32(1);
    LOG("IDirectPlay::GetCaps\n");
    if (!c) RET(DPERR_INVALIDPARAMS, 3);
    uint32_t size = MEM32(c);
    if (size >= 8) { for (uint32_t i = 4; i + 4 <= size; i += 4) MEM32(c + i) = 0; }
    RET(DP_OK, 3);
}
static void dp1_GetCaps(void) {                  /* (this, DPCAPS*) - v1 */
    uint32_t c = A32(1);
    if (!c) RET(DPERR_INVALIDPARAMS, 2);
    uint32_t size = MEM32(c);
    if (size >= 8) { for (uint32_t i = 4; i + 4 <= size; i += 4) MEM32(c + i) = 0; }
    RET(DP_OK, 2);
}
static void dp_GetPlayerCaps(void) {             /* (this, id, DPCAPS*, flags) */
    uint32_t c = A32(2);
    if (!c) RET(DPERR_INVALIDPARAMS, 4);
    uint32_t size = MEM32(c);
    if (size >= 8) { for (uint32_t i = 4; i + 4 <= size; i += 4) MEM32(c + i) = 0; }
    RET(DP_OK, 4);
}
static void dp1_GetPlayerCaps(void) {
    uint32_t c = A32(2);
    if (!c) RET(DPERR_INVALIDPARAMS, 3);
    uint32_t size = MEM32(c);
    if (size >= 8) { for (uint32_t i = 4; i + 4 <= size; i += 4) MEM32(c + i) = 0; }
    RET(DP_OK, 3);
}

static void dp_EnumNone5(void) { LOG("IDirectPlay::Enum* (none)\n"); RET(DP_OK, 5); }
static void dp_EnumNone6(void) { LOG("IDirectPlay::Enum* (none)\n"); RET(DP_OK, 6); }

static void dp_GetData(void) {                   /* (this, id, data, &size, flags) */
    if (A32(3)) MEM32(A32(3)) = 0;
    RET(DP_OK, 5);
}
static void dp_GetName(void) {                   /* (this, id, DPNAME*, &size) */
    uint32_t data = A32(2), *size = A32(3) ? (uint32_t *)APTR(3) : NULL;
    const uint32_t need = 16;                    /* sizeof(DPNAME) */
    if (size && *size < need) { *size = need; RET(DPERR_BUFFERTOOSMALL, 4); }
    if (data) { MEM32(data) = need; MEM32(data + 4) = 0; MEM32(data + 8) = 0; MEM32(data + 12) = 0; }
    if (size) *size = need;
    RET(DP_OK, 4);
}
static void dp1_GetPlayerName(void) {            /* (this, id, friendly, &fn, formal, &ln) */
    if (A32(2)) *(char *)APTR(2) = 0;
    if (A32(4)) *(char *)APTR(4) = 0;
    if (A32(3)) MEM32(A32(3)) = 1;
    if (A32(5)) MEM32(A32(5)) = 1;
    RET(DP_OK, 6);
}
static void dp_GetMessageCount(void) { if (A32(2)) MEM32(A32(2)) = 0; RET(DP_OK, 3); }
static void dp_GetMessageQueue(void) {
    if (A32(4)) MEM32(A32(4)) = 0;
    if (A32(5)) MEM32(A32(5)) = 0;
    RET(DP_OK, 6);
}
static void dp_GetFlags(void) { if (A32(2)) MEM32(A32(2)) = 0; RET(DP_OK, 3); }
static void dp_GetSessionDesc(void) {            /* (this, desc, &size) */
    uint32_t data = A32(1), *size = A32(2) ? (uint32_t *)APTR(2) : NULL;
    const uint32_t need = 80;                    /* sizeof(DPSESSIONDESC2) */
    LOG("IDirectPlay::GetSessionDesc\n");
    if (size && *size < need) { *size = need; RET(DPERR_BUFFERTOOSMALL, 3); }
    if (data) { memset((void *)APTR(1), 0, need); MEM32(data) = need; }
    if (size) *size = need;
    RET(DP_OK, 3);
}
static void dp_Receive(void) { RET(DPERR_NOMESSAGES, 6); }

static void lb_Connect(void);                    /* below */

static void vtables(void) {
    if (g_vt_dp4) return;
    static const win32hle_shim dp4[] = {
        { "IDirectPlay4::QueryInterface", dp_QueryInterface }, { "IDirectPlay4::AddRef", hle_com_AddRef },
        { "IDirectPlay4::Release", hle_com_Release }, { "IDirectPlay4::AddPlayerToGroup", dp_AddPlayerToGroup },
        { "IDirectPlay4::Close", dp_Close }, { "IDirectPlay4::CreateGroup", dp_CreateGroup4 },
        { "IDirectPlay4::CreatePlayer", dp_CreateEntity }, { "IDirectPlay4::DeletePlayerFromGroup", dp_DeletePlayerFromGroup },
        { "IDirectPlay4::DestroyGroup", dp_Destroy }, { "IDirectPlay4::DestroyPlayer", dp_Destroy },
        { "IDirectPlay4::EnumGroupPlayers", dp_EnumNone6 }, { "IDirectPlay4::EnumGroups", dp_EnumNone5 },
        { "IDirectPlay4::EnumPlayers", dp_EnumNone5 }, { "IDirectPlay4::EnumSessions", dp_EnumNone6 },
        { "IDirectPlay4::GetCaps", dp_GetCaps }, { "IDirectPlay4::GetGroupData", dp_GetData },
        { "IDirectPlay4::GetGroupName", dp_GetName }, { "IDirectPlay4::GetMessageCount", dp_GetMessageCount },
        { "IDirectPlay4::GetPlayerAddress", dp_GetPlayerAddress }, { "IDirectPlay4::GetPlayerCaps", dp_GetPlayerCaps },
        { "IDirectPlay4::GetPlayerData", dp_GetData }, { "IDirectPlay4::GetPlayerName", dp_GetName },
        { "IDirectPlay4::GetSessionDesc", dp_GetSessionDesc }, { "IDirectPlay4::Initialize", dp_Initialize },
        { "IDirectPlay4::Open", dp_Open }, { "IDirectPlay4::Receive", dp_Receive },
        { "IDirectPlay4::Send", dp_Send }, { "IDirectPlay4::SetGroupData", dp_SetData },
        { "IDirectPlay4::SetGroupName", dp_SetName }, { "IDirectPlay4::SetPlayerData", dp_SetData },
        { "IDirectPlay4::SetPlayerName", dp_SetName }, { "IDirectPlay4::SetSessionDesc", dp_SetSessionDesc },
        { "IDirectPlay4::AddGroupToGroup", dp_AddGroupToGroup }, { "IDirectPlay4::CreateGroupInGroup", dp_CreateGroupInGroup },
        { "IDirectPlay4::DeleteGroupFromGroup", dp_DeleteGroupFromGroup }, { "IDirectPlay4::EnumConnections", dp_EnumNone5 },
        { "IDirectPlay4::EnumGroupsInGroup", dp_EnumGroupsInGroup }, { "IDirectPlay4::GetGroupConnectionSettings", dp_GetGroupConnectionSettings },
        { "IDirectPlay4::InitializeConnection", dp_InitializeConnection }, { "IDirectPlay4::SecureOpen", dp_SecureOpen },
        { "IDirectPlay4::SendChatMessage", dp_SendChatMessage }, { "IDirectPlay4::SetGroupConnectionSettings", dp_SetGroupConnectionSettings },
        { "IDirectPlay4::StartSession", dp_StartSession }, { "IDirectPlay4::GetGroupFlags", dp_GetFlags },
        { "IDirectPlay4::GetGroupParent", dp_GetGroupParent }, { "IDirectPlay4::GetPlayerAccount", dp_GetPlayerAccount },
        { "IDirectPlay4::GetPlayerFlags", dp_GetFlags }, { "IDirectPlay4::GetGroupOwner", dp_GetGroupOwner },
        { "IDirectPlay4::SetGroupOwner", dp_SetGroupOwner }, { "IDirectPlay4::SendEx", dp_SendEx },
        { "IDirectPlay4::GetMessageQueue", dp_GetMessageQueue }, { "IDirectPlay4::CancelMessage", dp_CancelMessage },
        { "IDirectPlay4::CancelPriority", dp_CancelPriority }, { 0, 0 } };
    static const win32hle_shim dp1[] = {
        { "IDirectPlay::QueryInterface", dp_QueryInterface }, { "IDirectPlay::AddRef", hle_com_AddRef },
        { "IDirectPlay::Release", hle_com_Release }, { "IDirectPlay::AddPlayerToGroup", dp_AddPlayerToGroup },
        { "IDirectPlay::Close", dp_Close }, { "IDirectPlay::CreatePlayer", dp1_CreatePlayer },
        { "IDirectPlay::CreateGroup", dp1_CreateGroup }, { "IDirectPlay::DeletePlayerFromGroup", dp_DeletePlayerFromGroup },
        { "IDirectPlay::DestroyPlayer", dp_Destroy }, { "IDirectPlay::DestroyGroup", dp_Destroy },
        { "IDirectPlay::EnableNewPlayers", dp1_EnableNewPlayers }, { "IDirectPlay::EnumGroupPlayers", dp_EnumNone5 },
        { "IDirectPlay::EnumGroups", dp_EnumNone5 }, { "IDirectPlay::EnumPlayers", dp_EnumNone5 },
        { "IDirectPlay::EnumSessions", dp1_EnumSessions }, { "IDirectPlay::GetCaps", dp1_GetCaps },
        { "IDirectPlay::GetMessageCount", dp_GetMessageCount }, { "IDirectPlay::GetPlayerCaps", dp1_GetPlayerCaps },
        { "IDirectPlay::GetPlayerName", dp1_GetPlayerName }, { "IDirectPlay::Initialize", dp_Initialize },
        { "IDirectPlay::Open", dp1_Open }, { "IDirectPlay::Receive", dp_Receive },
        { "IDirectPlay::SaveSession", dp1_SaveSession }, { "IDirectPlay::Send", dp_Send },
        { "IDirectPlay::SetPlayerName", dp_SetName }, { 0, 0 } };
    static const win32hle_shim lb[] = {
        { "IDirectPlayLobby::QueryInterface", hle_com_QueryInterface }, { "IDirectPlayLobby::AddRef", hle_com_AddRef },
        { "IDirectPlayLobby::Release", hle_com_Release }, { "IDirectPlayLobby::Connect", lb_Connect },
        { "IDirectPlayLobby::CreateAddress", lb_CreateAddress }, { "IDirectPlayLobby::EnumAddress", lb_EnumAddress },
        { "IDirectPlayLobby::EnumAddressTypes", lb_EnumAddressTypes }, { "IDirectPlayLobby::EnumLocalApplications", lb_EnumLocalApplications },
        { "IDirectPlayLobby::GetConnectionSettings", lb_GetConnectionSettings }, { "IDirectPlayLobby::ReceiveLobbyMessage", lb_ReceiveLobbyMessage },
        { "IDirectPlayLobby::RunApplication", lb_RunApplication }, { "IDirectPlayLobby::SendLobbyMessage", lb_SendLobbyMessage },
        { "IDirectPlayLobby::SetConnectionSettings", lb_SetConnectionSettings }, { "IDirectPlayLobby::SetLobbyMessageEvent", lb_SetLobbyMessageEvent },
        { "IDirectPlayLobby::CreateCompoundAddress", lb_CreateCompoundAddress }, { "IDirectPlayLobby::ConnectEx", lb_ConnectEx },
        { "IDirectPlayLobby::RegisterApplication", lb_RegisterApplication }, { "IDirectPlayLobby::UnregisterApplication", lb_UnregisterApplication },
        { "IDirectPlayLobby::WaitForConnectionSettings", lb_WaitForConnectionSettings }, { 0, 0 } };
    g_vt_dp4 = hle_com_vtable(dp4);
    g_vt_dp1 = hle_com_vtable(dp1);
    g_vt_lobby = hle_com_vtable(lb);
}

static void lb_Connect(void) {                   /* (this, flags, &out, outer) */
    LOG("IDirectPlayLobby::Connect\n");
    if (!A32(2)) RET(DPERR_INVALIDPARAMS, 4);
    vtables();
    MEM32(A32(2)) = hle_com_new(g_vt_dp4, 64);
    RET(DP_OK, 4);
}

static void dx_DirectPlayCreate(void) {          /* (guid, &out, outer) */
    LOG("DirectPlayCreate\n");
    if (!A32(1)) RET(DPERR_INVALIDPARAMS, 3);
    vtables();
    MEM32(A32(1)) = hle_com_new(g_vt_dp1, 64);
    RET(DP_OK, 3);
}
static void dx_DirectPlayEnumerateA(void) {      /* (callback, context): no service providers */
    LOG("DirectPlayEnumerateA\n");
    RET(DP_OK, 2);
}
static void dx_DirectPlayLobbyCreateA(void) {    /* (guid, &out, outer, data, size) */
    LOG("DirectPlayLobbyCreateA\n");
    if (!A32(1)) RET(DPERR_INVALIDPARAMS, 5);
    vtables();
    MEM32(A32(1)) = hle_com_new(g_vt_lobby, 64);
    RET(DP_OK, 5);
}

const win32hle_shim win32hle_dplayx[] = {
    { "dplayx.dll#1", dx_DirectPlayCreate }, { "DirectPlayCreate", dx_DirectPlayCreate },
    { "dplayx.dll#2", dx_DirectPlayEnumerateA }, { "DirectPlayEnumerateA", dx_DirectPlayEnumerateA },
    { "dplayx.dll#4", dx_DirectPlayLobbyCreateA }, { "DirectPlayLobbyCreateA", dx_DirectPlayLobbyCreateA },
    { NULL, NULL }
};
