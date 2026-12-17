#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "environment_api.inc"
#include "environment_format.inc"
#include "command_parse.inc"

static const char *find_value(const EnvironmentTable &table, const char *name)
{
    size_t length = strlen(name);
    for (size_t i = 0; i < table.count; ++i)
        if (!strncmp(table.values[i], name, length) && table.values[i][length] == '=')
            return table.values[i] + length + 1;
    return nullptr;
}

static std::map<std::string, std::string> variables;
static const char *variable(const char *name)
{
    auto found = variables.find(name);
    return found == variables.end() ? nullptr : found->second.c_str();
}

static bool exists(const char *path, void *context)
{
    auto &files = *static_cast<std::vector<std::string> *>(context);
    for (const auto &file : files) if (file == path) return true;
    return false;
}

int main()
{
    EnvironmentTable table = {};
    size_t line = 0;
    const char system[] = "\xef\xbb\xbf# comment\r\nPATH=/bin:/apps/demo\r\n"
                          "SAME=system\nEMPTY=\nSPACES=\" a b \"\nEQUAL=a=b=c\n"
                          "LITERAL='$(touch /tmp/should-not-exist)'\nHASH=abc#def # comment\n";
    assert(!environment_parse(&table, system, sizeof(system) - 1, &line));
    assert(!line && table.count == 7 && table.values[table.count] == nullptr);
    assert(!strcmp(find_value(table, "SPACES"), " a b "));
    assert(!strcmp(find_value(table, "HASH"), "abc#def"));
    assert(!strcmp(find_value(table, "EQUAL"), "a=b=c"));
    assert(!strcmp(find_value(table, "LITERAL"), "$(touch /tmp/should-not-exist)"));
    const char account[] = "export SAME=account\nPATH='/user/bin:/bin'\nSAME=last\nEMPTY=''\n";
    assert(!environment_parse(&table, account, sizeof(account) - 1, &line));
    assert(table.count == 7 && !strcmp(find_value(table, "SAME"), "last"));
    assert(!strcmp(find_value(table, "PATH"), "/user/bin:/bin"));
    assert(!strcmp(find_value(table, "EMPTY"), ""));
    size_t count = 0;
    char **copy = environment_clone(table.values, &count);
    assert(copy && count == table.count && copy[count] == nullptr);
    assert(!environment_set(&table, "SAME=new"));
    assert(!strcmp(copy[1], "SAME=last")); // Copies survive source replacement.
    environment_free(copy);
    for (const char *bad : {"NO_EQUALS", "1NAME=value", "NAME='unterminated", "NAME=tail\\"})
    {
        EnvironmentTable invalid = {};
        assert(environment_parse(&invalid, bad, strlen(bad), &line) == -EINVAL && line == 1);
        environment_free(invalid.values);
    }
    const char embedded[] = "A=a\0B=b\n";
    EnvironmentTable invalid = {};
    assert(environment_parse(&invalid, embedded, sizeof(embedded) - 1, &line) == -EINVAL);
    environment_free(invalid.values);
    std::string too_long = "BIG=" + std::string(ENVIRONMENT_ENTRY_MAX, 'x');
    assert(environment_set(&table, too_long.c_str()) == -E2BIG);
    environment_free(table.values);
    table = {};
    for (size_t i = 0; i < ENVIRONMENT_COUNT_MAX; ++i)
        assert(!environment_set(&table, ("N" + std::to_string(i) + "=value").c_str()));
    assert(environment_set(&table, "ONE_MORE=value") == -E2BIG);
    environment_free(table.values);
    environment_free(nullptr);
    copy = environment_clone(nullptr, &count);
    assert(copy && !copy[0] && !count);
    environment_free(copy);

    variables["NAME"] = "with spaces";
    char storage[256], *words[16];
    assert(shell_parse_words("demo \"$NAME\" '${NAME}' escaped\\ value '' prefix${NAME}suffix", storage,
                             sizeof(storage), words, 16, variable));
    assert(!strcmp(words[0], "demo") && !strcmp(words[1], "with spaces"));
    assert(!strcmp(words[2], "${NAME}") && !strcmp(words[3], "escaped value"));
    assert(!strcmp(words[4], "") && !strcmp(words[5], "prefixwith spacessuffix") && !words[6]);
    assert(!shell_parse_words("demo 'open", storage, sizeof(storage), words, 16, variable));
    assert(!shell_parse_words("demo ${NAME", storage, sizeof(storage), words, 16, variable));
    assert(!shell_parse_words("a b c d", storage, sizeof(storage), words, 3, variable));
    variables["BIG"] = std::string(300, 'x');
    assert(!shell_parse_words("$BIG", storage, sizeof(storage), words, 16, variable));

    std::vector<std::string> files = {"/first/demo.epf", "/second/demo.elf", "/first/exact",
        "/first/exact.elf", "/scripts/build.sh", "/work/local.elf", "/work/tools/run.epf"};
    char path[512];
    assert(shell_resolve_command("demo", "/first:/second", "/work", path, sizeof(path), exists, &files));
    assert(!strcmp(path, "/first/demo.epf")); // Directory order precedes suffix preference.
    assert(shell_resolve_command("exact", "/first", "/work", path, sizeof(path), exists, &files));
    assert(!strcmp(path, "/first/exact"));
    assert(shell_resolve_command("demo.elf", "/first:/second", "/work", path, sizeof(path), exists, &files));
    assert(!strcmp(path, "/second/demo.elf"));
    assert(shell_resolve_command("build", "/missing:/scripts", "/work", path, sizeof(path), exists, &files));
    assert(!strcmp(path, "/scripts/build.sh"));
    assert(shell_resolve_command("local", ":/missing", "/work", path, sizeof(path), exists, &files));
    assert(!strcmp(path, "/work/local.elf"));
    assert(shell_resolve_command("run", "tools", "/work", path, sizeof(path), exists, &files));
    assert(!strcmp(path, "/work/tools/run.epf"));
    assert(shell_resolve_command("/first/exact", "/second", "/work", path, sizeof(path), exists, &files));
    assert(!shell_resolve_command("missing", "/first:/second", "/work", path, sizeof(path), exists, &files));
    assert(!shell_resolve_command("demo", "/first", "/work", path, 4, exists, &files));
    return 0;
}
