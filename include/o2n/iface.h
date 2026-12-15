#pragma once

/*
 * Service interfaces the runtime knows command by command.
 *
 * Switch 1 am answers a command it does not have by closing the game's
 * whole session (appletOE command 10, IApplicationProxy command 60),
 * which takes every am object of the game with it. So for the interfaces
 * listed here, each command is classified:
 *
 *   Switch 1      known on Switch 1: sent to the service.
 *   Switch 2      Switch 2 only: never sent. The runtime answers it, either
 *                 with a local object (a Switch 2 getter whose interface the
 *                 runtime implements locally) or with a typed error.
 *   unclassified  in neither table: sent, and logged once.
 *   runtime       a Switch 1 command the runtime answers itself with a local
 *                 object, when it can (fsp-srv OpenDataStorageByCurrentProcess:
 *                 the game's RomFS from the SD card). Otherwise sent.
 *
 * Objects of a "local" interface exist only in the runtime; every command on
 * them is answered by the runtime.
 *
 * Sources: Switch 1 commands from switchbrew's Applet Manager page (entries
 * without the [S2] tag), Switch 2 commands from its [S2] entries, and the
 * command IDs in the game SDK's own proxy classes for IApplicationProxy,
 * IPerformanceFunctions and IGraphicsScalingParametersFunctions.
 */

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    O2N_IF_NONE = 0,
    O2N_IF_AM_SERVICE,        /* appletOE root: IApplicationProxyService */
    O2N_IF_AM_PROXY,          /* IApplicationProxy */
    O2N_IF_AM_COMMON_STATE,   /* ICommonStateGetter */
    O2N_IF_AM_SELF,           /* ISelfController */
    O2N_IF_AM_WINDOW,         /* IWindowController */
    O2N_IF_AM_AUDIO,          /* IAudioController */
    O2N_IF_AM_DISPLAY,        /* IDisplayController */
    O2N_IF_AM_WINDING,        /* IProcessWindingController */
    O2N_IF_AM_APPLET_CREATOR, /* ILibraryAppletCreator */
    O2N_IF_AM_APP_FUNCS,      /* IApplicationFunctions */
    O2N_IF_AM_DEBUG,          /* IDebugFunctions */
    O2N_IF_AM_PERFORMANCE,    /* IPerformanceFunctions (Switch 2, local) */
    O2N_IF_AM_GFX_SCALING,    /* IGraphicsScalingParametersFunctions (Switch 2, local) */
    O2N_IF_FS_PROXY,          /* fsp-srv root: IFileSystemProxy */
    O2N_IF_FS_ROM_STORAGE,    /* IStorage of the RomFS from the SD card (local) */
    O2N_IF_AM_LA_ACCESSOR,    /* ILibraryAppletAccessor */
    O2N_IF_AM_STORAGE,        /* am IStorage: library applet arguments and results */
    O2N_IF_AM_STORAGE_ACCESSOR, /* am IStorageAccessor */
    O2N_IF_COUNT
} O2nIface;

typedef enum {
    O2N_CMD_UNCLASSIFIED = 0,
    O2N_CMD_SWITCH1,
    O2N_CMD_SWITCH2,
    O2N_CMD_RUNTIME,
} O2nCmdClass;

/* What a CMIF server returns for a command it does not know (sf, 221). The
   runtime uses it for the Switch 2 commands it answers but does not
   implement. Switch 1 am itself closes the session instead. */
#define O2N_IPC_RC_UNKNOWN_COMMAND 0x1BA0Au

const char *o2n_iface_name(O2nIface k);
/* Objects of this interface exist only in the runtime. */
bool o2n_iface_local(O2nIface k);
O2nCmdClass o2n_iface_classify(O2nIface k, uint32_t cmd);
/* Interface of the object a getter command returns, or O2N_IF_NONE. All
   getters listed return one object and no other output data. */
O2nIface o2n_iface_child(O2nIface k, uint32_t cmd);
/* Interface of a service's root object once the session is a domain. */
O2nIface o2n_iface_root(const char *service);
