#ifndef NOSQLITE_SERVER_H
#define NOSQLITE_SERVER_H

/*
 * nosqlited: a TCP server speaking the MongoDB wire protocol on top of an
 * Environment (data directory). One thread per connection; every command
 * that touches data runs under the environment's global lock.
 *
 * There is no authentication: the default bind address is 127.0.0.1 and a
 * warning is logged for any other address.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../core/util/buf.h"

typedef struct ServerConfig {
    const char *bind;     /* comma-separated numeric addresses, default "127.0.0.1" */
    int port;             /* default 27017; 0 picks a free port */
    const char *data_dir; /* default "./data" */
    bool log_wire;        /* hex dump of every message */
    bool log_commands;    /* one line per command */
    const char *capture_dir; /* save requests/replies as .hex fixtures */
    int max_connections;  /* default 1000 */
    int idle_timeout_s;   /* close connections idle this long; 0 = never */
    int message_timeout_s; /* a started message must arrive within this time (default 30) */
    int max_cursors;      /* default 10000 */
    int cursor_timeout_s; /* idle cursors are closed after this (default 600) */
    const char *version;  /* advertised server version, default "6.0.0" */
    int max_wire_version; /* default 17 (MongoDB 6.0) */
    bool no_listen;       /* tests and the fuzzer: no sockets, server_handle_message only */
    int argc;             /* for getCmdLineOpts */
    char **argv;
} ServerConfig;

typedef struct Server Server;
typedef struct Connection Connection;

void server_config_defaults(ServerConfig *cfg);

/* Maps "4.4", "5.0", "6.0", "7.0", "8.0" to wire versions. 0 if unknown. */
int server_wire_version_for(const char *version);

/* Opens the data directory (locking it) and the listening sockets. */
int server_create(const ServerConfig *cfg, Server **out, char *errbuf, size_t errlen);

/* Accepts connections until server_stop(). */
int server_run(Server *srv);

/* Async-signal-safe: asks server_run to return. */
void server_stop(Server *srv);

/* Waits for the connections, flushes and closes the databases. */
void server_destroy(Server *srv);

int server_port(const Server *srv);

/* Processes one whole message as if it came from `conn` (NULL = a test
 * connection). The reply bytes are left in `reply` (empty when the client
 * set moreToCome). Returns NOSQLITE_OK, or an error when the message is
 * malformed and the connection must be closed. */
int server_handle_message(Server *srv, Connection *conn, const uint8_t *msg, size_t len, Buf *reply);

/* A connection object for server_handle_message without a socket. */
Connection *server_test_connection(Server *srv);
void server_test_connection_free(Connection *conn);

#endif /* NOSQLITE_SERVER_H */
