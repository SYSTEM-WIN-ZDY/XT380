// Manual/QEMU probe: run under a Custom login with all seven rights, then use an
// Admin account named permadmin/password test for the account-switch stage.
#include <x3api.h>

static unsigned mask()
{
    UserPermisson p = {};
    int result = xapi_GetCurrentPermissions(&p);
    return result == 0 ? user_permission_mask(p) : 255;
}

static void log(const char *step, int result)
{
    char line[160];
    snprintf(line, sizeof(line), "PERM_PROBE %s result=%d mask=%u\n", step, result, mask());
    xapi_OutputSerial(line);
}

extern "C" int main(int, char **, char **)
{
    log("start", 0);
    char *fm[] = {(char *)"/apps/system/fmanager/fmanager.elf", NULL};
    log("launch-fmanager-a", (int)xapi_RunArgs(fm[0], fm));
    log("launch-fmanager-b", (int)xapi_RunArgs(fm[0], fm));
    char *settings[] = {(char *)"/apps/system/ctrlmenu/ctrlmenu.elf", NULL};
    log("launch-settings", (int)xapi_RunArgs(settings[0], settings));
    xapi_Sleep(2000);
    log("bad-pointer", xapi_GetCurrentPermissions((UserPermisson *)1));
    log("bad-type", xapi_LiftPermissions((UserType)99));
    log("visitor", xapi_LiftPermissions(XUT_Visitor));
    // Deny CS, approve NV/SV/SR, deny SW: expected failure mask 0x11, effective 110.
    log("individual", xapiRequestPermissions(user_permissions_from_mask(31)));
    log("login-admin", (int)xapi_UserLogin((char *)"permadmin", (char *)"test"));
    log("unavailable-sw", xapiRequestPermissions(user_permissions_from_mask(XPERM_SW)));
    log("keep-sr-add-cs", xapiRequestPermissions(user_permissions_from_mask(XPERM_CS)));
    log("custom-system", xapi_LiftPermissions(XUT_System));
    log("explicit-admin", xapi_LiftPermissions(XUT_Admin));
    for (int i = 0; i < 2; ++i)
    {
        long pid = (long)xapi_Fork();
        if (pid == 0)
        {
            xapi_LiftPermissions(XUT_Visitor);
            log(i == 0 ? "child-a" : "child-b",
                xapiRequestPermissions(user_permissions_from_mask(XPERM_CS | XPERM_NV)));
            xapi_Exit(0);
        }
        xapi_Sleep(200);
    }
    xapi_Sleep(15000);
    log("complete", 0);
    return 0;
}
