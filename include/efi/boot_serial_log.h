#pragma once

#include "boot_gop_probe.h"

#define BOOT_FLAG_SERIAL_LOG (1ULL << 13)
#define XJ_BOOT_SERIAL_LOG_OFFSET(boot_config, flags)                                                                   \
    (XJ_GOP_PROBE_OFFSET(boot_config) + (((flags) & BOOT_FLAG_GOP_PROBE) ? sizeof(XJ_GOP_PROBE) : 0))

// A pointer-free tail keeps the earlier boot handoff layouts usable.
typedef struct
{
    __UINT32_TYPE__ length;
    char bytes[16 * 1024];
} XJ_BOOT_SERIAL_LOG;
