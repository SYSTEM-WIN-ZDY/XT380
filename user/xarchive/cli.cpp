#include "archive.h"
#include "cli.h"
#include <xj380_i18n.h>

static int cli_language;

static const char *cli_tr(const char *key, const char *fallback)
{
    return xapi_Translate(cli_language, key, fallback);
}

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void print_usage()
{
    printf("%s", cli_tr("xarchive.cli.help", "XArchive - XJ380 ZIP / TAR archive manager\n"
           "Usage:\n"
           "  xarchive [--gui] [ARCHIVE|DIRECTORY]       Open the graphical manager\n"
           "  xarchive -c ARCHIVE.zip|ARCHIVE.tar PATH... Create an archive recursively\n"
           "  xarchive -x ARCHIVE [-C DIRECTORY]         Extract (default: current directory)\n"
           "  xarchive -l ARCHIVE                        List contents\n"
           "  xarchive -t ARCHIVE                        Verify headers and ZIP CRCs\n"
           "  xarchive --help\n"
           "Aliases: a / c / create, x / extract, l / list, t / test.\n"
           "Existing output files are never overwritten. TAR stores files without compression.\n"));
}

static bool command(const char *value, const char *short_option, const char *long_option, const char *word,
                    const char *letter)
{
    return strcmp(value, short_option) == 0 || strcmp(value, long_option) == 0 ||
           strcmp(value, word) == 0 || strcmp(value, letter) == 0;
}

int xa_command_line(int argc, char **argv)
{
    cli_language = xj380_read_language();
    if (argc == 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0))
    {
        print_usage();
        return 0;
    }
    if (argc < 3)
    {
        print_usage();
        return 2;
    }
    char error[256] = {};
    int result = -1;
    if (command(argv[1], "-l", "--list", "list", "l"))
    {
        if (argc != 3) { print_usage(); return 2; }
        XaEntry *entries = (XaEntry *)calloc(XA_MAX_ENTRIES, sizeof(XaEntry));
        if (entries == NULL)
        {
            fprintf(stderr, "%s", cli_tr("xarchive.cli.out_of_memory", "xarchive: out of memory\n"));
            return 1;
        }
        size_t count = 0;
        result = xa_list_archive(argv[2], entries, XA_MAX_ENTRIES, &count, error, sizeof(error));
        if (result == 0)
        {
            printf("%s", cli_tr("xarchive.cli.list_header", "       Size      Packed  Name\n"));
            for (size_t i = 0; i < count; ++i)
                printf("%10llu  %10llu  %c %s\n", (unsigned long long)entries[i].size,
                       (unsigned long long)entries[i].packed_size, entries[i].is_dir ? 'd' : '-', entries[i].name);
            printf(cli_tr("xarchive.cli.entry_count", "%llu entries\n"), (unsigned long long)count);
        }
        free(entries);
    }
    else if (command(argv[1], "-x", "--extract", "extract", "x"))
    {
        const char *destination = ".";
        if (argc == 5 && (strcmp(argv[3], "-C") == 0 || strcmp(argv[3], "--directory") == 0))
            destination = argv[4];
        else if (argc != 3) { print_usage(); return 2; }
        result = xa_extract_archive(argv[2], destination, error, sizeof(error));
        if (result == 0) printf(cli_tr("xarchive.cli.extracted", "Extracted %s to %s\n"), argv[2], destination);
    }
    else if (command(argv[1], "-t", "--test", "test", "t"))
    {
        if (argc != 3) { print_usage(); return 2; }
        result = xa_test_archive(argv[2], error, sizeof(error));
        if (result == 0) printf(cli_tr("xarchive.cli.archive_ok", "Archive OK: %s\n"), argv[2]);
    }
    else if (command(argv[1], "-c", "--create", "create", "c") || strcmp(argv[1], "a") == 0)
    {
        if (argc < 4) { print_usage(); return 2; }
        size_t length = strlen(argv[2]);
        int format = length >= 4 && strcasecmp(argv[2] + length - 4, ".zip") == 0 ? XA_FORMAT_ZIP :
                     length >= 4 && strcasecmp(argv[2] + length - 4, ".tar") == 0 ? XA_FORMAT_TAR : XA_FORMAT_UNKNOWN;
        if (format == XA_FORMAT_UNKNOWN)
        {
            fprintf(stderr, "%s", cli_tr("xarchive.cli.output_extension", "xarchive: output must end with .zip or .tar\n"));
            return 2;
        }
        result = xa_create_archive(argv[2], format, (const char *const *)(argv + 3), (size_t)(argc - 3),
                                   error, sizeof(error));
        if (result == 0) printf(cli_tr("xarchive.cli.created", "Created %s\n"), argv[2]);
    }
    else
    {
        print_usage();
        return 2;
    }
    if (result != 0) fprintf(stderr, "xarchive: %s\n", error[0] ? error : cli_tr("xarchive.cli.operation_failed", "archive operation failed"));
    return result == 0 ? 0 : 1;
}
