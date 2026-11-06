/* The game exe - tiny loader stub.
 * Linked at a fixed base of 0x10000 with a large .xbe section so that the process image itself
 * owns the Xbox title address range (XBE sections live at 0x11000..0x572000 and have no relocations).
 * The runtime DLL copies the XBE over this range (including this stub's own code, which is never
 * returned to) and runs the title's x86 code natively. */
#include <windows.h>
#include "../game_config.h"

#pragma section(".xbe", read, write, execute)
__declspec(allocate(".xbe")) unsigned char g_xbe_reserve[XBE_RESERVE_SIZE];

typedef int (__cdecl *RuntimeMainFn)(void *reserve_lo, void *reserve_hi);

void __stdcall stub_entry(void)
{
    /* Xbox contiguous memory window (VA 0x80000000 + physical). Reserve before anything else can land there. */
    VirtualAlloc((void *)0x80000000, 0x08000000, MEM_RESERVE, PAGE_READWRITE);
    HMODULE h = LoadLibraryW(GAME_DLL);
    if (!h) { MessageBoxW(0, GAME_DLL L" could not be loaded.", GAME_NAME, MB_ICONERROR); ExitProcess(1); }
    RuntimeMainFn m = (RuntimeMainFn)GetProcAddress(h, "RuntimeMain");
    if (!m) { MessageBoxW(0, L"RuntimeMain export missing.", GAME_NAME, MB_ICONERROR); ExitProcess(1); }
    ExitProcess((UINT)m((void *)0x11000, g_xbe_reserve + sizeof(g_xbe_reserve)));
}
