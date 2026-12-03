#ifndef NOSQLITE_CLI_H
#define NOSQLITE_CLI_H

#include <stdio.h>

#include "api/env.h"

#define CLI_CONTINUE 0
#define CLI_QUIT 1

/*
 * Interactive shell. It works on a data directory (one .nosqlite file per
 * database) with a current database selected by `use`, like the mongo shell.
 * Opening a single file (`nosqlite path/loja.nosqlite`) uses its directory
 * as the data directory and selects that database.
 */
typedef struct Cli {
    Env *env;          /* NULL until a directory or file is opened */
    char db_name[64];  /* current database */
} Cli;

void cli_init(Cli *cli);
void cli_close(Cli *cli);

/* Opens a data directory (created when missing). */
int cli_open_dir(Cli *cli, const char *dir, FILE *err);
/* Opens one database file right away (taking its lock). The name must end
 * with .nosqlite. */
int cli_open_file(Cli *cli, const char *path, FILE *err);

/* Runs one command line. Results go to `out`, problems to `err`.
 * Returns CLI_QUIT when the user asked to exit, CLI_CONTINUE otherwise. */
int cli_execute(Cli *cli, const char *line, FILE *out, FILE *err);

#endif /* NOSQLITE_CLI_H */
