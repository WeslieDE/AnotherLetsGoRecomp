// Host sockets, the same on Linux and Windows (Winsock): runtime/services/ldn.c and bsd.c.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lan.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
typedef SOCKET hsock_t;
#define HSOCK_BAD INVALID_SOCKET
#define hsock_close closesocket
typedef int hsocklen_t;
static inline int hsock_err(void) { return WSAGetLastError(); }
static inline bool hsock_nonblock(hsock_t s, bool on) { u_long v = on; return ioctlsocket(s, FIONBIO, &v) == 0; }
static inline void hsock_startup(void) {
    static int done;
    if (!done) { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); done = 1; }
}
#define HSOCK_WOULDBLOCK(e) ((e) == WSAEWOULDBLOCK)
#define hpoll WSAPoll
typedef WSAPOLLFD hpollfd;
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int hsock_t;
#define HSOCK_BAD (-1)
#define hsock_close close
typedef socklen_t hsocklen_t;
static inline int hsock_err(void) { return errno; }
static inline bool hsock_nonblock(hsock_t s, bool on) {
    int f = fcntl(s, F_GETFL, 0);
    return f >= 0 && fcntl(s, F_SETFL, on ? f | O_NONBLOCK : f & ~O_NONBLOCK) == 0;
}
static inline void hsock_startup(void) {}
#define HSOCK_WOULDBLOCK(e) ((e) == EAGAIN || (e) == EWOULDBLOCK)
#define hpoll poll
typedef struct pollfd hpollfd;
#endif

// Private (RFC 1918), CGNAT (100.64/10, Tailscale and co.) and link-local addresses; network byte order
static inline bool net_is_private(uint32_t a_be) {
    uint32_t a = ntohl(a_be);
    return (a >> 24) == 10 || (a >> 20) == 0xac1 || (a >> 16) == 0xc0a8 || (a & 0xffc00000u) == 0x64400000u ||
           (a >> 16) == 0xa9fe;
}

// A LanAddr as a host sockaddr for a socket of family fam (an AF_INET socket takes IPv4 addresses only, an AF_INET6
// one both: dual-stack, IPv4 as ::ffff:a.b.c.d). port: host order. Returns its length, 0 when it can't.
static inline hsocklen_t lan_addr_to_sa(const LanAddr *a, uint16_t port, int fam, struct sockaddr_storage *ss) {
    memset(ss, 0, sizeof *ss);
    if (fam == AF_INET6) {
        struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)ss;
        s6->sin6_family = AF_INET6;
        s6->sin6_port = htons(port);
        memcpy(&s6->sin6_addr, a->b, 16);
        s6->sin6_scope_id = a->scope;
        return sizeof *s6;
    }
    if (!lan_addr_is_v4(a)) return 0;
    struct sockaddr_in *s4 = (struct sockaddr_in *)ss;
    s4->sin_family = AF_INET;
    s4->sin_port = htons(port);
    s4->sin_addr.s_addr = lan_addr_get_v4(a);
    return sizeof *s4;
}
static inline LanAddr lan_addr_from_sa(const struct sockaddr *sa, uint16_t *port) {  // (port: host order)
    LanAddr a;
    memset(&a, 0, sizeof a);
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)sa;
        a = lan_addr_v4(s4->sin_addr.s_addr);
        if (port) *port = ntohs(s4->sin_port);
    } else if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)sa;
        memcpy(a.b, &s6->sin6_addr, 16);
        a.scope = lan_addr_is_v4(&a) ? 0 : s6->sin6_scope_id;
        if (port) *port = ntohs(s6->sin6_port);
    } else if (port) {
        *port = 0;
    }
    return a;
}
// "a.b.c.d", or the IPv6 address (with "%zone" when it has one); b: 64 bytes
static inline const char *lan_addr_str(const LanAddr *a, char *b) {
    if (lan_addr_is_v4(a)) {
        struct in_addr v = {.s_addr = lan_addr_get_v4(a)};
        inet_ntop(AF_INET, &v, b, 16);
        return b;
    }
    struct in6_addr v;
    memcpy(&v, a->b, 16);
    if (!inet_ntop(AF_INET6, &v, b, 48)) strcpy(b, "?");
    if (a->scope) snprintf(b + strlen(b), 64 - strlen(b), "%%%u", (unsigned)a->scope);
    return b;
}
// A typed address or host name -> its address (IPv4 preferred for a name). Blocks (DNS). "[v6]" is taken too.
static inline bool lan_addr_resolve(const char *text, LanAddr *out) {
    char t[80];
    size_t n = strlen(text);
    if (n >= sizeof t) return false;
    if (text[0] == '[' && n > 2 && text[n - 1] == ']') memcpy(t, text + 1, n - 2), t[n - 2] = 0;
    else memcpy(t, text, n + 1);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hsock_startup();
    if (getaddrinfo(t, NULL, &hints, &res) || !res) return false;
    const struct addrinfo *pick = NULL;
    for (const struct addrinfo *r = res; r; r = r->ai_next)
        if (r->ai_family == AF_INET) { pick = r; break; }
    if (!pick)
        for (const struct addrinfo *r = res; r; r = r->ai_next)
            if (r->ai_family == AF_INET6) { pick = r; break; }
    if (pick) *out = lan_addr_from_sa(pick->ai_addr, NULL);
    freeaddrinfo(res);
    return pick != NULL && lan_addr_set(out);
}
