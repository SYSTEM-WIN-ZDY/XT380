#include <x3api.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>

static const char *self = "/apps/environment/probe.elf";

static bool same(const char *name, const char *expected)
{
    const char *value = getenv(name);
    return value && !strcmp(value, expected);
}

static bool wait_child(int64_t pid)
{
    int status = -1;
    return pid > 0 && waitpid((int)pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int record(const char *label, bool ok)
{
    char packed[2048], token[64] = {};
    int64_t length = xapi_GetEnvironment(packed, sizeof(packed), 0);
    for (char *p = packed; length > 0 && p < packed + length && *p; p += strlen(p) + 1)
        if (!strncmp(p, "ENV_TEST_RUN_ID=", 16)) snprintf(token, sizeof(token), "%s", p + 16);
    char line[256];
    snprintf(line, sizeof(line), "ENVIRONMENT_PROBE %s %s RUN=%s\n", ok ? "PASS" : "FAIL", label, token);
    int file = open("/apps/environment/results", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (file >= 0)
    {
        write(file, line, strlen(line));
        fsync(file);
        close(file);
    }
    xapi_OutputSerial(line);
    return ok ? 0 : 1;
}

extern "C" int main(int argc, char **argv, char **envp)
{
    record("entered", true);
    const char *mode = argc > 1 ? argv[1] : "main";
    if (!strcmp(mode, "empty")) return record(mode, envp && !envp[0] && environ == envp);
    if (!strcmp(mode, "explicit"))
        return record(mode, same("TOKEN", "from-parent") && argc == 3 && !strcmp(argv[2], "two words"));
    if (!strcmp(mode, "legacy")) return record(mode, same("BOTH", "account") && !getenv("TOKEN"));
    if (!strcmp(mode, "script"))
        return record(argc > 2 ? argv[2] : mode, same("BOTH", "account") && same("TOKEN", "from-shell"));
    bool ok = same("BOTH", "account") && same("SYSTEM_ONLY", "yes") && same("TOKEN", "from-shell");
    if (!strcmp(mode, "epf")) return record("main-epf", ok);
    if (!strcmp(mode, "old")) return record("main-legacy-elf", ok);
    ok = ok && envp && environ == envp;
    int64_t capacity = xapi_GetEnvironment(NULL, 0, 0);
    char *packed = capacity > 0 ? (char *)malloc((size_t)capacity) : NULL;
    int64_t bytes = packed ? xapi_GetEnvironment(packed, (uint64_t)capacity, 0) : -1;
    bool default_found = false;
    for (char *p = packed; bytes > 0 && p < packed + bytes && *p; p += strlen(p) + 1)
        if (!strcmp(p, "BOTH=account")) default_found = true;
    free(packed);
    ok = ok && default_found && setenv("TOKEN", "from-parent", 1) == 0;
    char *explicit_args[] = {(char *)self, (char *)"explicit", (char *)"two words", NULL};
    ok = wait_child((int64_t)xapi_RunEnv((char *)self, explicit_args, environ)) && ok;
    char *empty_args[] = {(char *)self, (char *)"empty", NULL};
    char *empty[] = {NULL};
    ok = wait_child((int64_t)xapi_RunEnv((char *)self, empty_args, empty)) && ok;
    char *legacy_args[] = {(char *)self, (char *)"legacy", NULL};
    ok = wait_child((int64_t)xapi_RunArgs((char *)self, legacy_args)) && ok;
    return record("main-elf", ok);
}
