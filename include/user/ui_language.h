#pragma once

#include <stdint.h>

// Trusted display-session preference. Reads are bounded, allocation-free and
// perform no filesystem access; before authentication they return zh_CN.
int ui_language_snapshot();

// Product pre-login query; username is copied from the caller's address space.
uint64_t do_xapi_GetLoginLanguage(uint64_t username);
