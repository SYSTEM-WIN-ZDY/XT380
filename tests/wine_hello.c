// SPDX-License-Identifier: Apache-2.0
// A freestanding PE32+ console binary. Only the Windows kernel32 API is imported.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

void WINAPI wine_hello(void)
{
    static const char message[] = "XJ380_WINE_OK\r\n";
    DWORD             written   = 0;
    HANDLE            output    = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!GetCurrentProcessId() || !output || output == INVALID_HANDLE_VALUE ||
        !WriteFile(output, message, sizeof(message) - 1, &written, NULL) || written != sizeof(message) - 1)
        ExitProcess(1);
    ExitProcess(42);
}
