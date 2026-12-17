#pragma once

#include <sys/types.h>
#include <stdint.h>

// Read returns bytes consumed, 0 at EOF, or -1 on error. Write must consume the
// complete supplied buffer and return 0, or return -1. Callbacks may use files,
// pipes or a CRC-only sink; the codec never allocates in proportion to file size.
typedef ssize_t (*XaReadFn)(void *context, void *buffer, size_t capacity);
typedef int (*XaWriteFn)(void *context, const void *buffer, size_t size);

int xa_deflate_compress_stream(XaReadFn read, void *read_context, XaWriteFn write, void *write_context,
                              uint64_t *input_size, uint64_t *output_size);
int xa_deflate_decompress_stream(XaReadFn read, void *read_context, uint64_t input_size,
                                XaWriteFn write, void *write_context, uint64_t output_size);
