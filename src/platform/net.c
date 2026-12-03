#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600 /* inet_ntop, inet_pton, WSAPoll */
#endif
#else
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#endif

#include "net.h"

#include <stdio.h>
#include <string.h>

#include "../errors/storage_error.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET RawSocket;
#define RAW(s) ((SOCKET)(s))
#define CLOSE_SOCKET closesocket
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
typedef int RawSocket;
#define RAW(s) ((int)(s))
#define CLOSE_SOCKET close
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

int plat_net_init(void) {
#ifdef _WIN32
    static int started = 0;
    if (!started) {
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            return NOSQLITE_ERR_IO;
        }
        started = 1;
    }
#endif
    return NOSQLITE_OK;
}

static void format_address(const struct sockaddr *sa, socklen_t len, char *out, size_t out_len) {
    char host[64] = "?", serv[16] = "0";
    getnameinfo(sa, len, host, sizeof(host), serv, sizeof(serv), NI_NUMERICHOST | NI_NUMERICSERV);
    if (sa->sa_family == AF_INET6) {
        snprintf(out, out_len, "[%s]:%s", host, serv);
    } else {
        snprintf(out, out_len, "%s:%s", host, serv);
    }
}

int plat_listen(const char *ip, int port, PlatSocket *out, int *bound_port) {
    *out = PLAT_INVALID_SOCKET;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST | AI_PASSIVE;
    char port_text[16];
    snprintf(port_text, sizeof(port_text), "%d", port);
    if (getaddrinfo(ip, port_text, &hints, &res) != 0 || res == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    RawSocket s = socket(res->ai_family, SOCK_STREAM, IPPROTO_TCP);
#ifdef _WIN32
    if (s == INVALID_SOCKET) {
#else
    if (s < 0) {
#endif
        freeaddrinfo(res);
        return NOSQLITE_ERR_IO;
    }
    int one = 1;
#ifdef _WIN32
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof(one));
#else
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif
    if (res->ai_family == AF_INET6) {
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&one, sizeof(one));
    }
    int rc = NOSQLITE_OK;
    if (bind(s, res->ai_addr, (socklen_t)res->ai_addrlen) != 0 || listen(s, 128) != 0) {
        rc = NOSQLITE_ERR_PERMISSION_DENIED; /* usually "address already in use" */
    }
    freeaddrinfo(res);
    if (rc != NOSQLITE_OK) {
        CLOSE_SOCKET(s);
        return rc;
    }
    if (bound_port != NULL) {
        struct sockaddr_storage ss;
        socklen_t len = sizeof(ss);
        *bound_port = port;
        if (getsockname(s, (struct sockaddr *)&ss, &len) == 0) {
            *bound_port = ss.ss_family == AF_INET6 ? ntohs(((struct sockaddr_in6 *)&ss)->sin6_port)
                                                   : ntohs(((struct sockaddr_in *)&ss)->sin_port);
        }
    }
    *out = (PlatSocket)s;
    return NOSQLITE_OK;
}

static int wait_any(const PlatSocket *socks, int n, int timeout_ms, int *ready) {
#ifdef _WIN32
    fd_set set;
    FD_ZERO(&set);
    for (int i = 0; i < n; i++) {
        FD_SET(RAW(socks[i]), &set);
    }
    struct timeval tv, *ptv = NULL;
    if (timeout_ms >= 0) {
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        ptv = &tv;
    }
    int r = select(0, &set, NULL, NULL, ptv);
    if (r <= 0) {
        return r == 0 ? 0 : -1;
    }
    for (int i = 0; i < n; i++) {
        if (FD_ISSET(RAW(socks[i]), &set)) {
            *ready = i;
            return 1;
        }
    }
    return 0;
#else
    struct pollfd fds[16];
    if (n > 16) {
        n = 16;
    }
    for (int i = 0; i < n; i++) {
        fds[i].fd = RAW(socks[i]);
        fds[i].events = POLLIN;
        fds[i].revents = 0;
    }
    int r;
    do {
        r = poll(fds, (nfds_t)n, timeout_ms);
    } while (r < 0 && errno == EINTR);
    if (r <= 0) {
        return r == 0 ? 0 : -1;
    }
    for (int i = 0; i < n; i++) {
        if (fds[i].revents != 0) {
            *ready = i;
            return 1;
        }
    }
    return 0;
#endif
}

int plat_accept_any(const PlatSocket *listeners, int n, int timeout_ms, PlatSocket *out, char *peer,
                    size_t peer_len) {
    int ready = -1;
    int r = wait_any(listeners, n, timeout_ms, &ready);
    if (r <= 0) {
        return r;
    }
    struct sockaddr_storage ss;
    socklen_t len = sizeof(ss);
    RawSocket c = accept(RAW(listeners[ready]), (struct sockaddr *)&ss, &len);
#ifdef _WIN32
    if (c == INVALID_SOCKET) {
#else
    if (c < 0) {
#endif
        return 0; /* the client went away before we got it */
    }
    int one = 1;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    if (peer != NULL && peer_len > 0) {
        format_address((struct sockaddr *)&ss, len, peer, peer_len);
    }
    *out = (PlatSocket)c;
    return 1;
}

int plat_connect(const char *ip, int port, PlatSocket *out) {
    *out = PLAT_INVALID_SOCKET;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST;
    char port_text[16];
    snprintf(port_text, sizeof(port_text), "%d", port);
    if (getaddrinfo(ip, port_text, &hints, &res) != 0 || res == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    RawSocket s = socket(res->ai_family, SOCK_STREAM, IPPROTO_TCP);
#ifdef _WIN32
    bool bad = s == INVALID_SOCKET;
#else
    bool bad = s < 0;
#endif
    if (bad || connect(s, res->ai_addr, (socklen_t)res->ai_addrlen) != 0) {
        if (!bad) {
            CLOSE_SOCKET(s);
        }
        freeaddrinfo(res);
        return NOSQLITE_ERR_IO;
    }
    freeaddrinfo(res);
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    *out = (PlatSocket)s;
    return NOSQLITE_OK;
}

int plat_wait_readable(PlatSocket s, int timeout_ms) {
    int ready;
    return wait_any(&s, 1, timeout_ms, &ready);
}

int plat_recv_all(PlatSocket s, void *buf, size_t len, int timeout_ms) {
    char *p = buf;
    size_t got = 0;
    while (got < len) {
        int w = plat_wait_readable(s, timeout_ms);
        if (w <= 0) {
            return -1;
        }
        size_t want = len - got;
        if (want > 1u << 30) {
            want = 1u << 30;
        }
#ifdef _WIN32
        int n = recv(RAW(s), p + got, (int)want, 0);
#else
        ssize_t n = recv(RAW(s), p + got, want, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
#endif
        if (n == 0) {
            return 0;
        }
        if (n < 0) {
            return -1;
        }
        got += (size_t)n;
    }
    return 1;
}

int plat_send_all(PlatSocket s, const void *buf, size_t len) {
    const char *p = buf;
    size_t sent = 0;
    while (sent < len) {
        size_t want = len - sent;
        if (want > 1u << 30) {
            want = 1u << 30;
        }
#ifdef _WIN32
        int n = send(RAW(s), p + sent, (int)want, 0);
#else
        ssize_t n = send(RAW(s), p + sent, want, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) {
            continue;
        }
#endif
        if (n <= 0) {
            return NOSQLITE_ERR_IO;
        }
        sent += (size_t)n;
    }
    return NOSQLITE_OK;
}

void plat_socket_shutdown(PlatSocket s) {
    if (s != PLAT_INVALID_SOCKET) {
#ifdef _WIN32
        shutdown(RAW(s), SD_BOTH);
#else
        shutdown(RAW(s), SHUT_RDWR);
#endif
    }
}

void plat_socket_close(PlatSocket s) {
    if (s != PLAT_INVALID_SOCKET) {
        CLOSE_SOCKET(RAW(s));
    }
}

int plat_socket_local_name(PlatSocket s, char *out, size_t len) {
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    if (getsockname(RAW(s), (struct sockaddr *)&ss, &sl) != 0) {
        return NOSQLITE_ERR_IO;
    }
    format_address((struct sockaddr *)&ss, sl, out, len);
    return NOSQLITE_OK;
}

bool plat_ip_is_valid(const char *ip) {
    unsigned char buf[16];
    return ip != NULL && (inet_pton(AF_INET, ip, buf) == 1 || inet_pton(AF_INET6, ip, buf) == 1);
}

bool plat_ip_is_loopback(const char *ip) {
    if (ip == NULL) {
        return false;
    }
    return strncmp(ip, "127.", 4) == 0 || strcmp(ip, "::1") == 0 || strcmp(ip, "localhost") == 0;
}

void plat_hostname(char *out, size_t len) {
    if (gethostname(out, (int)len) != 0) {
        snprintf(out, len, "localhost");
    }
    out[len - 1] = '\0';
}
