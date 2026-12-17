#include "x3api.h"
#include "xi18n.h"

static const char *tr(const char *key)
{
    return xapi_Translate(xapi_GetLanguage(), key, 0);
}

int main(int argc, char *argv[], char *envp[])
{
    (void)argc;
    (void)argv;
    (void)envp;

    xapi_Output(tr("ccompat_demo.title"));
    xapi_PrintLine(tr("ccompat_demo.description"));
    xapi_Printf(tr("ccompat_demo.ticks"), (unsigned long long)xapi_GetTime());

    UserInfo user_info;
    xapi_GetCurrentUser(&user_info);
    xapi_Printf(tr("ccompat_demo.user"), user_info.name);

    xapi_EndLine();
    xapi_PrintLine(tr("ccompat_demo.exit"));
    xapi_Getch();
    return 0;
}
