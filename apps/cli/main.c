#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#define IS_TTY(f) _isatty(_fileno(f))
#else
#include <unistd.h>
#define IS_TTY(f) isatty(fileno(f))
#endif

#include "cli.h"

#define NOSQLITE_CLI_VERSION "0.1.0"

static void usage(FILE *out) {
    fputs("usage: nosqlite [--version | --help] [database-file]\n"
          "Starts an interactive shell. Type 'help' inside for the commands.\n",
          out);
}

int main(int argc, char **argv) {
    if (argc > 2) {
        usage(stderr);
        return 2;
    }
    if (argc == 2) {
        if (strcmp(argv[1], "--version") == 0) {
            printf("nosqlite %s\n", NOSQLITE_CLI_VERSION);
            return 0;
        }
        if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
            usage(stdout);
            return 0;
        }
    }

    Cli cli;
    cli_init(&cli);

    if (argc == 2) {
        Database *db = NULL;
        int rc = db_open(argv[1], &db);
        if (rc != 0) {
            fprintf(stderr, "error: cannot open '%s' (code %d)\n", argv[1], rc);
            return 1;
        }
        cli.db = db;
    }

    int interactive = IS_TTY(stdin);
    char line[4096];
    for (;;) {
        if (interactive) {
            fputs("nosqlite> ", stdout);
            fflush(stdout);
        }
        if (fgets(line, sizeof(line), stdin) == NULL) {
            break;
        }
        if (cli_execute(&cli, line, stdout, stderr) == CLI_QUIT) {
            break;
        }
    }

    cli_close(&cli);
    return 0;
}
