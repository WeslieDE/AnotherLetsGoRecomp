// The internet side the game sees in online play (g_settings.online, runtime/online.c): nsd:u (host names), sfdnsres
// (DNS) and ssl (TLS). Nintendo's servers are replaced by our own, inside this process (runtime/nex.c):
// - sfdnsres answers every *.nintendo.net name with an address of 127.250.0.0/24 (one per name), all else with
//   "not found" (the game reaches nothing else);
// - runtime/services/bsd.c sends what the game sends there to our local server instead (nexnet_redirect: a real
//   socket on 127.0.0.1 and the server's port), so polling / reading / writing those sockets works as for any other;
// - ssl does no TLS: its connections read and write the game's plain bytes on that socket (no certificate needed,
//   nothing leaves the computer).
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../ipc.h"
#include "../lan.h"
#include "../net_compat.h"
#include "../nex.h"
#include "../settings.h"

#ifndef _WIN32
#include <sys/time.h>
#endif

// ------------------------------------------------------------------ the names
#define MAGIC_NET 0x7ffa0000u  // 127.250.0.0/24 (host order)
static struct {
    pthread_mutex_t mu;
    char name[32][96];
    int n;
} D = {.mu = PTHREAD_MUTEX_INITIALIZER};

static bool ends_with(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcasecmp(s + a - b, suf);
}
static uint32_t magic_for(const char *host) {  // (host order) 0: not one of ours
    if (!ends_with(host, ".nintendo.net") && !ends_with(host, ".nintendo.com")) return 0;
    pthread_mutex_lock(&D.mu);
    int i = 0;
    while (i < D.n && strcasecmp(D.name[i], host)) i++;
    if (i == D.n && D.n < 32) snprintf(D.name[D.n++], sizeof D.name[0], "%s", host);
    pthread_mutex_unlock(&D.mu);
    if (i >= 32) i = 31;
    return MAGIC_NET | (uint32_t)(i + 1);
}
static const char *name_of(uint32_t ip) {  // (host order)
    int i = (int)(ip & 0xff) - 1;
    return (ip & 0xffffff00u) == MAGIC_NET && i >= 0 && i < D.n ? D.name[i] : NULL;
}

bool nexnet_redirect(uint32_t dst_be, uint16_t port_be, uint16_t *local_port_be) {
    uint32_t ip = ntohl(dst_be);
    if ((ip & 0xffffff00u) != MAGIC_NET) return false;
    const char *h = name_of(ip);
    uint16_t lp = h ? nex_local_port(h, ntohs(port_be)) : 0;
    if (!lp) LOG("[nexnet] nothing at %s:%u\n", h ? h : "?", ntohs(port_be));
    *local_port_be = htons(lp ? lp : 9);  // (9, discard: refused)
    return true;
}
bool nexnet_unredirect(uint16_t local_port_be, uint32_t *dst_be, uint16_t *port_be) {
    char host[96];
    uint16_t port;
    if (!nex_local_owner(ntohs(local_port_be), host, sizeof host, &port)) return false;
    *dst_be = htonl(magic_for(host));
    *port_be = htons(port);
    return true;
}

// ------------------------------------------------------------------ nsd:u
SERVICE("nsd:u", nsd_u) {
    (void)s;
    switch (req->cmd) {
    case 20: case 21: {  // Resolve / ResolveEx: "%" in a server name -> the environment ("lp1")
        IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0);
        char src[256] = "", dst[256];
        if (in && in->addr) snprintf(src, sizeof src, "%.*s", (int)(in->size < sizeof src ? in->size : sizeof src - 1),
                                     (const char *)(uintptr_t)in->addr);
        size_t k = 0;
        for (const char *p = src; *p && k + 4 < sizeof dst; p++)
            if (*p == '%') memcpy(dst + k, "lp1", 3), k += 3;
            else dst[k++] = *p;
        dst[k] = 0;
        if (out && out->addr) {
            memset((void *)(uintptr_t)out->addr, 0, out->size);
            memcpy((void *)(uintptr_t)out->addr, dst, k + 1 < out->size ? k + 1 : out->size);
        }
        LOG("[nexnet] nsd resolve %s -> %s\n", src, dst);
        if (req->cmd == 21) OUT(uint32_t, 0) = 0, resp_size(resp, 4);
        break;
    }
    default: LOG("[nexnet] nsd:u cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}

// ------------------------------------------------------------------ sfdnsres
// The serialized addrinfo list: per entry, big-endian u32 magic 0xBEEFCAFE, flags, family, socktype, protocol,
// addrlen, then the address {u8 4, u8 AF_INET, port and address byte-swapped, 8 zero}, the canonical name (NUL); the
// list ends with a u32 0.
static uint32_t put_addrinfo(uint8_t *b, size_t cap, uint32_t ip, int socktype, int proto, uint16_t port) {
    if (cap < 24 + 16 + 1 + 4) return 0;
    uint32_t h[6] = {0xBEEFCAFE, 0, 2, (uint32_t)socktype, (uint32_t)proto, 16};
    for (int i = 0; i < 6; i++) b[i * 4] = (uint8_t)(h[i] >> 24), b[i * 4 + 1] = (uint8_t)(h[i] >> 16), b[i * 4 + 2] = (uint8_t)(h[i] >> 8), b[i * 4 + 3] = (uint8_t)h[i];
    uint8_t *sa = b + 24;
    memset(sa, 0, 16);
    sa[0] = 4, sa[1] = 2;  // address length, AF_INET
    sa[2] = (uint8_t)port, sa[3] = (uint8_t)(port >> 8);  // (port and address byte-swapped: the game swaps them back)
    sa[4] = (uint8_t)ip, sa[5] = (uint8_t)(ip >> 8), sa[6] = (uint8_t)(ip >> 16), sa[7] = (uint8_t)(ip >> 24);
    b[40] = 0;                       // no canonical name
    memset(b + 41, 0, 4);            // the end
    return 45;
}
SERVICE("sfdnsres", sfdnsres) {
    (void)s;
    switch (req->cmd) {
    case 6: case 12: {  // GetAddrInfoRequest(WithOptions)(node, service, hints) -> the list
        IpcBuf *nb = in_buf(req, 0), *sb = in_buf(req, 1), *out = out_buf(req, 0);
        char node[256] = "", serv[32] = "";
        if (nb && nb->addr) snprintf(node, sizeof node, "%.*s", (int)(nb->size < sizeof node ? nb->size : sizeof node - 1), (const char *)(uintptr_t)nb->addr);
        if (sb && sb->addr) snprintf(serv, sizeof serv, "%.*s", (int)(sb->size < sizeof serv ? sb->size : sizeof serv - 1), (const char *)(uintptr_t)sb->addr);
        uint32_t ip = g_settings.online ? magic_for(node) : 0, size = 0;
        int gai = 0;
        if (ip && out && out->addr) size = put_addrinfo((uint8_t *)(uintptr_t)out->addr, out->size, ip, 0, 0, (uint16_t)atoi(serv));
        if (!size) gai = 8;  // EAI_NONAME (the console's)
        LOG("[nexnet] getaddrinfo %s:%s -> %s\n", node, serv, size ? "ours" : "not found");
        if (req->cmd == 6) OUT(int32_t, 0) = gai, OUT(int32_t, 4) = 0, OUT(uint32_t, 8) = size;
        else OUT(uint32_t, 0) = size, OUT(int32_t, 4) = gai, OUT(int32_t, 8) = 0;
        resp_size(resp, 12);
        break;
    }
    case 2: case 10: {  // GetHostByNameRequest(WithOptions)(name) -> hostent: name, aliases, type, length, addresses (big-endian)
        IpcBuf *nb = in_buf(req, 0), *out = out_buf(req, 0);
        char node[256] = "";
        if (nb && nb->addr) snprintf(node, sizeof node, "%.*s", (int)(nb->size < sizeof node ? nb->size : sizeof node - 1), (const char *)(uintptr_t)nb->addr);
        uint32_t ip = g_settings.online ? magic_for(node) : 0, size = 0;
        size_t nl = strlen(node) + 1;
        if (ip && out && out->addr && out->size >= nl + 16) {
            uint8_t *b = (uint8_t *)(uintptr_t)out->addr;
            memcpy(b, node, nl);
            uint8_t t[16] = {0, 0, 0, 0, 0, 2, 0, 4, 0, 0, 0, 1,
                             (uint8_t)ip, (uint8_t)(ip >> 8), (uint8_t)(ip >> 16), (uint8_t)(ip >> 24)};  // (as Ryujinx)
            memcpy(b + nl, t, 16);
            size = (uint32_t)(nl + 16);
        }
        LOG("[nexnet] gethostbyname %s -> %s\n", node, size ? "ours" : "not found");
        int herr = size ? 0 : 1;  // HOST_NOT_FOUND
        if (req->cmd == 2) OUT(int32_t, 0) = herr, OUT(int32_t, 4) = 0, OUT(uint32_t, 8) = size;
        else OUT(uint32_t, 0) = size, OUT(int32_t, 4) = herr, OUT(int32_t, 8) = 0;
        resp_size(resp, 12);
        break;
    }
    default: {
        IpcBuf *nb = in_buf(req, 0);
        LOG("[nexnet] sfdnsres cmd %u (ok) %.*s\n", req->cmd, nb && nb->addr ? (int)(nb->size < 200 ? nb->size : 200) : 0,
            nb && nb->addr ? (const char *)(uintptr_t)nb->addr : "");
        resp_size(resp, 0x10);
    }
    }
}

// ------------------------------------------------------------------ ssl: no TLS, the plain bytes on the socket
typedef struct {
    int fd;          // the game's bsd socket
    int io_mode;     // 1 blocking, 2 non-blocking
    char host[96];
} SslConn;

#define R_SSL_WOULD_BLOCK MAKE_RESULT(123, 204)
#define R_SSL_CLOSED MAKE_RESULT(123, 205)

static bool cancelled(void) {
    KThread *t = kernel_current_thread();
    return t && t->cancel;
}

static void ssl_connection(Service *s, IpcReq *req, IpcResp *resp) {
    SslConn *c = (SslConn *)s->state;
    switch (req->cmd) {
    case 0: c->fd = IN(int32_t, 0); OUT(int32_t, 0) = c->fd; resp_size(resp, 4); break;  // SetSocketDescriptor
    case 1: {  // SetHostName
        IpcBuf *b = in_buf(req, 0);
        if (b && b->addr) snprintf(c->host, sizeof c->host, "%.*s", (int)(b->size < sizeof c->host ? b->size : sizeof c->host - 1), (const char *)(uintptr_t)b->addr);
        break;
    }
    case 3: c->io_mode = (int)IN(uint32_t, 0); break;                    // SetIoMode
    case 4: OUT(int32_t, 0) = c->fd; resp_size(resp, 4); break;         // GetSocketDescriptor
    case 5: {                                                            // GetHostName
        IpcBuf *b = out_buf(req, 0);
        size_t n = strlen(c->host) + 1;
        if (b && b->addr) memcpy((void *)(uintptr_t)b->addr, c->host, n < b->size ? n : b->size);
        OUT(uint32_t, 0) = (uint32_t)n;
        resp_size(resp, 4);
        break;
    }
    case 7: OUT(uint32_t, 0) = (uint32_t)c->io_mode; resp_size(resp, 4); break;  // GetIoMode
    case 8: LOG("[nexnet] ssl handshake with %s (plain)\n", c->host); break;        // DoHandshake
    case 9: OUT(uint32_t, 0) = 0, OUT(uint32_t, 4) = 0; resp_size(resp, 8); break;  // DoHandshakeGetServerCert
    case 10: case 13: {  // Read / Peek
        IpcBuf *b = out_buf(req, 0);
        hsock_t h = bsd_host_socket(c->fd);
        if (h == HSOCK_BAD || !b || !b->addr) { resp->result = R_SSL_CLOSED; break; }
        for (;;) {
            int n = recv(h, (char *)(uintptr_t)b->addr, (int)b->size, req->cmd == 13 ? MSG_PEEK : 0);
            if (n > 0) { OUT(uint32_t, 0) = (uint32_t)n; resp_size(resp, 4); break; }
            if (n == 0) { resp->result = R_SSL_CLOSED; break; }
            if (!HSOCK_WOULDBLOCK(hsock_err())) { resp->result = R_SSL_CLOSED; break; }
            if (c->io_mode == 2 || cancelled()) { resp->result = R_SSL_WOULD_BLOCK; break; }
            hpollfd pf = {.fd = h, .events = POLLIN};
            hpoll(&pf, 1, 50);
        }
        break;
    }
    case 11: {  // Write
        IpcBuf *b = in_buf(req, 0);
        hsock_t h = bsd_host_socket(c->fd);
        if (h == HSOCK_BAD || !b) { resp->result = R_SSL_CLOSED; break; }
        size_t done = 0;
        while (done < b->size) {
            int n = send(h, (const char *)(uintptr_t)b->addr + done, (int)(b->size - done), 0);
            if (n > 0) { done += (size_t)n; continue; }
            if (n < 0 && HSOCK_WOULDBLOCK(hsock_err()) && !cancelled()) {
                hpollfd pf = {.fd = h, .events = POLLOUT};
                hpoll(&pf, 1, 50);
                continue;
            }
            break;
        }
        if (!done && b->size) resp->result = R_SSL_CLOSED;
        OUT(uint32_t, 0) = (uint32_t)done;
        resp_size(resp, 4);
        break;
    }
    case 12: {  // Pending: bytes ready
        hsock_t h = bsd_host_socket(c->fd);
        int n = 0;
#ifdef _WIN32
        u_long v = 0;
        if (h != HSOCK_BAD && !ioctlsocket(h, FIONREAD, &v)) n = (int)v;
#else
        if (h != HSOCK_BAD) ioctl(h, FIONREAD, &n);
#endif
        OUT(int32_t, 0) = n;
        resp_size(resp, 4);
        break;
    }
    case 14: {  // Poll(events, timeout ms) -> events
        uint32_t ev = IN(uint32_t, 0), ms = IN(uint32_t, 4), out = 0;
        hsock_t h = bsd_host_socket(c->fd);
        uint64_t end = (uint64_t)ms;
        for (uint64_t waited = 0; h != HSOCK_BAD;) {
            hpollfd pf = {.fd = h, .events = (short)(((ev & 1) ? POLLIN : 0) | ((ev & 4) ? POLLOUT : 0))};
            int step = 50;
            if (hpoll(&pf, 1, step) > 0) {
                if (pf.revents & POLLIN) out |= 1;
                if (pf.revents & POLLOUT) out |= 4;
                if (pf.revents & (POLLERR | POLLHUP)) out |= 8;
            }
            waited += (uint64_t)step;
            if (out || waited >= end || cancelled()) break;
        }
        OUT(uint32_t, 0) = out;
        resp_size(resp, 4);
        break;
    }
    case 2: case 6: case 15: case 17: case 18: case 19: case 20: case 21: case 22: case 23: case 24:
        memset(resp->data, 0, 8);
        resp_size(resp, 8);
        break;
    default: LOG("[nexnet] ISslConnection cmd %u (ok)\n", req->cmd); resp_size(resp, 0x10);
    }
}
static void ssl_conn_closed(Service *s) { free(s->state); }

static void ssl_context(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 2: {  // CreateConnection
        SslConn *c = calloc(1, sizeof *c);
        c->fd = -1, c->io_mode = 1;
        Service *n = service_new("ISslConnection", ssl_connection, c);
        n->on_close = ssl_conn_closed;
        ipc_return_object(resp, n);
        break;
    }
    case 4: case 5: case 8: OUT(uint64_t, 0) = 1; resp_size(resp, 8); break;  // Import*Pki / RegisterInternalPki: an id
    default: memset(resp->data, 0, 0x10); resp_size(resp, 0x10);
    }
}

SERVICE("ssl", ssl) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("ISslContext", ssl_context, NULL));  // CreateContext
    else if (req->cmd != 5) LOG("[ssl] cmd %u (ok)\n", req->cmd);                              // (5: SetInterfaceVersion)
}

// The game's own IPv4 address in online play (nifm GetCurrentIpAddress, network order): a made-up 10.250.x.y
// (lan_online_vip); the other players' games get theirs, services/bsd.c maps them to the real addresses (ldn.c).
uint32_t nexnet_own_ip(void) { return lan_online_vip(lan_self_id()); }
