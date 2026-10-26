#include "tkpe.h"

/* imports.exe: an ordinary Windows program that imports from KERNEL32.dll.
 * The kernel refuses to start it alone (it resolves no imports); with the
 * tkldr.dll loader image it runs, because the loader fills the IAT. */

__declspec(dllimport) void __stdcall OutputDebugStringA(const char *s);
__declspec(dllimport) __declspec(noreturn) void __stdcall ExitProcess(unsigned int code);
__declspec(dllimport) unsigned int __stdcall GetCurrentProcessId(void);

void mainCRTStartup(void) {
    OutputDebugStringA("pe: imports resolved by the loader\n");
    ExitProcess(GetCurrentProcessId() != 0 ? 0x78 : 0x79);
}
