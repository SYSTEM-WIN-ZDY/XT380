/* SPDX-License-Identifier: Apache-2.0 */
/* Record the source of a private context's single VirGL copy command. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int virgl_renderer_submit_cmd(void *buffer, int context, int dwords)
{
    static int (*submit)(void *, int, int);
    static FILE *trace;
    if (!submit)
    {
        submit = (int (*)(void *, int, int))dlsym(RTLD_NEXT, "virgl_renderer_submit_cmd");
        if (!submit) abort();
    }
    if (context != 1 || (dwords != 14 && dwords != 22))
        return submit(buffer, context, dwords);

    const uint32_t *words = buffer;
    uint32_t source, destination;
    if (dwords == 14 && words[0] == (17u | (13u << 16)))
    {
        destination = words[1];
        source = words[6];
    }
    else if (dwords == 22 && words[0] == (16u | (21u << 16)))
    {
        destination = words[4];
        source = words[13];
    }
    else
        return submit(buffer, context, dwords);

    const char *name = getenv("XJ380_CAPTURE_PACKET_TRACE");
    if (!name) return submit(buffer, context, dwords);
    if (!trace)
    {
        trace = fopen(name, "wx");
        if (!trace) abort();
    }
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now)) abort();
    int result = submit(buffer, context, dwords);
    fprintf(trace, "%" PRIu64 " %u %u %d %d\n",
            (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec,
            source, destination, dwords * 4, result);
    return result;
}
