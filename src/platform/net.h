#ifndef NOSQLITE_NET_H
#define NOSQLITE_NET_H

/*
 * Portable TCP sockets (POSIX and Winsock), IPv4 and IPv6. Blocking sockets
 * with explicit timeouts. Return values: NOSQLITE_OK or a NOSQLITE_ERR_*
 * code, unless documented otherwise.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef intptr_t PlatSocket;
#define PLAT_INVALID_SOCKET ((PlatSocket)-1)

/* Winsock start-up; a no-op elsewhere. Safe to call more than once. */
int plat_net_init(void);

/* Listens on a numeric address ("127.0.0.1", "::1", "0.0.0.0"). Port 0
 * picks a free port, returned in *bound_port. */
int plat_listen(const char *ip, int port, PlatSocket *out, int *bound_port);

/* Waits up to timeout_ms for a connection on any of the listeners.
 * Returns 1 with *out set, 0 on timeout, -1 on error. The peer address
 * ("ip:port") goes to `peer`. */
int plat_accept_any(const PlatSocket *listeners, int n, int timeout_ms, PlatSocket *out, char *peer,
                    size_t peer_len);

int plat_connect(const char *ip, int port, PlatSocket *out);

/* 1 when data (or EOF) is available, 0 on timeout, -1 on error.
 * timeout_ms < 0 waits forever. */
int plat_wait_readable(PlatSocket s, int timeout_ms);

/* Reads exactly len bytes, each wait bounded by timeout_ms. Returns 1 on
 * success, 0 if the peer closed the connection, -1 on error or timeout. */
int plat_recv_all(PlatSocket s, void *buf, size_t len, int timeout_ms);

int plat_send_all(PlatSocket s, const void *buf, size_t len);

/* Stops both directions so a thread blocked in recv wakes up. */
void plat_socket_shutdown(PlatSocket s);
void plat_socket_close(PlatSocket s);

/* "ip:port" of the local end. */
int plat_socket_local_name(PlatSocket s, char *out, size_t len);

bool plat_ip_is_loopback(const char *ip);
bool plat_ip_is_valid(const char *ip);

/* Host name of this machine (best effort, "localhost" on failure). */
void plat_hostname(char *out, size_t len);

#endif /* NOSQLITE_NET_H */
