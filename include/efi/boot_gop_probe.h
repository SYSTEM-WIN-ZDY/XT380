#pragma once

#define BOOT_FLAG_GOP_PROBE (1ULL << 12)
#define XJ_GOP_PROBE_VERSION 1
#define XJ_GOP_PROBE_MODES 64
#define XJ_GOP_PROBE_EDIDS 4
#define XJ_GOP_PROBE_EDID_BYTES 256
#define XJ_GOP_PROBE_OFFSET(boot_config) (__builtin_offsetof(boot_config, acpi_rsdp) + sizeof(__UINT64_TYPE__))

typedef struct
{
    __UINT64_TYPE__ framebuffer, bytes;
    __UINT32_TYPE__ index, width, height, stride, format;
} XJ_GOP_PROBE_STATE;

typedef struct
{
    __UINT64_TYPE__ query_status, set_status;
    __UINT32_TYPE__ width, height, stride, format, set_attempted;
} XJ_GOP_PROBE_MODE;

typedef struct
{
    __UINT32_TYPE__ handle, bytes, captured, selected_gop;
    unsigned char data[XJ_GOP_PROBE_EDID_BYTES];
} XJ_GOP_PROBE_EDID;

typedef struct
{
    __UINT64_TYPE__ status, handles;
    __UINT32_TYPE__ captured;
    XJ_GOP_PROBE_EDID edids[XJ_GOP_PROBE_EDIDS];
} XJ_GOP_PROBE_EDID_LIST;

// UEFI and kernel share this pointer-free tail. The legacy prefix is unchanged.
typedef struct
{
    __UINT32_TYPE__ version, max_modes, captured_modes;
    __UINT32_TYPE__ requested_width, requested_height, set_attempts, last_set_index;
    __UINT64_TYPE__ last_set_status;
    XJ_GOP_PROBE_STATE entry, before_set, handoff;
    XJ_GOP_PROBE_MODE modes[XJ_GOP_PROBE_MODES];
    XJ_GOP_PROBE_EDID_LIST active, discovered;
} XJ_GOP_PROBE;
