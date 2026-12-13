#include "hud.h"
#include "cl_util.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

static cvar_t *c_id_rotate    = nullptr;
static cvar_t *c_id_prefix    = nullptr;
static cvar_t *c_id_reconnect = nullptr;

static unsigned int g_iFakeUid = 0;

static pfnEngSrc_GetPlayerUniqueID_t g_pfnOriginalGetPlayerUniqueID = nullptr;
static pfnEngSrc_PlayerInfo_SetValueForKey_t g_pfnOriginalPlayerInfoSetValueForKey = nullptr;

static void Identity_GenerateUid()
{
    g_iFakeUid = 100000u + (unsigned int)(rand() % 900000);
}

static qboolean Hook_GetPlayerUniqueID( int iPlayer, char playerID[16] )
{
    struct cl_entity_s *local = gEngfuncs.GetLocalPlayer();

    if (local && iPlayer == local->index)
    {
        snprintf(playerID, 16, "%u", g_iFakeUid);
        return TRUE;
    }

    return g_pfnOriginalGetPlayerUniqueID(iPlayer, playerID);
}

static void Hook_PlayerInfo_SetValueForKey( const char *key, const char *value )
{
    if (key && (!stricmp(key, "_uid") || !stricmp(key, "cl_uid") || !stricmp(key, "uid")))
    {
        char buf[16];
        snprintf(buf, sizeof(buf), "%u", g_iFakeUid);
        g_pfnOriginalPlayerInfoSetValueForKey(key, buf);
        return;
    }

    g_pfnOriginalPlayerInfoSetValueForKey(key, value);
}

void Identity_ForceNew()
{
    Identity_GenerateUid();

    char cmd[128];
    const char *prefix = (c_id_prefix && c_id_prefix->string[0]) ? c_id_prefix->string : "player";
    int num = 1000 + (rand() % 9000);

    char name[32];
    snprintf(name, sizeof(name), "%s%d", prefix, num);

    snprintf(cmd, sizeof(cmd), "name \"%s\"\n", name);
    gEngfuncs.pfnClientCmd(cmd);

    snprintf(cmd, sizeof(cmd), "setinfo _uid %u\n", g_iFakeUid);
    gEngfuncs.pfnClientCmd(cmd);

    snprintf(cmd, sizeof(cmd), "setinfo cl_uid %u\n", g_iFakeUid);
    gEngfuncs.pfnClientCmd(cmd);

    if (c_id_reconnect && c_id_reconnect->value != 0.0f)
    {
        gEngfuncs.pfnClientCmd("disconnect\n");
        gEngfuncs.Con_Printf("[identity] Disconnected. Rejoin to apply new UID.\n");
    }
}

static void Identity_NewCommand()
{
    Identity_ForceNew();
    gEngfuncs.Con_Printf("[identity] new uid: %u\n", g_iFakeUid);
}

static void Identity_StatusCommand()
{
    gEngfuncs.Con_Printf("[identity] fake uid: %u\n", g_iFakeUid);
}

void Identity_InstallHooks()
{
    g_pfnOriginalGetPlayerUniqueID = gEngfuncs.GetPlayerUniqueID;
    gEngfuncs.GetPlayerUniqueID = Hook_GetPlayerUniqueID;

    g_pfnOriginalPlayerInfoSetValueForKey = gEngfuncs.PlayerInfo_SetValueForKey;
    gEngfuncs.PlayerInfo_SetValueForKey = Hook_PlayerInfo_SetValueForKey;
}

void Identity_Init()
{
    c_id_rotate    = CVAR_CREATE("id_rotate",    "0",      FCVAR_ARCHIVE);
    c_id_prefix    = CVAR_CREATE("id_prefix",    "player", FCVAR_ARCHIVE);
    c_id_reconnect = CVAR_CREATE("id_reconnect", "0",      FCVAR_ARCHIVE);

    srand((unsigned int)time(NULL));

    Identity_GenerateUid();

    gEngfuncs.pfnAddCommand("id_new",    Identity_NewCommand);
    gEngfuncs.pfnAddCommand("id_status", Identity_StatusCommand);
}

void Identity_OnStartup()
{
    if (c_id_rotate && c_id_rotate->value != 0.0f)
        Identity_ForceNew();
}
