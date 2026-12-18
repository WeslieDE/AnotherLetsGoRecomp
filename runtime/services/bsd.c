// bsd:u: the game's sockets on the host's, for local wireless over the LAN (runtime/lan.h, services/ldn.c).
// Sockets open only while the game is in local wireless (ldn initialized; LARECOMP_LAN_SOCKETS=1 always, =0 never):
// elsewhere (Mystery Gift, internet) a new socket fails with ENETDOWN as before, like a console that is offline.
// The game's addresses are the local wireless network's 169.254.S.x (ldn.c): a node's goes to its real address, the
// network's broadcast to each other node, and a real source address comes back as the node's. Host sockets stay
// non-blocking; a blocking call waits in short slices (so a closing socket or a stopping thread ends it).
// Values are the console's: BSD sockaddr / flags / option numbers, Linux errno values (switchbrew Sockets_services).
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

#define NFD 128
enum { K_FREE, K_SOCK, K_EVENT };
typedef struct {
    int kind;
    uint32_t gen;
    hsock_t h;
    int type;             // 1 stream, 2 datagram
    int fam;              // the host socket's: AF_INET6 (dual-stack: IPv4 too, for typed IPv6 players) or AF_INET
    bool nonblock;
    int rcvtimeo, sndtimeo;  // ms, 0 = forever
    uint32_t bound_vip;   // the address the game bound (network order) when it is a local wireless one
    uint64_t counter;     // eventfd
    int eflags;
} Fd;
static Fd g_fd[NFD];
static pthread_mutex_t g_fdmu = PTHREAD_MUTEX_INITIALIZER;

// Linux errno values (the console's)
enum { L_EINTR = 4, L_EBADF = 9, L_EAGAIN = 11, L_EACCES = 13, L_EINVAL = 22, L_EMFILE = 24, L_ENOSYS = 38,
       L_ENOTSOCK = 88, L_EMSGSIZE = 90, L_EAFNOSUPPORT = 97, L_EADDRINUSE = 98, L_EADDRNOTAVAIL = 99,
       L_ENETDOWN = 100, L_ENETUNREACH = 101, L_ECONNABORTED = 103, L_ECONNRESET = 104, L_ENOBUFS = 105,
       L_EISCONN = 106, L_ENOTCONN = 107, L_ETIMEDOUT = 110, L_ECONNREFUSED = 111, L_EHOSTUNREACH = 113,
       L_EALREADY = 114, L_EINPROGRESS = 115 };

static int map_err(int e) {
#ifdef _WIN32
    switch (e) {
    case WSAEWOULDBLOCK: return L_EAGAIN;
    case WSAEINPROGRESS: return L_EINPROGRESS;
    case WSAEALREADY: return L_EALREADY;
    case WSAENOTSOCK: return L_ENOTSOCK;
    case WSAEMSGSIZE: return L_EMSGSIZE;
    case WSAEADDRINUSE: return L_EADDRINUSE;
    case WSAEADDRNOTAVAIL: return L_EADDRNOTAVAIL;
    case WSAENETDOWN: return L_ENETDOWN;
    case WSAENETUNREACH: return L_ENETUNREACH;
    case WSAECONNABORTED: return L_ECONNABORTED;
    case WSAECONNRESET: return L_ECONNRESET;
    case WSAENOBUFS: return L_ENOBUFS;
    case WSAEISCONN: return L_EISCONN;
    case WSAENOTCONN: return L_ENOTCONN;
    case WSAETIMEDOUT: return L_ETIMEDOUT;
    case WSAECONNREFUSED: return L_ECONNREFUSED;
    case WSAEHOSTUNREACH: return L_EHOSTUNREACH;
    case WSAEACCES: return L_EACCES;
    case WSAEBADF: return L_EBADF;
    case WSAEINTR: return L_EINTR;
    case WSAEAFNOSUPPORT: return L_EAFNOSUPPORT;
    default: return L_EINVAL;
    }
#else
    return e;  // (Linux: the same values)
#endif
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static void sleep_ms(int ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
#endif
}
static bool cancelled(void) {
    KThread *t = kernel_current_thread();
    return t && t->cancel;
}

// ------------------------------------------------------------------ the console's sockaddr_in (BSD: length, family byte)
#pragma pack(push, 1)
typedef struct { uint8_t len, family; uint16_t port; uint32_t addr; uint8_t zero[8]; } GuestAddr;
#pragma pack(pop)

static bool read_addr(IpcBuf *b, struct sockaddr_in *out) {
    if (!b || !b->addr || b->size < 8) return false;
    GuestAddr g = {0};
    memcpy(&g, (const void *)(uintptr_t)b->addr, b->size < sizeof g ? b->size : sizeof g);
    memset(out, 0, sizeof *out);
    out->sin_family = AF_INET;
    out->sin_port = g.port;
    out->sin_addr.s_addr = g.addr;
    return true;
}
static uint32_t write_addr(IpcBuf *b, const struct sockaddr_in *a) {
    GuestAddr g = {sizeof g, 2, a->sin_port, a->sin_addr.s_addr, {0}};
    if (b && b->addr && b->size) memcpy((void *)(uintptr_t)b->addr, &g, b->size < sizeof g ? b->size : sizeof g);
    return sizeof g;
}

// where the game's destination really is: n addresses (broadcast: each other node)
static int dest_map(uint32_t dst, LanAddr *real, int max) {
    uint32_t h = ntohl(dst);
    if (lan_vip_is_local_subnet(dst) && ((h & 0xff) == 0xff || (h & 0xff) == 0)) return lan_broadcast_targets(real, max);
    if (h == 0xffffffffu && lan_own_vip()) return lan_broadcast_targets(real, max);
    if (lan_vip_to_real(dst, &real[0])) return 1;
    real[0] = lan_addr_v4(dst);
    return 1;
}
// the game's (IPv4) address <-> the host socket's
static hsocklen_t host_addr(const Fd *f, const LanAddr *a, uint16_t port_be, struct sockaddr_storage *ss) {
    return lan_addr_to_sa(a, ntohs(port_be), f->fam, ss);
}
static void guest_addr(const struct sockaddr_storage *ss, struct sockaddr_in *out) {  // (real -> virtual)
    uint16_t port;
    LanAddr a = lan_addr_from_sa((const struct sockaddr *)ss, &port);
    memset(out, 0, sizeof *out);
    out->sin_family = AF_INET;
    out->sin_port = htons(port);
    out->sin_addr.s_addr = lan_real_to_vip(&a);
    uint32_t magic;
    if (out->sin_addr.s_addr == htonl(0x7f000001) && nexnet_unredirect(out->sin_port, &magic, &out->sin_port)) out->sin_addr.s_addr = magic;
}
// a Nintendo server's address (online play, services/nexnet.c) -> our own server on 127.0.0.1
static void redirect(struct sockaddr_in *a) {
    uint16_t lp;
    if (nexnet_redirect(a->sin_addr.s_addr, a->sin_port, &lp)) a->sin_addr.s_addr = htonl(0x7f000001), a->sin_port = lp;
}

// ------------------------------------------------------------------ the table
static Fd *get(int fd, int kind) {
    if (fd < 0 || fd >= NFD || g_fd[fd].kind == K_FREE) return NULL;
    if (kind && g_fd[fd].kind != kind) return NULL;
    return &g_fd[fd];
}
static int alloc_fd(int kind) {
    pthread_mutex_lock(&g_fdmu);
    for (int i = 0; i < NFD; i++)
        if (g_fd[i].kind == K_FREE) {
            uint32_t gen = g_fd[i].gen + 1;
            memset(&g_fd[i], 0, sizeof g_fd[i]);
            g_fd[i].kind = kind;
            g_fd[i].gen = gen;
            g_fd[i].h = HSOCK_BAD;
            pthread_mutex_unlock(&g_fdmu);
            return i;
        }
    pthread_mutex_unlock(&g_fdmu);
    return -1;
}
hsock_t bsd_host_socket(int fd) {  // (services/nexnet.c: ssl on a game socket)
    Fd *f = get(fd, K_SOCK);
    return f ? f->h : HSOCK_BAD;
}
static void free_fd(int fd) {
    pthread_mutex_lock(&g_fdmu);
    Fd *f = &g_fd[fd];
    if (f->kind == K_SOCK && f->h != HSOCK_BAD) {
#ifndef _WIN32
        shutdown(f->h, SHUT_RDWR);
#endif
        hsock_close(f->h);
    }
    f->kind = K_FREE;
    f->gen++;
    f->h = HSOCK_BAD;
    pthread_mutex_unlock(&g_fdmu);
}

// wait until the socket is ready (POLLIN / POLLOUT) or timeout_ms (0 forever); false: timed out, closed, cancelled
static bool wait_ready(int fd, short ev, int timeout_ms, int *err) {
    uint32_t gen = g_fd[fd].gen;
    uint64_t end = timeout_ms > 0 ? now_ms() + (uint64_t)timeout_ms : 0;
    for (;;) {
        if (g_fd[fd].gen != gen || g_fd[fd].kind != K_SOCK) { *err = L_EBADF; return false; }
        if (cancelled()) { *err = L_EINTR; return false; }
        int slice = 50;
        if (end) {
            uint64_t t = now_ms();
            if (t >= end) { *err = L_EAGAIN; return false; }
            if (end - t < (uint64_t)slice) slice = (int)(end - t);
        }
        hpollfd p = {.fd = g_fd[fd].h, .events = ev};
        int r = hpoll(&p, 1, slice);
        if (r > 0) return true;
        if (r < 0) { *err = map_err(hsock_err()); return false; }
    }
}

#define RET(v, e) do { OUT(int32_t, 0) = (int32_t)(v); OUT(int32_t, 4) = (int32_t)(e); resp_size(resp, 8); } while (0)

// ------------------------------------------------------------------ commands
static void cmd_socket(IpcReq *req, IpcResp *resp) {
    int domain = IN(int32_t, 0), type = IN(int32_t, 4) & 0xff, proto = IN(int32_t, 8);
    if (!lan_sockets_allowed()) { RET(-1, L_ENETDOWN); return; }
    if (domain != 2) { RET(-1, L_EAFNOSUPPORT); return; }
    hsock_startup();
    int st = type == 1 ? SOCK_STREAM : SOCK_DGRAM, pr = proto == 6 ? IPPROTO_TCP : proto == 17 ? IPPROTO_UDP : 0, fam = AF_INET6;
    hsock_t h = socket(AF_INET6, st, pr);
    if (h != HSOCK_BAD) {  // dual-stack (Windows' default is IPv6 only)
        int off = 0;
        if (setsockopt(h, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&off, sizeof off)) hsock_close(h), h = HSOCK_BAD;
    }
    if (h == HSOCK_BAD) h = socket(AF_INET, st, pr), fam = AF_INET;  // (no IPv6 here)
    if (h == HSOCK_BAD) { RET(-1, map_err(hsock_err())); return; }
    hsock_nonblock(h, true);
#ifdef _WIN32
    if (type != 1) {  // (an ICMP port unreachable would fail the next recvfrom with WSAECONNRESET)
        BOOL no = FALSE;
        DWORD ret;
        WSAIoctl(h, _WSAIOW(IOC_VENDOR, 12), &no, sizeof no, NULL, 0, &ret, NULL, NULL);
    }
#endif
    int fd = alloc_fd(K_SOCK);
    if (fd < 0) { hsock_close(h); RET(-1, L_EMFILE); return; }
    g_fd[fd].h = h;
    g_fd[fd].type = type == 1 ? 1 : 2;
    g_fd[fd].fam = fam;
    LOG("[bsd] socket %d: %s\n", fd, type == 1 ? "TCP" : "UDP");
    RET(fd, 0);
}

static void cmd_bind(IpcReq *req, IpcResp *resp) {
    int fd = IN(int32_t, 0);
    Fd *f = get(fd, K_SOCK);
    struct sockaddr_in a;
    if (!f) { RET(-1, L_EBADF); return; }
    if (!read_addr(in_buf(req, 0), &a)) { RET(-1, L_EINVAL); return; }
    uint32_t want = a.sin_addr.s_addr;
    uint32_t own = lan_own_vip();
    if (want && (want == own || lan_vip_is_local_subnet(want) || (ntohl(want) >> 16) == 0xa9fe || (ntohl(want) >> 16) == 0x0afa)) {
        f->bound_vip = want;
        a.sin_addr.s_addr = INADDR_ANY;
    }
    int one = 1;
    setsockopt(f->h, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
    struct sockaddr_storage ss;
    LanAddr la = lan_addr_v4(a.sin_addr.s_addr);
    if (!a.sin_addr.s_addr) memset(&la, 0, sizeof la);  // (any: IPv6's ::, which takes IPv4 too)
    hsocklen_t sl = host_addr(f, &la, a.sin_port, &ss);
    if (bind(f->h, (struct sockaddr *)&ss, sl)) {
        int e = map_err(hsock_err());
        LOG("[bsd] bind %d port %u: errno %d\n", fd, ntohs(a.sin_port), e);
        RET(-1, e);
        return;
    }
    char b[16];
    struct in_addr ia = {.s_addr = want};
    inet_ntop(AF_INET, &ia, b, sizeof b);
    LOG("[bsd] bind %d %s:%u\n", fd, b, ntohs(a.sin_port));
    RET(0, 0);
}

static void cmd_connect(IpcReq *req, IpcResp *resp) {
    int fd = IN(int32_t, 0);
    Fd *f = get(fd, K_SOCK);
    struct sockaddr_in a;
    if (!f) { RET(-1, L_EBADF); return; }
    if (!read_addr(in_buf(req, 0), &a)) { RET(-1, L_EINVAL); return; }
    redirect(&a);
    LanAddr real[8];
    dest_map(a.sin_addr.s_addr, real, 8);
    struct sockaddr_storage ss;
    hsocklen_t sl = host_addr(f, &real[0], a.sin_port, &ss);
    if (!sl) { RET(-1, L_EAFNOSUPPORT); return; }
    if (!connect(f->h, (struct sockaddr *)&ss, sl)) { RET(0, 0); return; }
    int e = hsock_err();
#ifdef _WIN32
    if (e == WSAEWOULDBLOCK) e = WSAEINPROGRESS;
#endif
    e = map_err(e);
    if (e != L_EINPROGRESS || f->nonblock || f->type != 1) { RET(-1, e); return; }
    int werr;
    if (!wait_ready(fd, POLLOUT, f->sndtimeo, &werr)) { RET(-1, werr == L_EAGAIN ? L_ETIMEDOUT : werr); return; }
    int so = 0;
    hsocklen_t ol = sizeof so;
    getsockopt(f->h, SOL_SOCKET, SO_ERROR, (char *)&so, &ol);
    if (so) RET(-1, map_err(so));
    else RET(0, 0);
}

// RecvFrom / Recv / Read
static void do_recv(IpcReq *req, IpcResp *resp, int fd, int flags, IpcBuf *data, IpcBuf *addr) {
    Fd *f = get(fd, 0);
    if (f && f->kind == K_EVENT) {  // eventfd read: the counter (8 bytes)
        for (;;) {
            pthread_mutex_lock(&g_fdmu);
            uint64_t v = f->counter;
            if (v) {
                uint64_t out = (f->eflags & 1) ? 1 : v;
                f->counter -= out;
                pthread_mutex_unlock(&g_fdmu);
                if (data && data->addr && data->size >= 8) memcpy((void *)(uintptr_t)data->addr, &out, 8);
                RET(8, 0);
                return;
            }
            pthread_mutex_unlock(&g_fdmu);
            if ((f->eflags & 4) || cancelled()) { RET(-1, L_EAGAIN); return; }
            sleep_ms(2);
        }
    }
    if (!f) {
        // (as before for a socket that couldn't be made: one zero byte - the Mystery Gift screen polls this)
        RET(1, 0);
        return;
    }
    bool nb = f->nonblock || (flags & 0x80);  // MSG_DONTWAIT
    int hflags = (flags & 2) ? MSG_PEEK : 0;
    char *p = data && data->addr ? (char *)(uintptr_t)data->addr : NULL;
    int len = data ? (int)data->size : 0;
    for (;;) {
        struct sockaddr_storage from;
        hsocklen_t fl = sizeof from;
        memset(&from, 0, sizeof from);
        int n = recvfrom(f->h, p, len, hflags, (struct sockaddr *)&from, &fl);
        int e = n < 0 ? hsock_err() : 0;
#ifdef _WIN32
        if (n < 0 && e == WSAEMSGSIZE) n = len, e = 0;  // (Linux truncates quietly)
#endif
        if (n >= 0) {
            if (addr) {
                struct sockaddr_in g;
                guest_addr(&from, &g);
                OUT(uint32_t, 8) = write_addr(addr, &g);
                resp_size(resp, 12);
            }
            RET(n, 0);
            if (addr) resp_size(resp, 12);
            return;
        }
        if (!HSOCK_WOULDBLOCK(e) || nb) { RET(-1, map_err(e)); if (addr) { OUT(uint32_t, 8) = 0; resp_size(resp, 12); } return; }
        int werr;
        if (!wait_ready(fd, POLLIN, f->rcvtimeo, &werr)) {
            RET(-1, werr);
            if (addr) { OUT(uint32_t, 8) = 0; resp_size(resp, 12); }
            return;
        }
    }
}

// SendTo / Send / Write
static void do_send(IpcReq *req, IpcResp *resp, int fd, int flags, IpcBuf *data, IpcBuf *addr) {
    Fd *f = get(fd, 0);
    const char *p = data && data->addr ? (const char *)(uintptr_t)data->addr : NULL;
    int len = data ? (int)data->size : 0;
    if (f && f->kind == K_EVENT) {
        uint64_t v = 0;
        if (p && len >= 8) memcpy(&v, p, 8);
        pthread_mutex_lock(&g_fdmu);
        f->counter += v;
        pthread_mutex_unlock(&g_fdmu);
        RET(8, 0);
        return;
    }
    if (!f) { RET(-1, L_EBADF); return; }
    struct sockaddr_in to;
    LanAddr real[8];
    int nreal = 0;
    if (addr && read_addr(addr, &to)) redirect(&to), nreal = dest_map(to.sin_addr.s_addr, real, 8);
    bool nb = f->nonblock || (flags & 0x80);
    for (;;) {
        int n, e = 0;
        if (addr && nreal == 0) {
            n = len;  // (a broadcast with nobody else in the network)
        } else if (addr) {
            n = -1;
            for (int i = 0; i < nreal; i++) {
                struct sockaddr_storage ss;
                hsocklen_t sl = host_addr(f, &real[i], to.sin_port, &ss);
                if (!sl) { e = 0; continue; }  // (an IPv6 player and no IPv6 here)
                int r = sendto(f->h, p, len, 0, (struct sockaddr *)&ss, sl);
                if (r >= 0) n = r;
                else e = hsock_err();
            }
            if (n >= 0) e = 0;
        } else {
            n = send(f->h, p, len, 0);
            if (n < 0) e = hsock_err();
        }
        if (n >= 0) { RET(n, 0); return; }
        if (!HSOCK_WOULDBLOCK(e) || nb) { RET(-1, map_err(e)); return; }
        int werr;
        if (!wait_ready(fd, POLLOUT, f->sndtimeo, &werr)) { RET(-1, werr); return; }
    }
}

static void cmd_accept(IpcReq *req, IpcResp *resp) {
    int fd = IN(int32_t, 0);
    Fd *f = get(fd, K_SOCK);
    if (!f) { RET(-1, L_EBADF); OUT(uint32_t, 8) = 0; resp_size(resp, 12); return; }
    for (;;) {
        struct sockaddr_storage from;
        hsocklen_t fl = sizeof from;
        hsock_t h = accept(f->h, (struct sockaddr *)&from, &fl);
        if (h != HSOCK_BAD) {
            hsock_nonblock(h, true);
            int nfd = alloc_fd(K_SOCK);
            if (nfd < 0) { hsock_close(h); RET(-1, L_EMFILE); return; }
            g_fd[nfd].h = h;
            g_fd[nfd].type = 1;
            g_fd[nfd].fam = f->fam;
            struct sockaddr_in g;
            guest_addr(&from, &g);
            OUT(uint32_t, 8) = write_addr(out_buf(req, 0), &g);
            RET(nfd, 0);
            resp_size(resp, 12);
            return;
        }
        int e = hsock_err(), werr;
        if (!HSOCK_WOULDBLOCK(e) || f->nonblock) { RET(-1, map_err(e)); OUT(uint32_t, 8) = 0; resp_size(resp, 12); return; }
        if (!wait_ready(fd, POLLIN, f->rcvtimeo, &werr)) { RET(-1, werr); OUT(uint32_t, 8) = 0; resp_size(resp, 12); return; }
    }
}

static void cmd_name(IpcReq *req, IpcResp *resp, bool peer) {
    int fd = IN(int32_t, 0);
    Fd *f = get(fd, K_SOCK);
    if (!f) { RET(-1, L_EBADF); OUT(uint32_t, 8) = 0; resp_size(resp, 12); return; }
    struct sockaddr_storage ss;
    hsocklen_t al = sizeof ss;
    memset(&ss, 0, sizeof ss);
    int r = peer ? getpeername(f->h, (struct sockaddr *)&ss, &al) : getsockname(f->h, (struct sockaddr *)&ss, &al);
    if (r) { RET(-1, map_err(hsock_err())); OUT(uint32_t, 8) = 0; resp_size(resp, 12); return; }
    struct sockaddr_in a;
    guest_addr(&ss, &a);  // (own address: a real IPv4 one stays, :: becomes 0.0.0.0)
    if (!peer && f->bound_vip) a.sin_addr.s_addr = f->bound_vip;
    OUT(uint32_t, 8) = write_addr(out_buf(req, 0), &a);
    RET(0, 0);
    resp_size(resp, 12);
}

// Poll(nfds, timeout ms) with the console's pollfd {fd, events, revents}
typedef struct { int32_t fd; int16_t events, revents; } GuestPoll;
enum { G_POLLIN = 1, G_POLLPRI = 2, G_POLLOUT = 4, G_POLLERR = 8, G_POLLHUP = 0x10, G_POLLNVAL = 0x20,
       G_POLLRDNORM = 0x40, G_POLLRDBAND = 0x80, G_POLLWRBAND = 0x100 };
static void cmd_poll(IpcReq *req, IpcResp *resp) {
    uint32_t n = IN(uint32_t, 0);
    int32_t timeout = IN(int32_t, 4);
    IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0);
    if (n == 0) {  // no sockets: a sleep
        for (uint64_t end0 = now_ms() + (uint64_t)(timeout > 0 ? timeout : 0); now_ms() < end0 && !cancelled();) sleep_ms(5);
        RET(0, 0);
        return;
    }
    if (!in || !in->addr || n > 64 || in->size < n * sizeof(GuestPoll)) { RET(-1, L_EINVAL); return; }
    GuestPoll gp[64];
    memcpy(gp, (const void *)(uintptr_t)in->addr, n * sizeof(GuestPoll));
    uint64_t end = timeout > 0 ? now_ms() + (uint64_t)timeout : 0;
    int ready;
    for (;;) {
        hpollfd hp[64];
        int map[64], nh = 0;
        bool events = false;
        ready = 0;
        for (uint32_t i = 0; i < n; i++) {
            gp[i].revents = 0;
            Fd *f = get(gp[i].fd, 0);
            if (gp[i].fd < 0) continue;
            if (!f) { gp[i].revents = G_POLLNVAL; ready++; continue; }
            if (f->kind == K_EVENT) {
                events = true;
                if ((gp[i].events & (G_POLLIN | G_POLLRDNORM)) && f->counter) gp[i].revents |= gp[i].events & (G_POLLIN | G_POLLRDNORM);
                if (gp[i].events & G_POLLOUT) gp[i].revents |= G_POLLOUT;
                if (gp[i].revents) ready++;
                continue;
            }
            short ev = 0;
            if (gp[i].events & (G_POLLIN | G_POLLRDNORM | G_POLLRDBAND | G_POLLPRI)) ev |= POLLIN;
            if (gp[i].events & (G_POLLOUT | G_POLLWRBAND)) ev |= POLLOUT;
            hp[nh] = (hpollfd){.fd = f->h, .events = ev};
            map[nh++] = (int)i;
        }
        int slice = ready ? 0 : events ? 2 : 20;
        if (end) {
            uint64_t t = now_ms();
            if (t >= end) slice = 0;
            else if (end - t < (uint64_t)slice) slice = (int)(end - t);
        } else if (timeout == 0) {
            slice = 0;
        }
        int r = nh ? hpoll(hp, nh, slice) : (slice ? (sleep_ms(slice), 0) : 0);
        if (r > 0)
            for (int k = 0; k < nh; k++) {
                GuestPoll *g = &gp[map[k]];
                short re = hp[k].revents;
                if (re & POLLIN) g->revents |= g->events & (G_POLLIN | G_POLLRDNORM);
                if (re & POLLOUT) g->revents |= g->events & G_POLLOUT;
                if (re & POLLERR) g->revents |= G_POLLERR;
                if (re & POLLHUP) g->revents |= G_POLLHUP;
                if (re & POLLNVAL) g->revents |= G_POLLNVAL;
                if (g->revents) ready++;
            }
        if (ready || timeout == 0 || (end && now_ms() >= end) || cancelled()) break;
    }
    if (out && out->addr) memcpy((void *)(uintptr_t)out->addr, gp, (out->size < n * sizeof(GuestPoll) ? out->size : n * sizeof(GuestPoll)));
    RET(ready, 0);
}

static int timeval_ms(IpcBuf *b) {
    if (!b || !b->addr || b->size < 16) return 0;
    int64_t tv[2];
    memcpy(tv, (const void *)(uintptr_t)b->addr, 16);
    return (int)(tv[0] * 1000 + tv[1] / 1000);
}

static void cmd_setsockopt(IpcReq *req, IpcResp *resp) {
    int fd = IN(int32_t, 0), level = IN(int32_t, 4), opt = IN(int32_t, 8);
    Fd *f = get(fd, K_SOCK);
    if (!f) { RET(-1, L_EBADF); return; }
    IpcBuf *b = in_buf(req, 0);
    int v = 0;
    if (b && b->addr && b->size >= 4) memcpy(&v, (const void *)(uintptr_t)b->addr, 4);
    int r = 0;
    if (level == 0xffff) {
        switch (opt) {
        case 0x4: r = setsockopt(f->h, SOL_SOCKET, SO_REUSEADDR, (const char *)&v, sizeof v); break;
#ifdef SO_REUSEPORT
        case 0x200: r = setsockopt(f->h, SOL_SOCKET, SO_REUSEPORT, (const char *)&v, sizeof v); break;
#endif
        case 0x20: r = setsockopt(f->h, SOL_SOCKET, SO_BROADCAST, (const char *)&v, sizeof v); break;
        case 0x8: r = setsockopt(f->h, SOL_SOCKET, SO_KEEPALIVE, (const char *)&v, sizeof v); break;
        case 0x1001: r = setsockopt(f->h, SOL_SOCKET, SO_SNDBUF, (const char *)&v, sizeof v); break;
        case 0x1002: r = setsockopt(f->h, SOL_SOCKET, SO_RCVBUF, (const char *)&v, sizeof v); break;
        case 0x1005: f->sndtimeo = timeval_ms(b); break;
        case 0x1006: f->rcvtimeo = timeval_ms(b); break;
        case 0x80: {  // SO_LINGER {onoff, linger}
            struct linger l = {0};
            if (b && b->addr && b->size >= 8) { int lv[2]; memcpy(lv, (const void *)(uintptr_t)b->addr, 8); l.l_onoff = (unsigned short)lv[0]; l.l_linger = (unsigned short)lv[1]; }
            r = setsockopt(f->h, SOL_SOCKET, SO_LINGER, (const char *)&l, sizeof l);
            break;
        }
        case 0x1100: f->nonblock = v != 0; break;  // SO_NONBLOCK (the console's)
        default: LOG("[bsd] setsockopt %d SOL_SOCKET %#x = %d (ignored)\n", fd, opt, v);
        }
    } else if (level == 6 && opt == 1) {
        r = setsockopt(f->h, IPPROTO_TCP, TCP_NODELAY, (const char *)&v, sizeof v);
    } else if (level == 0 && opt == 4) {
        r = setsockopt(f->h, IPPROTO_IP, IP_TTL, (const char *)&v, sizeof v);
        if (f->fam == AF_INET6) r = setsockopt(f->h, IPPROTO_IPV6, IPV6_UNICAST_HOPS, (const char *)&v, sizeof v) ? r : 0;
    } else {
        LOG("[bsd] setsockopt %d level %d opt %#x = %d (ignored)\n", fd, level, opt, v);
    }
    if (r) RET(-1, map_err(hsock_err()));
    else RET(0, 0);
}

static void cmd_getsockopt(IpcReq *req, IpcResp *resp) {
    int fd = IN(int32_t, 0), level = IN(int32_t, 4), opt = IN(int32_t, 8);
    Fd *f = get(fd, K_SOCK);
    if (!f) { RET(-1, L_EBADF); OUT(uint32_t, 8) = 0; resp_size(resp, 12); return; }
    int v = 0;
    if (level == 0xffff && opt == 0x1007) {  // SO_ERROR
        hsocklen_t l = sizeof v;
        getsockopt(f->h, SOL_SOCKET, SO_ERROR, (char *)&v, &l);
        v = map_err(v);
    } else if (level == 0xffff && opt == 0x1008) {  // SO_TYPE
        v = f->type;
    } else if (level == 0xffff && (opt == 0x1001 || opt == 0x1002)) {
        hsocklen_t l = sizeof v;
        getsockopt(f->h, SOL_SOCKET, opt == 0x1001 ? SO_SNDBUF : SO_RCVBUF, (char *)&v, &l);
    } else {
        LOG("[bsd] getsockopt %d level %d opt %#x (0)\n", fd, level, opt);
    }
    IpcBuf *b = out_buf(req, 0);
    if (b && b->addr && b->size >= 4) memcpy((void *)(uintptr_t)b->addr, &v, 4);
    RET(0, 0);
    OUT(uint32_t, 8) = 4;
    resp_size(resp, 12);
}

static void trace(IpcReq *req, IpcResp *resp) {  // LARECOMP_BSD_TRACE=1: every call (not the eventfd's)
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_BSD_TRACE") ? atoi(getenv("LARECOMP_BSD_TRACE")) : 0;
    if (!on) return;
    int fd = req->data_size >= 4 ? IN(int32_t, 0) : -1;
    char extra[64] = "";
    IpcBuf *a = req->cmd == 11 ? in_buf(req, 1) : req->cmd == 9 ? out_buf(req, 1) : NULL;
    struct sockaddr_in sa;
    if (a && read_addr(a, &sa)) {
        char b[16];
        inet_ntop(AF_INET, &sa.sin_addr, b, sizeof b);
        snprintf(extra, sizeof extra, " addr %s:%u", b, ntohs(sa.sin_port));
    }
    LOG("[bsd] cmd %u fd %d -> %d errno %d%s\n", req->cmd, fd, OUT(int32_t, 0), OUT(int32_t, 4), extra);
    if (req->cmd == 11 && on > 1)
        for (int i = 0; i < 4; i++)
            LOG("[bsd]   a[%d] %#llx+%llu x[%d] %#llx+%llu (na %d nx %d)\n", i, i < req->na ? (unsigned long long)req->a[i].addr : 0,
                i < req->na ? (unsigned long long)req->a[i].size : 0, i, i < req->nx ? (unsigned long long)req->x[i].addr : 0,
                i < req->nx ? (unsigned long long)req->x[i].size : 0, req->na, req->nx);
}

static void bsd_dispatch(IpcReq *req, IpcResp *resp);
SERVICE("bsd:u", bsd_u) {
    (void)s;
    bsd_dispatch(req, resp);
    if (req->cmd != 0 && req->cmd != 1) trace(req, resp);
}

static void bsd_dispatch(IpcReq *req, IpcResp *resp) {
    int fd = req->data_size >= 4 ? IN(int32_t, 0) : -1;
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // RegisterClient
    case 1: break;                                            // StartMonitoring
    case 2: case 3: cmd_socket(req, resp); break;             // Socket / SocketExempt
    case 6: cmd_poll(req, resp); break;
    case 8: do_recv(req, resp, fd, IN(int32_t, 4), out_buf(req, 0), NULL); break;           // Recv
    case 9: do_recv(req, resp, fd, IN(int32_t, 4), out_buf(req, 0), out_buf(req, 1)); break; // RecvFrom
    case 10: do_send(req, resp, fd, IN(int32_t, 4), in_buf(req, 0), NULL); break;           // Send
    case 11: do_send(req, resp, fd, IN(int32_t, 4), in_buf(req, 0), in_buf(req, 1)); break; // SendTo
    case 12: cmd_accept(req, resp); break;
    case 13: cmd_bind(req, resp); break;
    case 14: cmd_connect(req, resp); break;
    case 15: cmd_name(req, resp, true); break;
    case 16: cmd_name(req, resp, false); break;
    case 17: cmd_getsockopt(req, resp); break;
    case 18: {  // Listen
        Fd *f = get(fd, K_SOCK);
        if (!f) RET(-1, L_EBADF);
        else if (listen(f->h, IN(int32_t, 4))) RET(-1, map_err(hsock_err()));
        else RET(0, 0);
        break;
    }
    case 20: {  // Fcntl(fd, cmd, arg): F_GETFL 3 / F_SETFL 4, O_NONBLOCK 0x800
        Fd *f = get(fd, 0);
        int c = IN(int32_t, 4), arg = IN(int32_t, 8);
        if (!f) RET(-1, L_EBADF);
        else if (c == 3) RET(f->nonblock ? 0x800 : 0, 0);
        else if (c == 4) { f->nonblock = (arg & 0x800) != 0; RET(0, 0); }
        else RET(0, 0);
        break;
    }
    case 21: cmd_setsockopt(req, resp); break;
    case 22: {  // Shutdown(fd, how)
        Fd *f = get(fd, K_SOCK);
        if (!f) RET(-1, L_EBADF);
        else { shutdown(f->h, IN(int32_t, 4)); RET(0, 0); }
        break;
    }
    case 23:  // ShutdownAllSockets
        for (int i = 0; i < NFD; i++)
            if (g_fd[i].kind == K_SOCK) shutdown(g_fd[i].h, IN(int32_t, 0));
        RET(0, 0);
        break;
    case 24: do_send(req, resp, fd, 0, in_buf(req, 0), NULL); break;   // Write
    case 25: do_recv(req, resp, fd, 0, out_buf(req, 0), NULL); break;  // Read
    case 26:  // Close
        if (!get(fd, 0)) { RET(-1, L_EBADF); break; }
        free_fd(fd);
        LOG("[bsd] close %d\n", fd);
        RET(0, 0);
        break;
    case 31: {  // EventFd(initval, flags)
        int e = alloc_fd(K_EVENT);
        if (e < 0) { RET(-1, L_EMFILE); break; }
        g_fd[e].counter = IN(uint64_t, 0);
        g_fd[e].eflags = IN(int32_t, 8);
        LOG("[bsd] eventfd %d (flags %x)\n", e, g_fd[e].eflags);
        RET(e, 0);
        break;
    }
    default:
        LOG("[bsd] bsd:u cmd %u not implemented (in %u bytes)\n", req->cmd, req->data_size);
        RET(-1, L_ENOSYS);
    }
}

RT_ON_RESET(bsd_reset) {
    for (int i = 0; i < NFD; i++)
        if (g_fd[i].kind != K_FREE) free_fd(i);
}
