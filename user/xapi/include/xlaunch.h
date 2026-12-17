#pragma once

#include "stdint.h"

#ifdef __cplusplus
extern "C" {
#endif

// Desktop policy, not a privilege grant. Necessary system components inherit
// this caller's identity; functional applications use ordinary Visitor launch.
int64_t xj380_launch_desktop_entry(char *path, char *argv[]);

enum XLaunchKind
{
    XLAUNCH_DOCUMENT = 0,
    XLAUNCH_NATIVE = 1,
    XLAUNCH_LINUX = 2,
    XLAUNCH_WINDOWS = 3 // x86-64 PE32+ application, requires the optional Wine runtime.
};
// Content probe; a negative errno is an inspection failure, never a document.
// Does not execute the target or grant it permissions. Scripts retain their entry path.
int xj380_probe_executable(const char *path);

#ifdef __cplusplus
}
#endif
