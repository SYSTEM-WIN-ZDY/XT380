// SPDX-License-Identifier: Apache-2.0
#pragma once
// No hosted pthread/TLS dependency. Initialized before PSA or TLS first use.
typedef struct mbedtls_threading_mutex_t
{
    int locked;
    int valid;
} mbedtls_threading_mutex_t;
