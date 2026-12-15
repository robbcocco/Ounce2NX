#include "o2n/iface.h"

#include "o2n/util.h"

/* Runs on game threads (see GAME_THREAD_OBJS): data and lookups only. */

typedef struct {
    uint16_t cmd;
    uint8_t child;
} Child;

typedef struct {
    const char *name;
    bool local;
    const uint16_t *s1;
    uint16_t n_s1;
    const uint16_t *s2;
    uint16_t n_s2;
    const Child *child;
    uint16_t n_child;
    const uint16_t *rt; /* Switch 1 commands the runtime answers */
    uint16_t n_rt;
} Iface;

#define N(a) (uint16_t)(sizeof(a) / sizeof((a)[0]))
#define LIST(a) a, N(a)
#define NOLIST NULL, 0

/* appletOE. Command 10 (Switch 2 OpenApplicationProxy2) is renumbered to 0
   by o2n_ipc_translate before it is classified. */
static const uint16_t svc_s1[] = {0};
static const uint16_t svc_s2[] = {10, 2000};
static const Child svc_child[] = {{0, O2N_IF_AM_PROXY}};

/* The game SDK's IApplicationProxy proxy has exactly these 11 commands. */
static const uint16_t proxy_s1[] = {0, 1, 2, 3, 4, 10, 11, 20, 1000};
static const uint16_t proxy_s2[] = {40, 60};
static const Child proxy_child[] = {
    {0, O2N_IF_AM_COMMON_STATE}, {1, O2N_IF_AM_SELF},
    {2, O2N_IF_AM_WINDOW},       {3, O2N_IF_AM_AUDIO},
    {4, O2N_IF_AM_DISPLAY},      {10, O2N_IF_AM_WINDING},
    {11, O2N_IF_AM_APPLET_CREATOR}, {20, O2N_IF_AM_APP_FUNCS},
    {1000, O2N_IF_AM_DEBUG},     {40, O2N_IF_AM_PERFORMANCE},
    {60, O2N_IF_AM_GFX_SCALING},
};

static const uint16_t common_s1[] = {
    0,   1,   2,   3,   4,   5,   6,   7,   8,   9,   10,  11,  12,   13,   14,   15,   20,
    30,  31,  32,  40,  50,  51,  52,  53,  54,  55,  59,  60,  61,   62,   63,   64,   65,
    66,  67,  68,  80,  90,  91,  100, 110, 120, 130, 200, 300, 310,  320,  400,  401,  500,
    501, 502, 503, 600, 610, 611, 900, 910, 1000, 1001, 1002, 1003, 1004, 1005};
static const uint16_t common_s2[] = {650, 651, 2000, 2010};

static const uint16_t self_s1[] = {0,  1,  2,  3,  4,  9,  10,  11,  12,  13,  14,  15,  16,
                                   17, 18, 19, 20, 21, 22, 23,  24,  40,  41,  42,  43,  44,
                                   45, 46, 50, 51, 60, 61, 62,  63,  64,  65,  66,  67,  68,
                                   69, 70, 71, 72, 73, 80, 90,  91,  100, 110, 120, 130, 200,
                                   210, 211, 220, 221, 230, 240, 1000};
/* 2000 is GetGraphicsSupervisor: it returns a session, not a domain object. */
static const uint16_t self_s2[] = {2000, 2100, 2200, 2300, 2400, 2401, 2402};

static const uint16_t window_s1[] = {0, 1, 2, 10, 11, 12, 20, 21};
static const uint16_t audio_s1[] = {0, 1, 2, 3, 4, 5};
static const uint16_t display_s1[] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13,
                                      14, 15, 16, 17, 18, 20, 21, 22, 23, 24, 25, 26, 27, 28};
static const uint16_t winding_s1[] = {0, 11, 21, 22, 23, 30, 40, 41};
static const uint16_t creator_s1[] = {0, 1, 2, 3, 10, 11, 12};
/* CreateLibraryApplet (0) and CreateLibraryAppletEx (3) return the applet's
   accessor; CreateStorage, CreateTransferMemoryStorage and
   CreateHandleStorage (10-12) a storage. */
static const Child creator_child[] = {{0, O2N_IF_AM_LA_ACCESSOR},
                                      {3, O2N_IF_AM_LA_ACCESSOR},
                                      {10, O2N_IF_AM_STORAGE},
                                      {11, O2N_IF_AM_STORAGE},
                                      {12, O2N_IF_AM_STORAGE}};
/* ILibraryAppletAccessor, as the reference HLE lists it (90 and 170 are
   firmware 20 and 22 additions). PopOutData (101) and PopInteractiveOutData
   (104) return a storage. Followed so the library applet log can name the
   applet's steps; every command is still sent. */
static const uint16_t la_s1[] = {0,  1,  10, 20,  25,  30,  50,  60,  70,  80,  81, 90,
                                 100, 101, 102, 103, 104, 105, 106, 110, 120, 150, 160, 170};
static const Child la_child[] = {{101, O2N_IF_AM_STORAGE}, {104, O2N_IF_AM_STORAGE}};
/* am IStorage: 0 Open (its accessor), 1 OpenTransferStorage. */
static const uint16_t am_storage_s1[] = {0, 1};
static const Child am_storage_child[] = {{0, O2N_IF_AM_STORAGE_ACCESSOR}};
/* am IStorageAccessor: 0 GetSize, 10 Write, 11 Read. */
static const uint16_t am_storage_acc_s1[] = {0, 10, 11};

static const uint16_t funcs_s1[] = {
    1,   10,  11,  12,  13,  14,  15,  20,  21,  22,  23,  24,  25,  26,   27,  28,  29,  30,
    31,  32,  33,  34,  35,  36,  37,  40,  50,  60,  65,  66,  67,  68,  70,   71,  72,  80,
    90,  100, 101, 102, 110, 111, 112, 113, 120, 121, 122, 123, 124, 130, 131,  140, 141, 150,
    151, 160, 170, 180, 181, 190, 200, 210, 220, 300, 310, 320, 330, 500, 1000, 1001};
static const uint16_t funcs_s2[] = {230, 321};

static const uint16_t debug_s1[] = {0,   1,   10,  20,  30,  31,  40,  50,  51,  52,  53,  100,
                                    101, 110, 111, 120, 121, 122, 130, 131, 132, 140, 150, 200,
                                    210, 300, 410, 411, 412, 430, 431, 900, 910, 1000, 1001};
static const uint16_t debug_s2[] = {400, 401, 402, 403, 2000, 10000};

/* Local interfaces: the commands of the game SDK's proxy classes, named after
   the nn::oe functions that send them. ipc.c implements graphics scaling 10
   and 1050; the others are answered with O2N_IPC_RC_UNKNOWN_COMMAND.
     performance: 0 IsCpuOverclockEnabled, 1 SetCpuOverclockEnabled(bool)
     graphics scaling: 10 GetGraphicsScalingParameters (12 bytes out),
       1000 SetSupportingGraphicsScalingParametersForDebug, 1010
       SetGpuQuotaForDebug, 1020 ClearGpuQuotaForDebug, 1030
       SetScreenRatioForDebug, 1040 ClearScreenRatioForDebug, 1050
       SetGraphicsScaleChangedNotificationEnabled(bool) */
static const uint16_t perf_cmds[] = {0, 1};
static const uint16_t gfx_cmds[] = {10, 1000, 1010, 1020, 1030, 1040, 1050};

/* fsp-srv IFileSystemProxy. Not classified command by command: unlike am, fs
   answers a command it does not know with an error. 200
   OpenDataStorageByCurrentProcess returns the title's RomFS, which the
   installed NSP does not carry (fs answers 2-1001, partition not found).
   The runtime serves the dump's RomFS instead. */
static const uint16_t fs_rt[] = {200};
static const Child fs_child[] = {{200, O2N_IF_FS_ROM_STORAGE}};
/* IStorage: 0 Read, 1 Write, 2 Flush, 3 SetSize, 4 GetSize, 5 OperateRange. */
static const uint16_t storage_cmds[] = {0, 1, 2, 3, 4, 5};

static const Iface k_ifaces[O2N_IF_COUNT] = {
    [O2N_IF_NONE] = {"?", false, NOLIST, NOLIST, NOLIST},
    [O2N_IF_AM_SERVICE] = {"IApplicationProxyService", false, LIST(svc_s1), LIST(svc_s2),
                           LIST(svc_child)},
    [O2N_IF_AM_PROXY] = {"IApplicationProxy", false, LIST(proxy_s1), LIST(proxy_s2),
                         LIST(proxy_child)},
    [O2N_IF_AM_COMMON_STATE] = {"ICommonStateGetter", false, LIST(common_s1), LIST(common_s2),
                                NOLIST},
    [O2N_IF_AM_SELF] = {"ISelfController", false, LIST(self_s1), LIST(self_s2), NOLIST},
    [O2N_IF_AM_WINDOW] = {"IWindowController", false, LIST(window_s1), NOLIST, NOLIST},
    [O2N_IF_AM_AUDIO] = {"IAudioController", false, LIST(audio_s1), NOLIST, NOLIST},
    [O2N_IF_AM_DISPLAY] = {"IDisplayController", false, LIST(display_s1), NOLIST, NOLIST},
    [O2N_IF_AM_WINDING] = {"IProcessWindingController", false, LIST(winding_s1), NOLIST, NOLIST},
    [O2N_IF_AM_APPLET_CREATOR] = {"ILibraryAppletCreator", false, LIST(creator_s1), NOLIST,
                                  LIST(creator_child)},
    [O2N_IF_AM_APP_FUNCS] = {"IApplicationFunctions", false, LIST(funcs_s1), LIST(funcs_s2),
                             NOLIST},
    [O2N_IF_AM_DEBUG] = {"IDebugFunctions", false, LIST(debug_s1), LIST(debug_s2), NOLIST},
    [O2N_IF_AM_PERFORMANCE] = {"IPerformanceFunctions", true, NOLIST, LIST(perf_cmds), NOLIST},
    [O2N_IF_AM_GFX_SCALING] = {"IGraphicsScalingParametersFunctions", true, NOLIST,
                               LIST(gfx_cmds), NOLIST},
    [O2N_IF_FS_PROXY] = {"IFileSystemProxy", false, NOLIST, NOLIST, LIST(fs_child), LIST(fs_rt)},
    [O2N_IF_FS_ROM_STORAGE] = {"IStorage (RomFS)", true, NOLIST, LIST(storage_cmds), NOLIST},
    [O2N_IF_AM_LA_ACCESSOR] = {"ILibraryAppletAccessor", false, LIST(la_s1), NOLIST,
                               LIST(la_child)},
    [O2N_IF_AM_STORAGE] = {"IStorage", false, LIST(am_storage_s1), NOLIST,
                           LIST(am_storage_child)},
    [O2N_IF_AM_STORAGE_ACCESSOR] = {"IStorageAccessor", false, LIST(am_storage_acc_s1), NOLIST,
                                    NOLIST},
};

static const Iface *get(O2nIface k)
{
    return (unsigned)k < O2N_IF_COUNT ? &k_ifaces[k] : &k_ifaces[O2N_IF_NONE];
}

static bool in(const uint16_t *list, uint16_t n, uint32_t cmd)
{
    for (uint16_t k = 0; k < n; k++) {
        if (list[k] == cmd) {
            return true;
        }
    }
    return false;
}

const char *o2n_iface_name(O2nIface k)
{
    return get(k)->name;
}

bool o2n_iface_local(O2nIface k)
{
    return get(k)->local;
}

O2nCmdClass o2n_iface_classify(O2nIface k, uint32_t cmd)
{
    const Iface *f = get(k);
    if (in(f->rt, f->n_rt, cmd)) {
        return O2N_CMD_RUNTIME;
    }
    if (f->local || in(f->s2, f->n_s2, cmd)) {
        return O2N_CMD_SWITCH2;
    }
    return in(f->s1, f->n_s1, cmd) ? O2N_CMD_SWITCH1 : O2N_CMD_UNCLASSIFIED;
}

O2nIface o2n_iface_child(O2nIface k, uint32_t cmd)
{
    const Iface *f = get(k);
    for (uint16_t i = 0; i < f->n_child; i++) {
        if (f->child[i].cmd == cmd) {
            return (O2nIface)f->child[i].child;
        }
    }
    return O2N_IF_NONE;
}

O2nIface o2n_iface_root(const char *service)
{
    if (o2n_strcmp(service, "appletOE") == 0) {
        return O2N_IF_AM_SERVICE;
    }
    if (o2n_strcmp(service, "fsp-srv") == 0) {
        return O2N_IF_FS_PROXY;
    }
    return O2N_IF_NONE;
}
