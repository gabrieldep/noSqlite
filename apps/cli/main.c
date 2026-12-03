#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#define IS_TTY(f) _isatty(_fileno(f))
#else
#include <unistd.h>
#define IS_TTY(f) isatty(fileno(f))
#endif

#include "cli.h"
#include "core/util/buf.h"
#include "errors/storage_error.h"

#define NOSQLITE_CLI_VERSION "0.2.0"

static void usage(FILE *out) {
    fputs("usage: nosqlite [--version | --help] [--data <dir> | <dir> | <file.nosqlite>]\n"
          "Starts an interactive shell on a data directory (one .nosqlite file per database).\n"
          "With a .nosqlite file, its directory is used and that database is selected.\n"
          "Without arguments the current directory is used. Type 'help' inside for the commands.\n",
          out);
}

/* Reads one line of any length (without the newline). Returns false at EOF. */
static bool read_line(FILE *in, Buf *line) {
    buf_clear(line);
    char chunk[4096];
    bool got = false;
    while (fgets(chunk, sizeof(chunk), in) != NULL) {
        got = true;
        size_t n = strlen(chunk);
        bool end = n > 0 && chunk[n - 1] == '\n';
        if (end) {
            n--;
            if (n > 0 && chunk[n - 1] == '\r') {
                n--;
            }
        }
        buf_append(line, chunk, n);
        if (end) {
            break;
        }
    }
    return got && buf_cstr(line) != NULL;
}

int main(int argc, char **argv) {
    const char *target = NULL;
    bool is_dir = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0) {
            printf("nosqlite %s\n", NOSQLITE_CLI_VERSION);
            return 0;
        }
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        }
        if (strcmp(argv[i], "--data") == 0 && i + 1 < argc && target == NULL) {
            target = argv[++i];
            is_dir = true;
        } else if (argv[i][0] != '-' && target == NULL) {
            target = argv[i];
        } else {
            usage(stderr);
            return 2;
        }
    }

    Cli cli;
    cli_init(&cli);
    int rc;
    if (target == NULL) {
        rc = cli_open_dir(&cli, ".", stderr);
    } else if (!is_dir && strlen(target) > strlen(NOSQLITE_FILE_EXTENSION) &&
               strcmp(target + strlen(target) - strlen(NOSQLITE_FILE_EXTENSION), NOSQLITE_FILE_EXTENSION) == 0) {
        rc = cli_open_file(&cli, target, stderr);
    } else {
        rc = cli_open_dir(&cli, target, stderr);
    }
    if (rc != NOSQLITE_OK) {
        return 1;
    }

    int interactive = IS_TTY(stdin);
    Buf line;
    buf_init(&line);
    for (;;) {
        if (interactive) {
            printf("%s> ", cli.db_name);
            fflush(stdout);
        }
        if (!read_line(stdin, &line)) {
            break;
        }
        if (cli_execute(&cli, (const char *)line.data, stdout, stderr) == CLI_QUIT) {
            break;
        }
        fflush(stdout);
    }
    buf_free(&line);
    cli_close(&cli);
    return 0;
}
