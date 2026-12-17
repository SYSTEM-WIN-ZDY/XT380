#pragma once

#include "stdint.h"

// Product-owned ABI; keep identical to user/xapi/include/xmount.h.
#define XAPI_QUERY_MOUNT_INFO 7505
#define XAPI_ENUM_MOUNT_POINTS 7509
#define XMOUNT_CAPACITY_VALID 1U
#define XMOUNT_READ_ONLY      2U
#define XMOUNT_PATH_MAX       1024U
#define XMOUNT_MAX_POINTS     256U

// Enumerate actual mounted directories, including /. Arguments are an array
// of XMountPoint and its capacity (1..XMOUNT_MAX_POINTS). Returns the number
// of accessible points copied, or a negative errno; never a truncated list.
typedef struct XMountPoint
{
    char path[XMOUNT_PATH_MAX];
} XMountPoint;

// Query one actual mountpoint. Ordinary directories return -ENODEV.
// name is the mount directory's display name, not an on-disk volume label.
// Capacity is absent when the backend cannot provide real filesystem usage.
typedef struct XMountInfo
{
    uint64_t total_bytes, free_bytes, available_bytes;
    uint32_t flags, reserved;
    char name[256];
    char filesystem[32];
} XMountInfo;

#ifdef __cplusplus
static_assert(sizeof(XMountInfo) == 320, "XMountInfo ABI");
static_assert(sizeof(XMountPoint) == 1024, "XMountPoint ABI");
#endif
