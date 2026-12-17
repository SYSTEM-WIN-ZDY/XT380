#include "include/xi18n.h"
#include "../../include/user/i18n.h"

extern "C" const char *xapi_Translate(int language, const char *key, const char *fallback)
{
    return xj380_translate(language, key, fallback);
}
