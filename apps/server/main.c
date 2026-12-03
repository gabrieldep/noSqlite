/*
 * nosqlited: noSqlite as a server speaking the MongoDB wire protocol, for
 * MongoDB Compass, mongosh and the official drivers.
 */
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "server/server.h"

#define NOSQLITED_VERSION "0.3.0"

static Server *volatile g_server = NULL;

static void on_signal(int sig) {
    (void)sig;
    server_stop(g_server); /* only sets a flag */
}

static void usage(FILE *out) {
    fputs("usage: nosqlited [options]\n"
          "\n"
          "Serves the databases of a data directory over the MongoDB wire protocol.\n"
          "There is no authentication: keep the default bind address (127.0.0.1)\n"
          "unless the network is trusted.\n"
          "\n"
          "options:\n"
          "  --port <n>              TCP port (default 27017; 0 picks a free port)\n"
          "  --bind <ip[,ip...]>     numeric addresses to listen on (default 127.0.0.1;\n"
          "                          alias --bind_ip; --bind_ip_all = 0.0.0.0,::)\n"
          "  --data <dir>            data directory, one <db>.nosqlite file per database\n"
          "                          (default ./data; alias --dbpath)\n"
          "  --server-version <v>    MongoDB version to report: 4.4, 5.0, 6.0 (default),\n"
          "                          7.0 or 8.0\n"
          "  --max-connections <n>   default 1000\n"
          "  --idle-timeout <s>      close connections idle for s seconds (default 0 = never)\n"
          "  --cursor-timeout <s>    close cursors unused for s seconds (default 600)\n"
          "  --max-cursors <n>       open cursors allowed at once (default 10000)\n"
          "  --log-commands          log every command and its result\n"
          "  --log-wire              hex dump of every message\n"
          "  --capture <dir>         save requests and replies as .hex fixtures\n"
          "  --version, --help\n",
          out);
}

static bool parse_int(const char *s, long min, long max, int *out) {
    if (s == NULL || *s == '\0') {
        return false;
    }
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || *end != '\0' || v < min || v > max) {
        return false;
    }
    *out = (int)v;
    return true;
}

int main(int argc, char **argv) {
    static char version[32];
    ServerConfig cfg;
    server_config_defaults(&cfg);
    cfg.argc = argc;
    cfg.argv = argv;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        char name[64];
        const char *value = NULL;
        const char *eq = strncmp(arg, "--", 2) == 0 ? strchr(arg, '=') : NULL;
        size_t n = eq != NULL ? (size_t)(eq - arg) : strlen(arg);
        if (n >= sizeof(name)) {
            fprintf(stderr, "nosqlited: unknown option '%s' (see --help)\n", arg);
            return 2;
        }
        memcpy(name, arg, n);
        name[n] = '\0';
        if (eq != NULL) {
            value = eq + 1;
        }
        bool takes_value = strcmp(name, "--port") == 0 || strcmp(name, "--bind") == 0 ||
                           strcmp(name, "--bind_ip") == 0 || strcmp(name, "--data") == 0 ||
                           strcmp(name, "--dbpath") == 0 || strcmp(name, "--capture") == 0 ||
                           strcmp(name, "--max-connections") == 0 || strcmp(name, "--idle-timeout") == 0 ||
                           strcmp(name, "--cursor-timeout") == 0 || strcmp(name, "--max-cursors") == 0 ||
                           strcmp(name, "--server-version") == 0;
        if (takes_value && value == NULL) {
            if (i + 1 >= argc) {
                fprintf(stderr, "nosqlited: %s needs a value\n", name);
                return 2;
            }
            value = argv[++i];
        }
        bool ok = true;
        if (strcmp(name, "--help") == 0 || strcmp(name, "-h") == 0) {
            usage(stdout);
            return 0;
        } else if (strcmp(name, "--version") == 0) {
            printf("nosqlited %s (reports MongoDB %s, wire version %d)\n", NOSQLITED_VERSION, cfg.version,
                   cfg.max_wire_version);
            return 0;
        } else if (strcmp(name, "--port") == 0) {
            ok = parse_int(value, 0, 65535, &cfg.port);
        } else if (strcmp(name, "--bind") == 0 || strcmp(name, "--bind_ip") == 0) {
            cfg.bind = value;
        } else if (strcmp(name, "--bind_ip_all") == 0) {
            cfg.bind = "0.0.0.0,::";
        } else if (strcmp(name, "--data") == 0 || strcmp(name, "--dbpath") == 0) {
            cfg.data_dir = value;
        } else if (strcmp(name, "--capture") == 0) {
            cfg.capture_dir = value;
        } else if (strcmp(name, "--max-connections") == 0) {
            ok = parse_int(value, 1, 1000000, &cfg.max_connections);
        } else if (strcmp(name, "--idle-timeout") == 0) {
            ok = parse_int(value, 0, INT_MAX / 1000, &cfg.idle_timeout_s);
        } else if (strcmp(name, "--cursor-timeout") == 0) {
            ok = parse_int(value, 0, INT_MAX / 1000, &cfg.cursor_timeout_s);
        } else if (strcmp(name, "--max-cursors") == 0) {
            ok = parse_int(value, 1, 10000000, &cfg.max_cursors);
        } else if (strcmp(name, "--server-version") == 0) {
            int wire = server_wire_version_for(value);
            if (wire == 0) {
                fprintf(stderr, "nosqlited: unsupported --server-version '%s' (4.4, 5.0, 6.0, 7.0 or 8.0)\n", value);
                return 2;
            }
            /* "7.0" -> "7.0.0" */
            int dots = 0;
            for (const char *p = value; *p; p++) {
                dots += *p == '.';
            }
            snprintf(version, sizeof(version), dots >= 2 ? "%s" : "%s.0", value);
            cfg.version = version;
            cfg.max_wire_version = wire;
        } else if (strcmp(name, "--log-commands") == 0) {
            cfg.log_commands = true;
        } else if (strcmp(name, "--log-wire") == 0) {
            cfg.log_wire = true;
        } else {
            fprintf(stderr, "nosqlited: unknown option '%s' (see --help)\n", arg);
            return 2;
        }
        if (!ok) {
            fprintf(stderr, "nosqlited: invalid value '%s' for %s\n", value, name);
            return 2;
        }
    }

    char err[512];
    Server *srv = NULL;
    if (server_create(&cfg, &srv, err, sizeof(err)) != 0) {
        fprintf(stderr, "nosqlited: %s\n", err);
        return 1;
    }
    g_server = srv;
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
#ifdef SIGBREAK
    signal(SIGBREAK, on_signal);
#endif
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif
    server_run(srv);
    g_server = NULL;
    server_destroy(srv);
    return 0;
}
