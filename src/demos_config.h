/* The demos runtime (ghoulies_demos.dll): addresses inside cdx.xbe, the separate program on the game disc that
 * Features > Play Demos starts (a menu of trailers for other Xbox games). Same XDK (5659) as the game, so the same
 * runtime sources run it; they are compiled a second time with DEMOS_RUNTIME defined, which includes this file from
 * game_config.h and gen_tables_demos.h instead of gen_tables.h. */
#define TITLE_XBE_A              "cdx.xbe"
#define TITLE_XBE                L"cdx.xbe"
#define TITLE_LOG                L"ghoulies_demos.log"

#define XBE_CODE_END             0x18E000
#define XBE_GAME_CODE_END        0x021000

#define ADDR_D3D_RENDERSTATE     0x00093B70
#define ADDR_D3D_TEXTURESTATE    0x00093970
#define ADDR_D3D_DIRTYFLAGS      0x00093968
#define ADDR_D3D_PDEVICE         0x00093E08
#define ADDR_D3D_SIMPLE_ENCODE   0x00012328
#define ADDR_D3D_VSC_SHADOW      0x00092D50
#define ADDR_XAPI_GAMEPAD_TYPE   0x00124A14
#define ADDR_XAPI_MOUNT_UTILITY  0x000244F7
#define ADDR_XAPI_FORMAT_UTILITY 0            /* not linked into this program */
#define ADDR_XAPI_VERIFY_MEDIA   0x0002629E
#define ADDR_DS_GP_RESIDENT      0x000ABA78
#define DS_GP_RESIDENT_SIZE      0x5CC
#define ADDR_DS_I3DL2_CONVERT    0x000A221C
#define ADDR_DS_HRTF_INSTALL     0            /* no 3D sounds in this program */
#define ADDR_DS_HRTF_FLAG        0x000AC10C
#define ADDR_DS_3D_VOICEDATA     0x000A1F3B
#define ADDR_DS_3D_CALCULATE     0x000A34E3
#define ADDR_XACT_APU_CLOCK_READ 0x00098993

#define ADDR_DBG_XACT_PLAY_CALL  0
#define ADDR_DBG_XACT_PLAY       0
#define ADDR_DBG_XACT_STOP_CALL  0
#define ADDR_DBG_XACT_STOP       0
#define ADDR_DBG_EMITTER         0
#define ADDR_DBG_SOUND_SLOTS     0
