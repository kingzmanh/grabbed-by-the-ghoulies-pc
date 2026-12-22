/* Everything that ties this runtime to one game: names, the supported release and the addresses inside its XBE.
 * Porting another game = new values here (see PORTING.md in the Xbox OG tools template) + a regenerated
 * src/rt/gen_tables.h. CMakeLists.txt repeats GAME_NAME for the output file names. Used by C, C++ and rc. */
#ifndef GAME_CONFIG_H
#define GAME_CONFIG_H

/* ---- names ---- */
#define GAME_NAME_A      "Grabbed by the Ghoulies"           /* exe / window / ini / shortcut name */
#define GAME_NAME        L"Grabbed by the Ghoulies"
#define GAME_RELEASE     L"USA"                              /* the supported release, shown by the installer */
#define GAME_DLL_A       "ghoulies.dll"                      /* the runtime DLL (CMake target name + .dll) */
#define GAME_DLL         L"ghoulies.dll"
#define DEMOS_DLL_A      "ghoulies_demos.dll"                /* the same runtime built for the disc's demos program, see demos_config.h */
#define DEMOS_DLL        L"ghoulies_demos.dll"
#define DEMOS_SWITCH     L"-demos"                           /* command line: run the demos program instead of the game */
#define GAME_WNDCLASS    L"GrabbedByTheGhoulies"
#define GAME_REG_KEY     L"GrabbedByTheGhouliesPC"            /* HKCU ...\Uninstall\<key> */
#define GAME_LIGHTBAR_R  0x30                                 /* PlayStation pad lightbar colour */
#define GAME_LIGHTBAR_G  0xC0
#define GAME_LIGHTBAR_B  0x20

/* ---- the supported XBE (installer check; the addresses below are only valid for this build) ---- */
#define XBE_TITLE_ID     0x4D530053u
#define XBE_SIZE         4554752u
#define XBE_TIMESTAMP    0x3F71DA41u

/* ---- address range: the stub's image reserves the title's sections (0x11000 .. XBE_RANGE_END) ---- */
#define XBE_RESERVE_SIZE 0x564000                             /* stub .xbe section size */
#define XBE_RANGE_END    0x577000                             /* highest allowed section end */

#ifdef DEMOS_RUNTIME
#include "demos_config.h"
#else
#define TITLE_XBE_A      "default.xbe"
#define TITLE_XBE        L"default.xbe"
#define TITLE_LOG        L"ghoulies.log"
#define XBE_CODE_END     0x202000                             /* end of code (crash-log return addresses) */
#define XBE_GAME_CODE_END 0x171000                            /* end of the title's own code (before XDK libraries) */

/* ---- XDK library internals the runtime reads, calls or patches (XDK 5659; find them with
 *      XbSymbolDatabaseCLI -e and Ghidra). 0 = not available: the feature is skipped. ---- */
#define ADDR_D3D_RENDERSTATE     0x00181B70   /* D3D__RenderState[] */
#define ADDR_D3D_TEXTURESTATE    0x00181970   /* D3D__TextureState[4][32] */
#define ADDR_D3D_DIRTYFLAGS      0x00181968   /* D3D__DirtyFlags */
#define ADDR_D3D_PDEVICE         0x00181E08   /* g_pDevice */
#define ADDR_D3D_SIMPLE_ENCODE   0x0020A368   /* push encodings of the simple render states 0..91 */
#define ADDR_D3D_VSC_SHADOW      0x00180D50   /* vertex shader constant shadow copy */
#define ADDR_XAPI_GAMEPAD_TYPE   0x001FCDC8   /* XAPILIB__g_DeviceType_Gamepad */
#define ADDR_XAPI_MOUNT_UTILITY  0x0014BFCF   /* XMountUtilityDrive (stdcall, 4) */
#define ADDR_XAPI_FORMAT_UTILITY 0x0014C0D4   /* XFormatUtilityDrive (stdcall, 0) */
#define ADDR_XAPI_VERIFY_MEDIA   0x00150E37   /* XapiInitProcess' "genuine DVD in the drive" check (no arguments, NTSTATUS) */
#define ADDR_DS_GP_RESIDENT      0x001E34E0   /* Microsoft's resident GP DSP program in DSound (plain words) */
#define DS_GP_RESIDENT_SIZE      0x5CC
#define ADDR_DS_I3DL2_CONVERT    0x001C6AD8   /* DSound I3DL2 listener -> reverb parameters (stdcall: listener, buffer) */
#define ADDR_DS_HRTF_INSTALL     0x001C9576   /* CHRTFSource_SetFullHRTF5Channel */
#define ADDR_DS_HRTF_FLAG        0x001E3B74   /* non-zero once the HRTF table is installed */
#define ADDR_DS_3D_VOICEDATA     0x001C67F7   /* CDirectSound3DCalculator_GetVoiceData */
#define ADDR_DS_3D_CALCULATE     0x001C7DDF   /* CDirectSound3DCalculator_Calculate3D */
#define ADDR_XACT_APU_CLOCK_READ 0x001BD517   /* XACT's read of the APU sample counter (MMIO), patched to a PC clock */

/* ---- 60 fps: the title's frame timing and the places that count frames instead of time ---- */
#define ADDR_FRAME_COUNT         0x004DEA58   /* frames drawn */
#define ADDR_GAME_TIME           0x004DEA60   /* float: seconds of game time */
/* float operands inside instructions, pointed at the port's own values at 60 fps (frame_rate.c) */
#define ADDR_FPS_WATER_STEP      0x0005D804   /* 0.01: water / reflection wobble per frame */
#define ADDR_FPS_SMASH_CLAMP     0x00044AF7   /* 1/60: throw of a smashed object's pieces */
#define ADDR_FPS_SMASH_REST      0x00044A4D   /* 0.0003: motion per frame under which the pieces are at rest */
#define ADDR_FPS_CLOTH_CLAMP     0x0011E95B   /* 1/60: longest cloth step */
#define ADDR_FPS_SCROLL_STEP     0x0011E9A0   /* 0.002: texture scroll per frame */
#define ADDR_FPS_SPIN_DECAY      0x0006D303   /* 0.992: spin decay per frame */
#define ADDR_FPS_LAMP_CHANCE     0x0005759F   /* 0.01: chance per frame */
/* code */
#define ADDR_FPS_FLICKER_A       0x000FDB37   /* light flicker: test [frame counter], eax (6 bytes) */
#define ADDR_FPS_FLICKER_B       0x000FDE09
#define ADDR_FPS_VERLET_DAMP     0x0010250D   /* cloth and pieces integrator: subss xmm0, [esi+1Ch] (5 bytes) */
#define ADDR_FPS_CLOTH_TIES_CALL 0x00115D24   /* call to the cloth ties, a fixed pull per frame */
#define ADDR_FPS_CLOTH_TIES      0x001137E0

/* ---- debug-only hooks into this game's own code ([debug] verbose / log_emitters). 0 = off ---- */
#define ADDR_DBG_XACT_PLAY_CALL  0x001BC868   /* the game's call to XACT Play */
#define ADDR_DBG_XACT_PLAY       0x001C3608
#define ADDR_DBG_XACT_STOP_CALL  0x001BC89F   /* the game's call to XACT Stop */
#define ADDR_DBG_XACT_STOP       0x001C3712
#define ADDR_DBG_EMITTER         0x0012A260   /* the game's "start sound on emitter" */
#define ADDR_DBG_SOUND_SLOTS     0x004E0CE8   /* the game's 48 sound slots (0x24 bytes each) */
#endif /* DEMOS_RUNTIME */

#endif
