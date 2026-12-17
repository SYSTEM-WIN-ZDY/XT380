// Test-only observation of actual example lookups. Forward every request to the
// production XAPI and retain its returned pointer and fallback behavior.
#include <x3api.h>
#include <xi18n.h>
#include <fcntl.h>
#include <unistd.h>

extern "C" const char *__real_xapi_Translate(int, const char *, const char *);

extern "C" const char *__wrap_xapi_Translate(int language, const char *key, const char *fallback)
{
    const char *text = __real_xapi_Translate(language, key, fallback);
    static bool observed;
    if (!observed && key && !strcmp(key, I18N_EXAMPLE_KEY))
    {
        observed = true;
        int current = xapi_GetLanguage();
        int fd = open("i18n-lookup.log", O_CREAT | O_TRUNC | O_WRONLY, 0600);
        if (fd >= 0)
        {
            char heading[192];
            int length = snprintf(heading, sizeof(heading), "%s\n%d\n%s\n",
                                  language == current ? "PASS" : "FAIL", language, key);
            write(fd, heading, length);
            if (text) write(fd, text, strlen(text));
            fsync(fd);
            close(fd);
        }
    }
    return text;
}
