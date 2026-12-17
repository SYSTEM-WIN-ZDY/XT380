#pragma once

#define XJ380_GET_UI_LANGUAGE_SYSCALL 128956723895689214ULL
#define XJ380_GET_LOGIN_LANGUAGE_SYSCALL 128956723895689215ULL

#ifdef __cplusplus
extern "C" {
#endif

// Catalog results are process-lifetime readonly UTF-8; fallback retains its
// caller-owned lifetime. key is a stable catalog ID; unique English
// source labels are accepted for legacy bilingual callers. Missing translations
// use fallback, then zh_CN/en_US, then key. No file access or allocation occurs.
const char *xapi_Translate(int language, const char *key, const char *fallback);

// Read the authenticated display session's language without loading settings,
// requesting permissions or changing the caller's credentials. Returns 0..6.
int xapi_GetLanguage(void);

// Login-screen language only; does not publish an authenticated session or
// expose account settings. NULL/empty username reads the installation seed.
// A registered account uses its saved preference. Errors/older kernels use 0.
int xapi_GetLoginLanguage(const char *username);

#ifdef __cplusplus
}
#endif
