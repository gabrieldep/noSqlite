#ifndef NOSQLITE_CLI_H
#define NOSQLITE_CLI_H

#include <stdio.h>

#include "api/database.h"
#include "core/document/document.h"

#define CLI_CONTINUE 0
#define CLI_QUIT 1

typedef struct Cli {
    Database *db; /* NULL until `open` succeeds */
} Cli;

void cli_init(Cli *cli);
void cli_close(Cli *cli);

/* Runs one command line. Results go to `out`, problems to `err`.
 * Returns CLI_QUIT when the user asked to exit, CLI_CONTINUE otherwise. */
int cli_execute(Cli *cli, const char *line, FILE *out, FILE *err);

/* Adds key=value (type inferred from the text) to a document builder:
 *   null | true | false | "quoted string" | <uuid> | 42 | 3000000000 | 1.5 | text
 * Returns NOSQLITE_OK or an error code. */
int cli_add_field(DocBuilder *b, const char *key, const char *text);

#endif /* NOSQLITE_CLI_H */
