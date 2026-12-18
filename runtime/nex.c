// Online play's game server, inside this process: what the game's NEX library (NintendoSDK-NEX 4.5) expects of
// Nintendo's game server for Let's Go (server id 0x250F8F00), so its "faraway player" mode runs without Nintendo.
// - The game reaches it through services/nexnet.c (names -> 127.250.0.x, ssl without TLS) and services/bsd.c (those
//   addresses -> 127.0.0.1:our port): a WebSocket (subprotocol "NEX") carrying PRUDP "Lite" packets, in them RMC calls.
// - Login: any user; the Kerberos ticket is made up here (the client decrypts it with the key we hand out).
// - Matchmaking: players found online (runtime/online.c, WebTorrent trackers, IPv6), the game's own Pia data goes
//   straight between the players.
// Protocol notes: kinnay's NintendoClients wiki (PRUDP, RMC, Authentication/Secure/Matchmake Extension protocols).
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hle.h"
#include "lan.h"
#include "net_compat.h"
#include "nex.h"
#include "settings.h"
#include "ws.h"

#define ACCESS_KEY "38ee5943"
#define PID_RENDEZVOUS 257049437023956657ull
#define NEX_SERVER_BUILD "AnotherLetsGoRecomp NEX 4.5.0"

// ------------------------------------------------------------------ MD5, HMAC-MD5, RC4 (Kerberos)
typedef struct { uint32_t h[4]; uint8_t b[64]; uint64_t n; } Md5;
static void md5_block(uint32_t h[4], const uint8_t *p) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8,
        0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340,
        0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87,
        0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
        0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039,
        0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92,
        0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb,
        0xeb86d391};
    static const uint8_t R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9,
                                  14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                  4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t w[16];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] | (uint32_t)p[4 * i + 1] << 8 | (uint32_t)p[4 * i + 2] << 16 | (uint32_t)p[4 * i + 3] << 24;
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16) f = (b & c) | (~b & d), g = i;
        else if (i < 32) f = (d & b) | (~d & c), g = (5 * i + 1) & 15;
        else if (i < 48) f = b ^ c ^ d, g = (3 * i + 5) & 15;
        else f = c ^ (b | ~d), g = (7 * i) & 15;
        uint32_t t = d;
        d = c, c = b;
        uint32_t x = a + f + K[i] + w[g];
        b = b + (x << R[i] | x >> (32 - R[i]));
        a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d;
}
static void md5_init(Md5 *m) { m->h[0] = 0x67452301, m->h[1] = 0xefcdab89, m->h[2] = 0x98badcfe, m->h[3] = 0x10325476, m->n = 0; }
static void md5_add(Md5 *m, const void *d, size_t n) {
    const uint8_t *p = d;
    while (n--) {
        m->b[m->n++ & 63] = *p++;
        if (!(m->n & 63)) md5_block(m->h, m->b);
    }
}
static void md5_end(Md5 *m, uint8_t out[16]) {
    uint64_t bits = m->n * 8;
    uint8_t z = 0x80;
    md5_add(m, &z, 1);
    z = 0;
    while ((m->n & 63) != 56) md5_add(m, &z, 1);
    for (int i = 0; i < 8; i++) z = (uint8_t)(bits >> (8 * i)), md5_add(m, &z, 1);
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)(m->h[i / 4] >> (8 * (i & 3)));
}
static void hmac_md5(const uint8_t *key, size_t kn, const uint8_t *d, size_t n, uint8_t out[16]) {
    uint8_t k[64] = {0}, pad[64], inner[16];
    if (kn > 64) {
        Md5 m;
        md5_init(&m), md5_add(&m, key, kn), md5_end(&m, k);
    } else memcpy(k, key, kn);
    Md5 m;
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
    md5_init(&m), md5_add(&m, pad, 64), md5_add(&m, d, n), md5_end(&m, inner);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c;
    md5_init(&m), md5_add(&m, pad, 64), md5_add(&m, inner, 16), md5_end(&m, out);
}
static void rc4(const uint8_t *key, size_t kn, uint8_t *d, size_t n) {
    uint8_t S[256];
    for (int i = 0; i < 256; i++) S[i] = (uint8_t)i;
    for (int i = 0, j = 0; i < 256; i++) {
        j = (j + S[i] + key[i % kn]) & 255;
        uint8_t t = S[i];
        S[i] = S[j], S[j] = t;
    }
    for (size_t k = 0, i = 0, j = 0; k < n; k++) {
        i = (i + 1) & 255, j = (j + S[i]) & 255;
        uint8_t t = S[i];
        S[i] = S[j], S[j] = t;
        d[k] ^= S[(S[i] + S[j]) & 255];
    }
}

// ------------------------------------------------------------------ byte streams (little-endian, NEX types)
typedef struct { uint8_t *p; size_t n, cap; } Out;
static void o_raw(Out *o, const void *d, size_t n) {
    if (o->n + n > o->cap) {
        size_t c = o->cap ? o->cap : 256;
        while (c < o->n + n) c *= 2;
        o->p = realloc(o->p, c), o->cap = c;
    }
    if (d) memcpy(o->p + o->n, d, n);
    else memset(o->p + o->n, 0, n);
    o->n += n;
}
static void o_u8(Out *o, uint8_t v) { o_raw(o, &v, 1); }
static void o_u16(Out *o, uint16_t v) { uint8_t b[2] = {(uint8_t)v, (uint8_t)(v >> 8)}; o_raw(o, b, 2); }
static void o_u32(Out *o, uint32_t v) { for (int i = 0; i < 4; i++) o_u8(o, (uint8_t)(v >> (8 * i))); }
static void o_u64(Out *o, uint64_t v) { for (int i = 0; i < 8; i++) o_u8(o, (uint8_t)(v >> (8 * i))); }
static void o_str(Out *o, const char *s) {  // String: u16 length with the NUL
    size_t n = strlen(s) + 1;
    o_u16(o, (uint16_t)n), o_raw(o, s, n);
}
static void o_buf(Out *o, const void *d, size_t n) { o_u32(o, (uint32_t)n), o_raw(o, d, n); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static size_t o_struct_begin(Out *o) { o_u8(o, 0), o_u32(o, 0); return o->n; }  // version 0, length later
static void o_struct_end(Out *o, size_t at) { put32(o->p + at - 4, (uint32_t)(o->n - at)); }

typedef struct { const uint8_t *p; size_t n, i; bool bad; } In;
static bool i_need(In *r, size_t n) { if (r->bad || r->n - r->i < n) { r->bad = true; return false; } return true; }
static uint8_t i_u8(In *r) { return i_need(r, 1) ? r->p[r->i++] : 0; }
static uint16_t i_u16(In *r) { if (!i_need(r, 2)) return 0; uint16_t v = (uint16_t)(r->p[r->i] | r->p[r->i + 1] << 8); r->i += 2; return v; }
static uint32_t i_u32(In *r) {
    if (!i_need(r, 4)) return 0;
    uint32_t v = 0;
    for (int k = 0; k < 4; k++) v |= (uint32_t)r->p[r->i + k] << (8 * k);
    r->i += 4;
    return v;
}
static uint64_t i_u64(In *r) { uint64_t lo = i_u32(r); return lo | (uint64_t)i_u32(r) << 32; }
static void i_str(In *r, char *s, size_t cap) {
    uint16_t n = i_u16(r);
    if (!i_need(r, n)) { if (cap) *s = 0; return; }
    size_t k = n && cap ? (n - 1 < cap - 1 ? n - 1 : cap - 1) : 0;
    if (cap) memcpy(s, r->p + r->i, k), s[k] = 0;
    r->i += n;
}
static const uint8_t *i_buf(In *r, uint32_t *n) {
    *n = i_u32(r);
    if (!i_need(r, *n)) return NULL;
    const uint8_t *p = r->p + r->i;
    r->i += *n;
    return p;
}

static void hexdump(const char *what, const uint8_t *p, size_t n) {
    char line[3 * 64 + 1];
    for (size_t off = 0; off < n && off < 1024; off += 64) {
        size_t k = 0;
        for (size_t i = off; i < n && i < off + 64; i++) k += (size_t)snprintf(line + k, sizeof line - k, "%02x", p[i]);
        LOG("[nex] %s +%zu: %s\n", what, off, line);
    }
}

// ------------------------------------------------------------------ the server's state (N.mu)
// Lock order: ldn.c's lock -> N.mu (ldn.c calls nex_on_peer with its lock held): nothing here calls lan_* or
// online_* while holding N.mu.
typedef struct Ws Ws;
typedef struct PConn PConn;

// a MatchmakeSession as the game sent it (the fields kept for the answer)
typedef struct {
    uint16_t min, max;
    uint32_t policy, arg, flags, state;
    char desc[128];
    uint32_t gamemode, nattr, attr[16];
    uint8_t open, progress, userpw_en, syspw_en;
    uint32_t systype, option0, refergid;
    uint8_t appbuf[512];
    uint32_t nappbuf;
    uint8_t param[512];  // MatchmakeParam (with its header)
    uint32_t nparam;
    char userpw[64], codeword[64];
    uint8_t extra[256];  // fields after codeword (a newer revision)
    uint32_t nextra;
} MSess;

// a message to another player's server (sent after N.mu is released)
typedef struct { uint64_t to; uint8_t b[1200]; size_t n; } PeerMsg;

enum { M_SEEK = 1, M_MATCH, M_MATCH_ACK, M_URLS_REQ, M_URLS, M_PROBE, M_LEAVE };
#define MSG_VERSION 2  // (2: session token on the in-session messages)

static struct {
    pthread_mutex_t mu;
    bool started;
    hsock_t lsock;
    uint16_t port;
    struct { uint16_t lp; char host[96]; uint16_t port; } owner[16];
    int nowner;
    uint8_t session_key[32];  // the Kerberos one (secure connection)
    uint64_t pid;
    uint32_t next_cid, next_call;
    uint32_t rvcid;  // the game's secure connection id (Pia's station id in NAT traversal: unique per player)
    // the game's secure connection (notifications, delayed answers)
    Ws *game;
    PConn *game_c;
    char urls[4][256];  // its station URLs (Register / UpdateURLs)
    int nurls;
    // matchmaking
    struct {
        bool seeking, matched, host, acked, quiet;  // quiet: the other one left (no M_LEAVE back)
        bool answered;          // the game has its session: a waiting host's own (nobody found in the first seconds)
        uint64_t t_start, pend_ms;  // the search's start, how long the AutoMatchmake answer waits for another player
        uint8_t key[16];
        uint32_t call, method;  // the game's waiting AutoMatchmake call
        MSess src;
        uint32_t gid;
        uint64_t host_pid, partner_pid, partner_id;
        uint8_t sesskey[32];
        uint64_t started;
        uint64_t t_seek, t_match;
    } mm;
    // a waiting GetSessionURLs / RequestUrls (answered by the other server)
    struct { bool on; uint8_t proto; uint32_t call, method, req; uint64_t t; } urls_wait;
    uint32_t next_req;
    // other servers' messages (from ldn.c's thread)
    struct { uint64_t from; uint8_t b[1400]; size_t n; } in[16];
    int nin;
} N = {.mu = PTHREAD_MUTEX_INITIALIZER, .lsock = HSOCK_BAD, .next_cid = 1000, .next_call = 1};

static void rand_bytes(uint8_t *p, size_t n) {
    static uint64_t x;
    if (!x) x = (uint64_t)time(NULL) * 6364136223846793005ull ^ (uint64_t)(uintptr_t)&x ^ lan_self_id();
    for (size_t i = 0; i < n; i++) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        p[i] = (uint8_t)(x >> 24);
    }
}
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}
static uint64_t datetime_now(void) {
    time_t t = time(NULL);
    struct tm tm;
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    return (uint64_t)(tm.tm_year + 1900) << 26 | (uint64_t)(tm.tm_mon + 1) << 22 | (uint64_t)tm.tm_mday << 17 |
           (uint64_t)tm.tm_hour << 12 | (uint64_t)tm.tm_min << 6 | (uint64_t)tm.tm_sec;
}
// a player's NEX principal id: from its game's id (ldn.c), so every server knows every player's
static uint64_t pid_of(uint64_t id) { return (id & 0x00ffffffffffffull) | 0x0100000000000000ull; }

// ------------------------------------------------------------------ one WebSocket (the game's connection)
#define NVPORT 4
struct PConn {
    bool used;
    uint8_t vport, server_vport;   // the client's, ours
    uint8_t minor;
    uint16_t seq_out;              // our reliable counter
    Out frag;                      // a fragmented message being put together
    bool secure;
};
struct Ws {
    hsock_t s;
    pthread_mutex_t smu;  // sending (recursive: the game's thread and the matchmaking thread)
    uint8_t *rb;
    size_t rn, rcap;
    PConn c[NVPORT];
    bool dead;
};

static bool sock_send_all(hsock_t s, const uint8_t *p, size_t n) {
    while (n) {
        int k = send(s, (const char *)p, (int)n, 0);
        if (k > 0) { p += k, n -= (size_t)k; continue; }
        if (k < 0 && HSOCK_WOULDBLOCK(hsock_err())) {
            hpollfd pf = {.fd = s, .events = POLLOUT};
            hpoll(&pf, 1, 100);
            continue;
        }
        return false;
    }
    return true;
}
static void ws_send_bin(Ws *w, const uint8_t *p, size_t n) {  // one binary frame (a server's: not masked)
    uint8_t h[10];
    size_t hn = 2;
    h[0] = 0x82;
    if (n < 126) h[1] = (uint8_t)n;
    else if (n < 65536) h[1] = 126, h[2] = (uint8_t)(n >> 8), h[3] = (uint8_t)n, hn = 4;
    else {
        h[1] = 127;
        for (int i = 0; i < 8; i++) h[2 + i] = (uint8_t)((uint64_t)n >> (56 - 8 * i));
        hn = 10;
    }
    pthread_mutex_lock(&w->smu);
    if (!w->dead && (!sock_send_all(w->s, h, hn) || !sock_send_all(w->s, p, n))) w->dead = true;
    pthread_mutex_unlock(&w->smu);
}

// PRUDP Lite packet types / flags
enum { T_SYN, T_CONNECT, T_DATA, T_DISCONNECT, T_PING };
enum { F_ACK = 1, F_RELIABLE = 2, F_NEED_ACK = 4, F_HAS_SIZE = 8, F_MULTI_ACK = 0x200 };

static void lite_send(Ws *w, PConn *c, int type, int flags, uint16_t seq, uint8_t frag, const uint8_t *opt, size_t on,
                      const uint8_t *pay, size_t pn) {
    Out o = {0};
    o_u8(&o, 0x80), o_u8(&o, (uint8_t)on), o_u16(&o, (uint16_t)pn);
    o_u8(&o, 0xAA), o_u8(&o, c->server_vport), o_u8(&o, c->vport), o_u8(&o, frag);
    o_u16(&o, (uint16_t)(flags << 4 | type)), o_u16(&o, seq);
    o_raw(&o, opt, on), o_raw(&o, pay, pn);
    ws_send_bin(w, o.p, o.n);
    free(o.p);
}
static void send_data(Ws *w, PConn *c, const uint8_t *p, size_t n) {  // a reliable message, in fragments of 1300
    pthread_mutex_lock(&w->smu);
    size_t off = 0;
    uint8_t fragid = 0;
    do {
        size_t k = n - off > 1300 ? 1300 : n - off;
        uint8_t f = off + k >= n ? 0 : ++fragid;
        lite_send(w, c, T_DATA, F_RELIABLE | F_NEED_ACK | F_HAS_SIZE, c->seq_out++, f, NULL, 0, p + off, k);
        off += k;
    } while (off < n);
    pthread_mutex_unlock(&w->smu);
}

// ------------------------------------------------------------------ RMC
static void rmc_ok(Ws *w, PConn *c, uint8_t proto, uint32_t call, uint32_t method, const Out *body) {
    Out o = {0};
    o_u32(&o, 0), o_u8(&o, proto), o_u8(&o, 1), o_u32(&o, call), o_u32(&o, method | 0x8000);
    if (body) o_raw(&o, body->p, body->n);
    put32(o.p, (uint32_t)(o.n - 4));
    send_data(w, c, o.p, o.n);
    free(o.p);
}
static void rmc_err(Ws *w, PConn *c, uint8_t proto, uint32_t call, uint32_t err) {
    Out o = {0};
    o_u32(&o, 0), o_u8(&o, proto), o_u8(&o, 0), o_u32(&o, err), o_u32(&o, call);
    put32(o.p, (uint32_t)(o.n - 4));
    send_data(w, c, o.p, o.n);
    free(o.p);
}
static void rmc_push(uint8_t proto, uint32_t method, const Out *body) {  // a call of ours to the game (N.mu held)
    if (!N.game) return;
    Out o = {0};
    o_u32(&o, 0), o_u8(&o, proto | 0x80), o_u32(&o, N.next_call++), o_u32(&o, method);
    if (body) o_raw(&o, body->p, body->n);
    put32(o.p, (uint32_t)(o.n - 4));
    send_data(N.game, N.game_c, o.p, o.n);
    free(o.p);
}
static void notify(uint32_t type, uint64_t source, uint64_t p1, uint64_t p2, const char *str, uint64_t p3) {  // (N.mu held)
    Out b = {0};
    size_t at = o_struct_begin(&b);
    o_u64(&b, source), o_u32(&b, type), o_u64(&b, p1), o_u64(&b, p2), o_str(&b, str), o_u64(&b, p3);
    o_struct_end(&b, at);
    rmc_push(14, 1, &b);
    LOG("[nex] notification %u to the game\n", type);
    free(b.p);
}
#define E_NOT_IMPLEMENTED 0x80010002u
#define E_INVALID_GID 0x8003006Du

// ------------------------------------------------------------------ MatchmakeSession
static size_t i_struct(In *r) {  // a structure's header: where it ends
    i_u8(r);
    uint32_t n = i_u32(r);
    return r->bad || n > r->n - r->i ? (r->bad = true, r->i) : r->i + n;
}
static void i_raw(In *r, uint8_t *dst, uint32_t *dn, size_t cap, size_t n) {
    if (!i_need(r, n)) return;
    size_t k = n < cap ? n : cap;
    memcpy(dst, r->p + r->i, k), *dn = (uint32_t)k;
    r->i += n;
}
static void i_session(In *r, MSess *m) {
    memset(m, 0, sizeof *m);
    size_t end = i_struct(r);  // Gathering
    i_u32(r), i_u64(r), i_u64(r);
    m->min = i_u16(r), m->max = i_u16(r), m->policy = i_u32(r), m->arg = i_u32(r), m->flags = i_u32(r), m->state = i_u32(r);
    i_str(r, m->desc, sizeof m->desc);
    r->i = end;
    end = i_struct(r);  // MatchmakeSession
    m->gamemode = i_u32(r);
    uint32_t n = i_u32(r);
    for (uint32_t k = 0; k < n && !r->bad; k++) {
        uint32_t v = i_u32(r);
        if (k < 16) m->attr[m->nattr++] = v;
    }
    m->open = i_u8(r), m->systype = i_u32(r);
    i_raw(r, m->appbuf, &m->nappbuf, sizeof m->appbuf, i_u32(r));
    i_u32(r);  // participation count
    m->progress = i_u8(r);
    uint32_t kn;
    i_buf(r, &kn);  // session key
    m->option0 = i_u32(r);
    size_t ps = r->i, pe = i_struct(r);
    r->i = ps;
    i_raw(r, m->param, &m->nparam, sizeof m->param, pe - ps);
    i_u64(r);  // started time
    i_str(r, m->userpw, sizeof m->userpw);
    m->refergid = i_u32(r), m->userpw_en = i_u8(r), m->syspw_en = i_u8(r);
    i_str(r, m->codeword, sizeof m->codeword);
    if (!r->bad && r->i < end) i_raw(r, m->extra, &m->nextra, sizeof m->extra, end - r->i);
    r->i = end;
}
static void o_session(Out *o, const MSess *m, uint32_t gid, uint64_t owner, uint64_t host, uint32_t count,
                      const uint8_t key[32], uint64_t started) {
    size_t at = o_struct_begin(o);  // Gathering
    o_u32(o, gid), o_u64(o, owner), o_u64(o, host);
    o_u16(o, m->min), o_u16(o, m->max), o_u32(o, m->policy), o_u32(o, m->arg), o_u32(o, m->flags), o_u32(o, m->state);
    o_str(o, m->desc);
    o_struct_end(o, at);
    at = o_struct_begin(o);  // MatchmakeSession
    o_u32(o, m->gamemode), o_u32(o, m->nattr);
    for (uint32_t k = 0; k < m->nattr; k++) o_u32(o, m->attr[k]);
    o_u8(o, m->open), o_u32(o, m->systype), o_buf(o, m->appbuf, m->nappbuf), o_u32(o, count), o_u8(o, m->progress);
    o_buf(o, key, 32), o_u32(o, m->option0);
    if (m->nparam) o_raw(o, m->param, m->nparam);
    else o_u8(o, 0), o_u32(o, 4), o_u32(o, 0);
    o_u64(o, started), o_str(o, m->userpw), o_u32(o, m->refergid), o_u8(o, m->userpw_en), o_u8(o, m->syspw_en);
    o_str(o, m->codeword);
    o_raw(o, m->extra, m->nextra);
    o_struct_end(o, at);
}

// What two players must share to be matched: the session's kind (game mode, attributes - the link code -,
// passwords, code word) and the search's.
static void match_key(const MSess *m, const uint8_t *crit, size_t ncrit, uint8_t key[16]) {
    Md5 h;
    md5_init(&h);
    md5_add(&h, "ALGR-match-1", 12);
    md5_add(&h, &m->gamemode, 4), md5_add(&h, &m->systype, 4), md5_add(&h, &m->nattr, 4);
    md5_add(&h, m->attr, m->nattr * 4);
    md5_add(&h, m->userpw, strlen(m->userpw) + 1), md5_add(&h, m->codeword, strlen(m->codeword) + 1);
    md5_add(&h, crit, ncrit);
    md5_end(&h, key);
}

// ------------------------------------------------------------------ the methods
// Authentication (10), method 6 ValidateAndRequestTicketWithParam (1, 2 older ones) -> a ticket for the secure server
static void auth_ticket(Ws *w, PConn *c, uint32_t call, uint32_t method) {
    uint8_t source_key[16];
    rand_bytes(source_key, sizeof source_key);
    pthread_mutex_lock(&N.mu);
    if (!N.pid) {
        uint64_t id = lan_self_id();
        if (!id) rand_bytes((uint8_t *)&id, sizeof id);
        N.pid = pid_of(id);
        rand_bytes(N.session_key, sizeof N.session_key);
    }
    uint64_t pid = N.pid;
    pthread_mutex_unlock(&N.mu);

    Out t = {0};  // the ticket: session key, target, internal ticket (only we read it: anything)
    o_raw(&t, N.session_key, 32), o_u64(&t, PID_RENDEZVOUS), o_buf(&t, "ALGRTICK", 8);
    rc4(source_key, 16, t.p, t.n);
    uint8_t mac[16];
    hmac_md5(source_key, 16, t.p, t.n, mac);
    o_raw(&t, mac, 16);

    char hex[33], url[160];
    for (int i = 0; i < 16; i++) snprintf(hex + 2 * i, 3, "%02x", source_key[i]);
    snprintf(url, sizeof url, "prudps:/PID=%llu;CID=1;address=0.0.0.1;port=1;sid=2;stream=10;type=2", (unsigned long long)PID_RENDEZVOUS);
    Out b = {0};
    if (method == 6) {  // ValidateAndRequestTicketResult (a structure)
        size_t at = o_struct_begin(&b);
        o_u64(&b, pid), o_buf(&b, t.p, t.n), o_str(&b, url), o_u64(&b, datetime_now()), o_str(&b, NEX_SERVER_BUILD), o_str(&b, hex);
        o_struct_end(&b, at);
    } else {  // Result, pid, ticket, RVConnectionData, returnMsg (2: sourceKey)
        o_u32(&b, 0x10001), o_u64(&b, pid), o_buf(&b, t.p, t.n);
        size_t at = o_struct_begin(&b);
        o_str(&b, url), o_u32(&b, 0), o_str(&b, ""), o_u64(&b, datetime_now());
        o_struct_end(&b, at);
        o_str(&b, NEX_SERVER_BUILD);
        if (method == 2) o_str(&b, hex);
    }
    LOG("[nex] login: pid %llu\n", (unsigned long long)pid);
    rmc_ok(w, c, 10, call, method, &b);
    free(t.p), free(b.p);
}

static void set_urls(In *r) {  // List<StationURL> -> the game's own
    uint32_t n = i_u32(r);
    pthread_mutex_lock(&N.mu);
    N.nurls = 0;
    for (uint32_t i = 0; i < n && !r->bad; i++) {
        char u[256];
        i_str(r, u, sizeof u);
        LOG("[nex] own url %s\n", u);
        if (N.nurls < 4) snprintf(N.urls[N.nurls++], sizeof N.urls[0], "%s", u);
    }
    pthread_mutex_unlock(&N.mu);
}

static void url_set(char *url, size_t cap, const char *key, const char *val);

// Secure Connection (11): Register / RegisterEx -> our connection id, the client's public address
static void secure_register(Ws *w, PConn *c, uint32_t call, uint32_t method, In *r) {
    set_urls(r);
    pthread_mutex_lock(&N.mu);
    if (N.next_cid == 1000) {  // (per player: Pia tells stations apart by it)
        uint64_t id = N.pid ? N.pid : lan_self_id();
        N.next_cid = ((uint32_t)(id ^ id >> 32) & 0x7ffff000u) | 0x1000u;
    }
    uint32_t cid = N.next_cid++;
    N.rvcid = cid;
    // The public URL, as a real server gives it: type=3 (public | behind NAT) with RVCID and PID. Pia (0x5313b0 in
    // Pikachu's main) takes its own station location - RVCID included - only from a URL whose type has the public
    // bit (2); without it the RVCID stays 0 and the probe loop never sends a NAT probe.
    char first[256], v[24];
    snprintf(first, sizeof first, "%s", N.nurls ? N.urls[0] : "prudp:/");
    snprintf(v, sizeof v, "%u", cid), url_set(first, sizeof first, "RVCID", v);
    if (N.pid) snprintf(v, sizeof v, "%llu", (unsigned long long)N.pid), url_set(first, sizeof first, "PID", v);
    url_set(first, sizeof first, "type", "3");
    if (N.nurls) snprintf(N.urls[0], sizeof N.urls[0], "%s", first);
    LOG("[nex] public url %s\n", first);
    N.game = w, N.game_c = c;
    pthread_mutex_unlock(&N.mu);
    Out b = {0};
    o_u32(&b, 0x10001), o_u32(&b, cid), o_str(&b, first);
    rmc_ok(w, c, 11, call, method, &b);
    free(b.p);
}

// MatchmakeExtension 40 AutoMatchmakeWithParam_Postpone: answered once another player with the same key is found
static void auto_matchmake(Ws *w, PConn *c, uint32_t call, uint32_t method, In *r) {
    size_t end = i_struct(r);  // AutoMatchmakeParam
    MSess m;
    i_session(r, &m);
    uint32_t n = i_u32(r);
    for (uint32_t k = 0; k < n; k++) i_u64(r);  // additional participants
    i_u32(r), i_u32(r);                           // gid for participation check, option
    char msg[64];
    i_str(r, msg, sizeof msg);
    i_u16(r);
    size_t cs = r->i;  // the search criteria: part of the key as they are
    n = i_u32(r);
    for (uint32_t k = 0; k < n && !r->bad; k++) r->i = i_struct(r);
    size_t ce = r->bad ? cs : r->i;
    r->i = end;
    if (r->bad) { LOG("[nex] AutoMatchmake: can't read the parameters\n"); rmc_err(w, c, 109, call, 0x8001000Au); return; }
    pthread_mutex_lock(&N.mu);
    memset(&N.mm, 0, sizeof N.mm);
    N.mm.seeking = true, N.mm.call = call, N.mm.method = method, N.mm.src = m;
    match_key(&m, r->p + cs, ce - cs, N.mm.key);
    N.mm.t_seek = 0;
    // The answer waits a few seconds for another searching player; then the game gets a session of its own and waits
    // in it for others (as a real server: the call returns at once, the game can stop searching - B - meanwhile).
    uint8_t rnd;
    rand_bytes(&rnd, 1);
    N.mm.t_start = now_ms(), N.mm.pend_ms = 4000 + (uint64_t)rnd * 12;
    pthread_mutex_unlock(&N.mu);
    LOG("[nex] matchmaking: game mode %u, attributes %u %u %u %u, code word '%s': searching\n", m.gamemode,
        m.attr[0], m.attr[1], m.attr[2], m.attr[3], m.codeword);
}

static void leave_session(const char *why) {  // (N.mu held) the game left / stopped searching
    if (N.mm.seeking || N.mm.matched) LOG("[nex] matchmaking ends (%s)\n", why);
    N.mm.seeking = false;
    N.mm.answered = false;
    N.mm.matched = false;  // (the matchmaking thread tells the other server: M_LEAVE)
}

static void o_bool_ok(Out *b) { o_u8(b, 1); }

// a station URL's key=value: replaced, or added (scheme:/k=v;k=v)
static void url_set(char *url, size_t cap, const char *key, const char *val) {
    char out[512];
    const char *body = strstr(url, ":/");
    if (!body) return;
    body += 2;
    size_t n = (size_t)(body - url), kl = strlen(key);
    memcpy(out, url, n);
    out[n] = 0;
    bool done = false;
    for (const char *p = body; *p;) {
        const char *e = strchr(p, ';');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        char item[256];
        snprintf(item, sizeof item, "%.*s", (int)l, p);
        if (!strncmp(item, key, kl) && item[kl] == '=') snprintf(item, sizeof item, "%s=%s", key, val), done = true;
        if (item[0]) snprintf(out + strlen(out), sizeof out - strlen(out), "%s%s", out[n] ? ";" : "", item);
        p += l + (e ? 1 : 0);
    }
    if (!done) snprintf(out + strlen(out), sizeof out - strlen(out), "%s%s=%s", out[n] ? ";" : "", key, val);
    snprintf(url, cap, "%s", out);
}

// a station URL's value of key ("" if not there)
static void url_get(const char *url, const char *key, char *val, size_t cap) {
    val[0] = 0;
    const char *body = strstr(url, ":/");
    if (!body) return;
    size_t kl = strlen(key);
    for (const char *p = body + 2; *p;) {
        const char *e = strchr(p, ';');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l > kl && !strncmp(p, key, kl) && p[kl] == '=') { snprintf(val, cap, "%.*s", (int)(l - kl - 1), p + kl + 1); return; }
        p += l + (e ? 1 : 0);
    }
}

// The game's real Pia port / NAT flags / CID into its public URL (N.mu held). With the public URL (type=3) the game
// sends no ReplaceURL: the server keeps it current, as a real one does from what it sees.
static void public_url_update(const char *from) {
    if (!N.nurls) return;
    static const char *keys[] = {"port", "CID", "natf", "natm"};
    for (int i = 0; i < 4; i++) {
        char v[32];
        url_get(from, keys[i], v, sizeof v);
        if (v[0]) url_set(N.urls[0], sizeof N.urls[0], keys[i], v);
    }
}

static void rmc_request(Ws *w, PConn *c, const uint8_t *p, size_t n) {
    In r = {p, n, 0, false};
    uint32_t size = i_u32(&r);
    uint8_t proto = i_u8(&r);
    if (r.bad || size + 4 > n) return;
    if (!(proto & 0x80)) {  // the game's answer to a call of ours
        uint8_t ok = i_u8(&r);
        uint32_t v = i_u32(&r);
        LOG("[nex] the game answers our call: protocol %u %s %#x\n", proto, ok ? "ok, call" : "error", v);
        return;
    }
    proto &= 0x7f;
    uint32_t call = i_u32(&r), method = i_u32(&r);
    LOG("[nex] rmc call: protocol %u method %u (%zu bytes)\n", proto, method, n - r.i);
    Out b = {0};
    bool handled = true, answer = true;
    switch (proto << 8 | method) {
    case 10 << 8 | 1: case 10 << 8 | 2: case 10 << 8 | 6: auth_ticket(w, c, call, method); answer = false; break;
    case 11 << 8 | 1: case 11 << 8 | 4: secure_register(w, c, call, method, &r); answer = false; break;
    case 11 << 8 | 6: set_urls(&r); break;                                    // UpdateURLs
    case 11 << 8 | 7: {  // ReplaceURL(target, url)
        char a[256], u[256];
        i_str(&r, a, sizeof a), i_str(&r, u, sizeof u);
        LOG("[nex] replace url %s\n    -> %s\n", a, u);
        pthread_mutex_lock(&N.mu);
        int i = 0;
        while (i < N.nurls && strcmp(N.urls[i], a)) i++;
        if (i == N.nurls) i = 0;  // (the target is the public one we gave back: the first)
        if (!N.nurls) N.nurls = 1;
        snprintf(N.urls[i], sizeof N.urls[i], "%s", u);
        pthread_mutex_unlock(&N.mu);
        break;
    }
    case 11 << 8 | 5: case 11 << 8 | 8: break;  // TestConnectivity / SendReport
    case 11 << 8 | 3: {  // RequestUrls(cid, pid): the other player's (asked from its server)
        i_u32(&r);
        uint64_t pid = i_u64(&r);
        pthread_mutex_lock(&N.mu);
        bool partner = N.mm.matched && pid == N.mm.partner_pid;
        if (pid == N.pid) {
            o_u8(&b, 1), o_u32(&b, (uint32_t)N.nurls);
            for (int i = 0; i < N.nurls; i++) o_str(&b, N.urls[i]);
        } else if (partner) {
            N.urls_wait.on = true, N.urls_wait.proto = proto, N.urls_wait.call = call, N.urls_wait.method = method;
            N.urls_wait.req = ++N.next_req, N.urls_wait.t = 0;
            answer = false;
        } else o_u8(&b, 0), o_u32(&b, 0);
        pthread_mutex_unlock(&N.mu);
        break;
    }
    case 109 << 8 | 40: auto_matchmake(w, c, call, method, &r); answer = false; break;
    case 109 << 8 | 1: case 109 << 8 | 2: case 109 << 8 | 8: case 109 << 8 | 9: case 109 << 8 | 11: case 109 << 8 | 12:
    case 109 << 8 | 14: case 109 << 8 | 34: case 109 << 8 | 44:
        break;  // participation, attributes, application buffer, progress: fine
    case 109 << 8 | 46: case 109 << 8 | 47:  // WithdrawMatchmaking(All)
        pthread_mutex_lock(&N.mu);
        leave_session("withdrawn");
        pthread_mutex_unlock(&N.mu);
        break;
    case 109 << 8 | 24: o_u32(&b, 0); break;  // GetMyBlockList: empty
    case 109 << 8 | 29: o_u8(&b, 0), o_u32(&b, 0); break;  // IsViolationUser: no
    case 21 << 8 | 41: case 50 << 8 | 4: {  // GetSessionURLs(gid) / GetParticipantsURLs: the host's (its server's)
        pthread_mutex_lock(&N.mu);
        if (N.mm.matched && !N.mm.host) {
            N.urls_wait.on = true, N.urls_wait.proto = proto, N.urls_wait.call = call, N.urls_wait.method = method;
            N.urls_wait.req = ++N.next_req, N.urls_wait.t = 0;
            answer = false;
        } else {
            o_u32(&b, (uint32_t)N.nurls);
            for (int i = 0; i < N.nurls; i++) o_str(&b, N.urls[i]);
        }
        pthread_mutex_unlock(&N.mu);
        break;
    }
    case 21 << 8 | 13: case 50 << 8 | 2: {  // GetParticipants
        pthread_mutex_lock(&N.mu);
        o_u32(&b, N.mm.matched ? 2 : 1), o_u64(&b, N.mm.matched ? N.mm.host_pid : N.pid);
        if (N.mm.matched) o_u64(&b, N.mm.host ? N.mm.partner_pid : N.pid);
        pthread_mutex_unlock(&N.mu);
        break;
    }
    case 21 << 8 | 2: case 21 << 8 | 4: case 21 << 8 | 12: case 21 << 8 | 26: case 21 << 8 | 27: case 21 << 8 | 30:
    case 21 << 8 | 43:
        o_bool_ok(&b);
        if (method == 2 || method == 12) {
            pthread_mutex_lock(&N.mu);
            leave_session(method == 2 ? "unregistered" : "cancelled");
            pthread_mutex_unlock(&N.mu);
        }
        break;
    case 21 << 8 | 38: case 21 << 8 | 39: case 21 << 8 | 40: case 21 << 8 | 42: case 21 << 8 | 44: break;
    case 50 << 8 | 1:  // EndParticipation
        o_bool_ok(&b);
        pthread_mutex_lock(&N.mu);
        leave_session("the game left");
        pthread_mutex_unlock(&N.mu);
        break;
    case 3 << 8 | 1: case 3 << 8 | 3: {  // RequestProbeInitiation(Ext): the other player's game is told to probe
        uint32_t k = i_u32(&r);
        char u[256] = "", probe[256] = "";
        for (uint32_t i = 0; i < k && !r.bad; i++) i_str(&r, u, sizeof u);
        if (method == 3) i_str(&r, probe, sizeof probe);
        pthread_mutex_lock(&N.mu);
        if (!probe[0] && N.nurls) snprintf(probe, sizeof probe, "%s", N.urls[0]);
        if (probe[0]) public_url_update(probe);
        uint64_t to = N.mm.matched ? N.mm.partner_id : 0;
        uint8_t tok[8];
        memcpy(tok, N.mm.sesskey, 8);
        pthread_mutex_unlock(&N.mu);
        // Pia takes a location only with an address and a non-zero RVCID: the requester's (ours) filled in
        {
            pthread_mutex_lock(&N.mu);
            uint32_t rv = N.rvcid;
            pthread_mutex_unlock(&N.mu);
            char a[32], v[16];
            uint32_t ip = ntohl(nexnet_own_ip());
            snprintf(a, sizeof a, "%u.%u.%u.%u", ip >> 24, ip >> 16 & 255, ip >> 8 & 255, ip & 255);
            snprintf(v, sizeof v, "%u", rv);
            url_set(probe, sizeof probe, "RVCID", v);
            url_set(probe, sizeof probe, "address", a);
        }
        LOG("[nex] probe request -> %s\n", probe);
        if (to) {
            uint8_t m[300];
            size_t ln = strlen(probe) + 1;
            m[0] = MSG_VERSION, m[1] = M_PROBE;
            memcpy(m + 2, probe, ln);
            memcpy(m + 2 + ln, tok, 8);  // (the session's token: see on_peer_msg)
            lan_peer_send(to, m, 2 + ln + 8);
        }
        break;
    }
    case 3 << 8 | 5: {  // ReportNATProperties(mapping, filtering, rtt)
        uint32_t m = i_u32(&r), f = i_u32(&r), rtt = i_u32(&r);
        LOG("[nex] NAT: mapping %u filtering %u rtt %u\n", m, f, rtt);
        break;
    }
    case 3 << 8 | 4: case 3 << 8 | 7: break;  // NAT traversal results
    case 3 << 8 | 6:  // GetRelaySignatureKey: no relay
        o_u32(&b, 0), o_u64(&b, datetime_now()), o_str(&b, ""), o_u16(&b, 0), o_u32(&b, 0), o_u32(&b, 0x250F8F00u);
        break;
    case 110 << 8 | 1: {  // AcquireNexUniqueId
        uint64_t v;
        rand_bytes((uint8_t *)&v, 8);
        o_u64(&b, v & 0x7fffffffffffffffull);
        break;
    }
    default: handled = false;
    }
    if (!handled) {
        hexdump("unknown call", p + r.i, n - r.i);
        rmc_err(w, c, proto, call, E_NOT_IMPLEMENTED);
    } else if (answer) rmc_ok(w, c, proto, call, method, &b);
    free(b.p);
}

// ------------------------------------------------------------------ the other players' servers
void nex_on_peer(uint64_t from, const uint8_t *p, size_t n) {  // (ldn.c's thread, its lock held)
    if (n < 2 || p[0] != MSG_VERSION || n > sizeof N.in[0].b) return;
    pthread_mutex_lock(&N.mu);
    if (N.nin < 16) {
        N.in[N.nin].from = from, N.in[N.nin].n = n;
        memcpy(N.in[N.nin].b, p, n);
        N.nin++;
    }
    pthread_mutex_unlock(&N.mu);
}

static void new_session(void) {  // (N.mu held) we host: a new gathering
    N.mm.host = true, N.mm.host_pid = N.pid;
    rand_bytes((uint8_t *)&N.mm.gid, 4);
    N.mm.gid = (N.mm.gid & 0x7fffffff) | 1;
    rand_bytes(N.mm.sesskey, 32);
    N.mm.started = datetime_now();
}

static void answer_match(void) {  // (N.mu held) the game's AutoMatchmake call: the session found
    if (N.mm.answered) {  // (a waiting host: the game has the session already; the other one's join comes as 3001)
        LOG("[nex] matched: session %u, host (waiting), other player %llu\n", N.mm.gid, (unsigned long long)N.mm.partner_pid);
        return;
    }
    N.mm.answered = true;
    Out b = {0};
    uint64_t owner = N.mm.host ? N.pid : N.mm.host_pid;
    o_session(&b, &N.mm.src, N.mm.gid, owner, owner, N.mm.host ? 1 : 2, N.mm.sesskey, N.mm.started);
    if (N.game) rmc_ok(N.game, N.game_c, 109, N.mm.call, N.mm.method, &b);
    free(b.p);
    // the participation, as a server tells every participant (the new one too): the host's own (1), ours (2)
    // The joining game also has to hear of the host: Pia lets a NAT probe request through only from a player in its
    // participant list (0x532040 -> 0x568fe0 in Pikachu's main), which these notifications fill.
    if (!N.mm.host) notify(3001, N.mm.host_pid, N.mm.gid, N.mm.host_pid, "", 1);
    notify(3001, N.pid, N.mm.gid, N.pid, "", N.mm.host ? 1 : 2);
    if (N.mm.matched) LOG("[nex] matched: session %u, %s, other player %llu\n", N.mm.gid, N.mm.host ? "host" : "joining",
        (unsigned long long)N.mm.partner_pid);
}

static size_t msg_match(uint8_t *m) {  // (N.mu held) M_MATCH: key, host pid, gid, session key, started
    Out o = {0};
    o_u8(&o, MSG_VERSION), o_u8(&o, M_MATCH), o_raw(&o, N.mm.key, 16), o_u64(&o, N.pid), o_u32(&o, N.mm.gid);
    o_raw(&o, N.mm.sesskey, 32), o_u64(&o, N.mm.started);
    memcpy(m, o.p, o.n);
    size_t k = o.n;
    free(o.p);
    return k;
}

// one message from another server (N.mu held); replies -> out
static void on_peer_msg(uint64_t from, const uint8_t *p, size_t n, PeerMsg *out, int *nout) {
    // Within a session only the partner speaks, and it proves it with the session's token (the first 8 bytes of the
    // random session key the host sent in M_MATCH, at the end of each message): a stranger can't make us leave, probe
    // somewhere else, take its URLs or hand our game false ones. (ldn.c binds a player's id to its address.)
    if (p[1] == M_LEAVE || p[1] == M_PROBE || p[1] == M_URLS || p[1] == M_URLS_REQ || p[1] == M_MATCH_ACK) {
        if (!N.mm.matched || from != N.mm.partner_id || n < 2 + 8 || memcmp(p + n - 8, N.mm.sesskey, 8)) {
            LOG("[nex] message %u from %016llx ignored (not from the other player of our session)\n", p[1], (unsigned long long)from);
            return;
        }
        n -= 8;
    }
    In r = {p, n, 2, false};
    uint64_t pid = pid_of(from);
    switch (p[1]) {
    case M_SEEK: {
        if (!i_need(&r, 16)) return;
        const uint8_t *key = p + 2;
        if (!N.mm.seeking || N.mm.matched || memcmp(key, N.mm.key, 16)) return;
        r.i += 16;
        i_u64(&r);
        bool other_waits = r.i < n && (p[r.i] & 1);  // (its game waits in a session of its own already)
        // Who hosts: a waiting host (its game has the session); of two still searching, the lower id. Two waiting
        // hosts can't merge (each game has its own session): they stay apart.
        if (N.mm.answered) {
            if (other_waits) return;
        } else if (other_waits || N.pid > pid) {
            return;  // (the other one answers our SEEK with M_MATCH)
        }
        if (!N.mm.answered) new_session();
        N.mm.matched = true, N.mm.acked = false;
        N.mm.partner_pid = pid, N.mm.partner_id = from;
        N.mm.t_match = now_ms();
        answer_match();
        if (*nout < 8) out[*nout].to = from, out[*nout].n = msg_match(out[*nout].b), (*nout)++;
        break;
    }
    case M_MATCH: {
        if (!i_need(&r, 16)) return;
        const uint8_t *key = p + 2;
        r.i += 16;
        uint64_t hpid = i_u64(&r);
        uint32_t gid = i_u32(&r);
        if (!i_need(&r, 32)) return;
        const uint8_t *sk = p + r.i;
        r.i += 32;
        uint64_t started = i_u64(&r);
        if (r.bad || memcmp(key, N.mm.key, 16)) return;
        bool again = N.mm.matched && !N.mm.host && N.mm.gid == gid;
        if (!again) {
            if (!N.mm.seeking || N.mm.matched || N.mm.answered) return;  // (a waiting host joins no one)
            N.mm.matched = true, N.mm.host = false;
            N.mm.partner_pid = hpid, N.mm.partner_id = from, N.mm.host_pid = hpid, N.mm.gid = gid;
            memcpy(N.mm.sesskey, sk, 32);
            N.mm.started = started;
            answer_match();
        }
        if (*nout < 8) {
            Out o = {0};
            o_u8(&o, MSG_VERSION), o_u8(&o, M_MATCH_ACK), o_u32(&o, gid), o_u64(&o, N.pid), o_raw(&o, N.mm.sesskey, 8);
            out[*nout].to = from, out[*nout].n = o.n;
            memcpy(out[*nout].b, o.p, o.n);
            (*nout)++;
            free(o.p);
        }
        break;
    }
    case M_MATCH_ACK: {
        uint32_t gid = i_u32(&r);
        if (r.bad || !N.mm.matched || !N.mm.host || gid != N.mm.gid || N.mm.acked) return;
        N.mm.acked = true;
        notify(3001, pid, gid, pid, "", 2);  // new participant
        break;
    }
    case M_URLS_REQ: {
        uint32_t req = i_u32(&r);
        if (r.bad || *nout >= 8) return;
        Out o = {0};
        o_u8(&o, MSG_VERSION), o_u8(&o, M_URLS), o_u32(&o, req), o_u32(&o, (uint32_t)N.nurls);
        for (int i = 0; i < N.nurls; i++) o_str(&o, N.urls[i]);
        o_raw(&o, N.mm.sesskey, 8);
        if (o.n <= sizeof out[0].b) out[*nout].to = from, out[*nout].n = o.n, memcpy(out[*nout].b, o.p, o.n), (*nout)++;
        free(o.p);
        break;
    }
    case M_URLS: {
        uint32_t req = i_u32(&r), k = i_u32(&r);
        if (r.bad || !N.urls_wait.on || req != N.urls_wait.req) return;
        N.urls_wait.on = false;
        Out b = {0};
        if (N.urls_wait.proto == 11) o_u8(&b, 1);  // RequestUrls: bool
        o_u32(&b, k);
        for (uint32_t i = 0; i < k && !r.bad; i++) {
            char u[256];
            i_str(&r, u, sizeof u);
            LOG("[nex] other player's url %s\n", u);
            o_str(&b, u);
        }
        if (N.game) rmc_ok(N.game, N.game_c, N.urls_wait.proto, N.urls_wait.call, N.urls_wait.method, &b);
        free(b.p);
        break;
    }
    case M_PROBE: {
        char u[256];
        size_t k = n - 2 < sizeof u - 1 ? n - 2 : sizeof u - 1;
        memcpy(u, p + 2, k), u[k] = 0;
        LOG("[nex] the other player asks for a probe to %s\n", u);
        Out b = {0};
        o_str(&b, u);
        rmc_push(3, 2, &b);  // InitiateProbe
        free(b.p);
        break;
    }
    case M_LEAVE: {
        uint32_t gid = i_u32(&r);
        if (r.bad || !N.mm.matched || gid != N.mm.gid) return;
        LOG("[nex] the other player left\n");
        if (N.mm.host) notify(3007, pid, gid, pid, "", 1);  // participant disconnected
        else notify(109000, N.mm.host_pid, gid, 0, "", 0);   // gathering unregistered
        N.mm.matched = false, N.mm.quiet = true;
        break;
    }
    }
}

static void *mm_thread(void *arg) {  // matchmaking: SEEK to every player heard, M_MATCH until acknowledged
    (void)arg;
    uint32_t left_gid = 0;
    uint64_t left_to = 0;
    uint8_t left_tok[8] = {0};
    for (;;) {
        PeerMsg *out = calloc(8, sizeof *out);
        int nout = 0;
        bool seek = false;
        uint8_t key[16];
        pthread_mutex_lock(&N.mu);
        for (int i = 0; i < N.nin; i++) on_peer_msg(N.in[i].from, N.in[i].b, N.in[i].n, out, &nout);
        N.nin = 0;
        uint64_t t = now_ms();
        if (N.mm.seeking && !N.mm.matched && !N.mm.answered && t - N.mm.t_start >= N.mm.pend_ms) {
            new_session();  // nobody yet: the game waits in a session of its own
            answer_match();
            LOG("[nex] matchmaking: nobody yet, waiting in session %u\n", N.mm.gid);
        }
        bool waits = N.mm.answered;
        if (N.mm.seeking && !N.mm.matched && t - N.mm.t_seek >= 1000) {
            N.mm.t_seek = t;
            seek = true;
            memcpy(key, N.mm.key, 16);
        }
        if (N.mm.matched && N.mm.host && !N.mm.acked && t - N.mm.t_seek >= 1000 && t - N.mm.t_match < 15000 && nout < 8) {
            N.mm.t_seek = t;
            out[nout].to = N.mm.partner_id, out[nout].n = msg_match(out[nout].b), nout++;
        }
        if (N.mm.quiet) N.mm.quiet = false, left_gid = 0;
        if (N.mm.matched) left_gid = N.mm.gid, left_to = N.mm.partner_id, memcpy(left_tok, N.mm.sesskey, 8);
        else if (left_gid && !N.mm.seeking && nout < 8) {  // the game left the session: tell the other server
            Out o = {0};
            o_u8(&o, MSG_VERSION), o_u8(&o, M_LEAVE), o_u32(&o, left_gid), o_raw(&o, left_tok, 8);
            out[nout].to = left_to, out[nout].n = o.n, memcpy(out[nout].b, o.p, o.n), nout++;
            free(o.p);
            left_gid = 0;
        } else if (!N.mm.matched) left_gid = 0;
        if (N.urls_wait.on && N.mm.matched && t - N.urls_wait.t >= 1000 && nout < 8) {
            N.urls_wait.t = t;
            Out o = {0};
            o_u8(&o, MSG_VERSION), o_u8(&o, M_URLS_REQ), o_u32(&o, N.urls_wait.req), o_raw(&o, N.mm.sesskey, 8);
            out[nout].to = N.mm.partner_id, out[nout].n = o.n, memcpy(out[nout].b, o.p, o.n), nout++;
            free(o.p);
        }
        uint64_t pid = N.pid;
        pthread_mutex_unlock(&N.mu);
        for (int i = 0; i < nout; i++) lan_peer_send(out[i].to, out[i].b, out[i].n);
        if (seek) {
            online_search();
            uint64_t ids[32];
            int k = lan_peer_ids(ids, 32);
            Out o = {0};
            o_u8(&o, MSG_VERSION), o_u8(&o, M_SEEK), o_raw(&o, key, 16), o_u64(&o, pid), o_u8(&o, waits ? 1 : 0);
            for (int i = 0; i < k; i++) lan_peer_send(ids[i], o.p, o.n);
            free(o.p);
        }
        free(out);
        struct timespec ts = {0, 100 * 1000000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

// ------------------------------------------------------------------ PRUDP Lite
static PConn *conn_for(Ws *w, uint8_t vport, bool make) {
    for (int i = 0; i < NVPORT; i++)
        if (w->c[i].used && w->c[i].vport == vport) return &w->c[i];
    if (!make) return NULL;
    for (int i = 0; i < NVPORT; i++)
        if (!w->c[i].used) {
            memset(&w->c[i], 0, sizeof w->c[i]);
            w->c[i].used = true, w->c[i].vport = vport;
            return &w->c[i];
        }
    return NULL;
}

static void lite_packet(Ws *w, const uint8_t *p, size_t optn, size_t payn) {
    uint8_t src = p[5], dst = p[6], frag = p[7];
    uint16_t tf = (uint16_t)(p[8] | p[9] << 8), seq = (uint16_t)(p[10] | p[11] << 8);
    int type = tf & 0xf, flags = tf >> 4;
    const uint8_t *opt = p + 12, *pay = p + 12 + optn;
    PConn *c = conn_for(w, src, type == T_SYN);
    if (!c) return;
    c->server_vport = dst;
    if (flags & F_ACK || flags & F_MULTI_ACK) return;  // (acks of ours: TCP is reliable, nothing to resend)
    uint32_t sup = 0;
    for (size_t i = 0; i + 2 <= optn;) {
        uint8_t id = opt[i], len = opt[i + 1];
        if (i + 2 + len > optn) break;
        if (id == 0 && len == 4) sup = (uint32_t)opt[i + 2] | (uint32_t)opt[i + 3] << 8 | (uint32_t)opt[i + 4] << 16 | (uint32_t)opt[i + 5] << 24;
        i += 2 + (size_t)len;
    }
    switch (type) {
    case T_SYN: {
        uint8_t minor = (uint8_t)sup < 5 ? (uint8_t)sup : 5;
        c->minor = minor, c->seq_out = 1;
        uint8_t o[2 + 4 + 2 + 16] = {0, 4, minor, 0, 0, 0, 1, 16};
        rand_bytes(o + 8, 16);
        lite_send(w, c, T_SYN, F_ACK | F_HAS_SIZE, seq, 0, o, sizeof o, NULL, 0);
        break;
    }
    case T_CONNECT: {
        uint8_t o[6] = {0, 4, c->minor, 0, 0, 0};
        Out b = {0};
        if (dst == 2) {  // the secure server: Buffer ticket, Buffer request (pid, cid, check value), answer check + 1
            In r = {pay, payn, 0, false};
            uint32_t tn, qn;
            i_buf(&r, &tn);
            const uint8_t *q = i_buf(&r, &qn);
            uint32_t check = 0;
            if (q && qn >= 16 + 16) {
                uint8_t plain[64];
                size_t k = qn - 16 < sizeof plain ? qn - 16 : sizeof plain;
                memcpy(plain, q, k);
                rc4(N.session_key, 32, plain, k);
                In pr = {plain, k, 0, false};
                i_u64(&pr), i_u32(&pr);
                check = i_u32(&pr);
            }
            o_u32(&b, 4), o_u32(&b, check + 1);
            c->secure = true;
        }
        lite_send(w, c, T_CONNECT, F_ACK | F_HAS_SIZE, seq, 0, o, sizeof o, b.p, b.n);
        free(b.p);
        break;
    }
    case T_DATA:
        if (flags & F_NEED_ACK) lite_send(w, c, T_DATA, F_ACK | F_HAS_SIZE, seq, frag, NULL, 0, NULL, 0);
        o_raw(&c->frag, pay, payn);
        if (!frag) {
            rmc_request(w, c, c->frag.p, c->frag.n);
            c->frag.n = 0;
        }
        break;
    case T_PING:
        if (flags & F_NEED_ACK) lite_send(w, c, T_PING, F_ACK | F_HAS_SIZE, seq, 0, NULL, 0, NULL, 0);
        break;
    case T_DISCONNECT:
        for (int i = 0; i < 3; i++) lite_send(w, c, T_DISCONNECT, F_ACK | F_HAS_SIZE, seq, 0, NULL, 0, NULL, 0);
        pthread_mutex_lock(&N.mu);
        if (N.game == w && N.game_c == c) N.game = NULL, leave_session("disconnected");
        pthread_mutex_unlock(&N.mu);
        free(c->frag.p);
        memset(c, 0, sizeof *c);
        break;
    }
}
static void lite_stream(Ws *w, Out *in) {  // the bytes of binary frames: whole packets
    size_t off = 0;
    while (in->n - off >= 12) {
        const uint8_t *p = in->p + off;
        if (p[0] != 0x80) { LOG("[nex] not a PRUDP Lite packet (%02x)\n", p[0]); off = in->n; break; }
        size_t optn = p[1], payn = (size_t)(p[2] | p[3] << 8);
        if (in->n - off < 12 + optn + payn) break;
        lite_packet(w, p, optn, payn);
        off += 12 + optn + payn;
    }
    memmove(in->p, in->p + off, in->n - off);
    in->n -= off;
}

// ------------------------------------------------------------------ the WebSocket
static int ws_fill(Ws *w, size_t need) {  // 1 ok, 0 closed
    while (w->rn < need) {
        if (w->rcap < need) w->rcap = need * 2, w->rb = realloc(w->rb, w->rcap);
        int k = recv(w->s, (char *)w->rb + w->rn, (int)(w->rcap - w->rn), 0);
        if (k > 0) { w->rn += (size_t)k; continue; }
        if (k < 0 && HSOCK_WOULDBLOCK(hsock_err())) {
            hpollfd pf = {.fd = w->s, .events = POLLIN};
            hpoll(&pf, 1, 500);
            continue;
        }
        return 0;
    }
    return 1;
}
static void ws_consume(Ws *w, size_t n) { memmove(w->rb, w->rb + n, w->rn - n), w->rn -= n; }

static bool ws_handshake(Ws *w) {
    char *end = NULL;
    while (!end) {  // the HTTP request, up to its empty line
        if (w->rn > 16384 || !ws_fill(w, w->rn + 1)) return false;
        if (w->rn + 1 > w->rcap) w->rcap = w->rn + 64, w->rb = realloc(w->rb, w->rcap);
        w->rb[w->rn] = 0;
        end = strstr((char *)w->rb, "\r\n\r\n");
    }
    char *req = (char *)w->rb;
    size_t hn = (size_t)(end - req) + 4;
    char key[64] = "", *k = strstr(req, "Sec-WebSocket-Key:");
    if (!k) k = strstr(req, "sec-websocket-key:");
    if (k) sscanf(k + 18, " %63[^\r\n ]", key);
    bool proto = strstr(req, "NEX") != NULL;
    char acc[32], resp[384];
    ws_accept_key(key, acc);
    int n = snprintf(resp, sizeof resp,
                     "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Accept: %s\r\n%s\r\n",
                     acc, proto ? "Sec-WebSocket-Protocol: NEX\r\n" : "");
    ws_consume(w, hn);
    return sock_send_all(w->s, (const uint8_t *)resp, (size_t)n);
}

static void *ws_thread(void *arg) {
    Ws *w = arg;
    Out msg = {0}, stream = {0};
    LOG("[nex] the game connects\n");
    if (ws_handshake(w)) {
        while (!w->dead && ws_fill(w, 2)) {
            uint8_t b0 = w->rb[0], b1 = w->rb[1];
            size_t hn = 2, len = b1 & 0x7f;
            if (len == 126) { if (!ws_fill(w, 4)) break; len = (size_t)w->rb[2] << 8 | w->rb[3], hn = 4; }
            else if (len == 127) {
                if (!ws_fill(w, 10)) break;
                len = 0;
                for (int i = 0; i < 8; i++) len = len << 8 | w->rb[2 + i];
                hn = 10;
            }
            if (len > (16u << 20)) break;
            uint8_t mask[4] = {0};
            if (b1 & 0x80) {
                if (!ws_fill(w, hn + 4)) break;
                memcpy(mask, w->rb + hn, 4), hn += 4;
            }
            if (!ws_fill(w, hn + len)) break;
            uint8_t *d = w->rb + hn;
            for (size_t i = 0; i < len; i++) d[i] ^= mask[i & 3];
            int op = b0 & 0xf;
            if (op == 8) { ws_consume(w, hn + len); break; }
            if (op == 9) {  // ping -> pong
                uint8_t h[2] = {0x8A, (uint8_t)(len < 126 ? len : 0)};
                pthread_mutex_lock(&w->smu);
                sock_send_all(w->s, h, 2), sock_send_all(w->s, d, len < 126 ? len : 0);
                pthread_mutex_unlock(&w->smu);
            } else if (op == 0 || op == 1 || op == 2) {
                o_raw(&msg, d, len);
                if (b0 & 0x80) {
                    o_raw(&stream, msg.p, msg.n), msg.n = 0;
                    lite_stream(w, &stream);
                }
            }
            ws_consume(w, hn + len);
        }
    }
    LOG("[nex] the game's connection closed\n");
    pthread_mutex_lock(&N.mu);
    if (N.game == w) N.game = NULL, leave_session("connection closed");
    pthread_mutex_unlock(&N.mu);
    pthread_mutex_lock(&w->smu);  // (a send of the matchmaking thread's ends first)
    pthread_mutex_unlock(&w->smu);
    hsock_close(w->s);
    for (int i = 0; i < NVPORT; i++) free(w->c[i].frag.p);
    pthread_mutex_destroy(&w->smu);
    free(msg.p), free(stream.p), free(w->rb), free(w);
    return NULL;
}

static void *accept_thread(void *arg) {
    (void)arg;
    for (;;) {
        hsock_t s = accept(N.lsock, NULL, NULL);
        if (s == HSOCK_BAD) {
            hpollfd pf = {.fd = N.lsock, .events = POLLIN};
            hpoll(&pf, 1, 1000);
            continue;
        }
        hsock_nonblock(s, true);
        Ws *w = calloc(1, sizeof *w);
        w->s = s;
        pthread_mutexattr_t ma;
        pthread_mutexattr_init(&ma);
        pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&w->smu, &ma);
        pthread_mutexattr_destroy(&ma);
        pthread_t th;
        pthread_create(&th, NULL, ws_thread, w);
        pthread_detach(th);
    }
    return NULL;
}

static hsock_t local_socket(int type, uint16_t *port) {
    hsock_t s = socket(AF_INET, type, type == SOCK_STREAM ? IPPROTO_TCP : IPPROTO_UDP);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(0x7f000001);
    hsocklen_t al = sizeof a;
    if (s == HSOCK_BAD) return s;
    if (bind(s, (struct sockaddr *)&a, sizeof a) || (type == SOCK_STREAM && listen(s, 8)) ||
        getsockname(s, (struct sockaddr *)&a, &al)) {
        hsock_close(s);
        return HSOCK_BAD;
    }
    hsock_nonblock(s, true);
    *port = ntohs(a.sin_port);
    return s;
}

// ------------------------------------------------------------------ the UDP servers (NAT check, ...)
// NAT check (nncs1/nncs2, UDP 10025/10125 and 33334/33335): the game learns its address and how its NAT behaves.
// Here there is no NAT (online play is IPv6): an answer with the address it came from as the other players see it
// (the made-up 10.250.x.y, services/nexnet.c). Each server address the game uses gets its own local socket, so an
// answer comes from the address the game expects.
typedef struct { hsock_t s; uint16_t lp; char host[96]; uint16_t port; } UdpEnd;
static UdpEnd U[12];
static int nU;

static UdpEnd *udp_end(const char *host, uint16_t port) {  // (N.mu held)
    for (int i = 0; i < nU; i++)
        if (U[i].port == port && !strcmp(U[i].host, host)) return &U[i];
    if (nU == 12) return NULL;
    UdpEnd *e = &U[nU];
    e->s = local_socket(SOCK_DGRAM, &e->lp);
    if (e->s == HSOCK_BAD) return NULL;
    snprintf(e->host, sizeof e->host, "%s", host);
    e->port = port;
    nU++;
    return e;
}

static void *udp_thread(void *arg) {
    (void)arg;
    uint8_t b[1500];
    for (;;) {
        hpollfd pf[12];
        UdpEnd ends[12];
        pthread_mutex_lock(&N.mu);
        int n = nU;
        memcpy(ends, U, sizeof ends);
        pthread_mutex_unlock(&N.mu);
        for (int i = 0; i < n; i++) pf[i].fd = ends[i].s, pf[i].events = POLLIN, pf[i].revents = 0;
        if (!n || hpoll(pf, n, 200) <= 0) {
            if (!n) { struct timespec ts = {0, 200 * 1000000}; nanosleep(&ts, NULL); }
            continue;
        }
        for (int k = 0; k < n; k++) {
            if (!(pf[k].revents & POLLIN)) continue;
            struct sockaddr_in from;
            hsocklen_t fl = sizeof from;
            int m = recvfrom(ends[k].s, (char *)b, sizeof b, 0, (struct sockaddr *)&from, &fl);
            if (m <= 0) continue;
            char what[140];
            snprintf(what, sizeof what, "udp to %s:%u", ends[k].host, ends[k].port);
            if (m != 16 || strncmp(ends[k].host, "nncs", 4)) { hexdump(what, b, (size_t)m); continue; }
            uint32_t type = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
            uint16_t port = ntohs(from.sin_port);
            uint32_t ip = ntohl(nexnet_own_ip());
            if (ends[k].port == 33334 && type == 0) {  // (from the game's Pia socket: its port into the public URL)
                char u[40];
                snprintf(u, sizeof u, "prudp:/port=%u", port);
                pthread_mutex_lock(&N.mu);
                public_url_update(u);
                pthread_mutex_unlock(&N.mu);
            }
            uint8_t r[16];
            memcpy(r, b, 16);
            r[4] = 0, r[5] = 0, r[6] = (uint8_t)(port >> 8), r[7] = (uint8_t)port;
            r[8] = (uint8_t)(ip >> 24), r[9] = (uint8_t)(ip >> 16), r[10] = (uint8_t)(ip >> 8), r[11] = (uint8_t)ip;
            // 2: from another address and port, 3 / 102: from another port; else from where it went
            hsock_t via = ends[k].s;
            if (type == 2 || type == 3 || type == 102) {
                char h[96];
                snprintf(h, sizeof h, "%s", ends[k].host);
                if (type == 2) h[4] = h[4] == '1' ? '2' : '1';  // (nncs1 <-> nncs2)
                uint16_t p2 = ends[k].port == 10025 ? 10125 : ends[k].port == 10125 ? 10025 : ends[k].port == 33334 ? 33335 : 33334;
                pthread_mutex_lock(&N.mu);
                UdpEnd *e = udp_end(h, p2);
                if (e) via = e->s;
                pthread_mutex_unlock(&N.mu);
            }
            {
                char hx[2][40];
                for (int q = 0; q < 16; q++) snprintf(hx[0] + 2 * q, 3, "%02x", b[q]), snprintf(hx[1] + 2 * q, 3, "%02x", r[q]);
                LOG("[nex] nat check type %u at %s:%u: %s -> %s\n", type, ends[k].host, ends[k].port, hx[0], hx[1]);
            }
            sendto(via, (const char *)r, 16, 0, (struct sockaddr *)&from, fl);
        }
    }
    return NULL;
}

static bool nex_start(void) {
    pthread_mutex_lock(&N.mu);
    bool first = !N.started;
    if (first) {
        N.started = true;
        N.lsock = local_socket(SOCK_STREAM, &N.port);
        pthread_t th;
        if (N.lsock != HSOCK_BAD) {
            pthread_create(&th, NULL, accept_thread, NULL);
            pthread_detach(th);
            pthread_create(&th, NULL, mm_thread, NULL);
            pthread_detach(th);
            LOG("[nex] game server on 127.0.0.1:%u\n", N.port);
        } else LOG("[nex] can't start the game server\n");
        pthread_create(&th, NULL, udp_thread, NULL);
        pthread_detach(th);
    }
    bool ok = N.port != 0;
    pthread_mutex_unlock(&N.mu);
    if (first) lan_start();  // (the other players' messages: ldn.c's sockets)
    return ok;
}

uint16_t nex_local_port(const char *host, uint16_t port) {
    if (!g_settings.online || !nex_start()) return 0;
    pthread_mutex_lock(&N.mu);
    uint16_t lp = 0;
    if (!strncmp(host, "nncs", 4) || strstr(host, ".p.srv.")) {  // UDP
        UdpEnd *e = udp_end(host, port);
        lp = e ? e->lp : 0;
    } else lp = N.port;
    if (lp) {
        int i = 0;
        while (i < N.nowner && N.owner[i].lp != lp) i++;
        if (i == N.nowner && N.nowner < 16) N.nowner++;
        if (i < 16) N.owner[i].lp = lp, N.owner[i].port = port, snprintf(N.owner[i].host, sizeof N.owner[i].host, "%s", host);
    }
    pthread_mutex_unlock(&N.mu);
    return lp;
}
bool nex_local_owner(uint16_t local_port, char *host, size_t n, uint16_t *port) {
    pthread_mutex_lock(&N.mu);
    bool ok = false;
    for (int i = 0; i < nU && !ok; i++)  // (UDP servers: also those only answering from another address)
        if (U[i].lp == local_port) snprintf(host, n, "%s", U[i].host), *port = U[i].port, ok = true;
    for (int i = 0; i < N.nowner && !ok; i++)
        if (N.owner[i].lp == local_port) snprintf(host, n, "%s", N.owner[i].host), *port = N.owner[i].port, ok = true;
    pthread_mutex_unlock(&N.mu);
    return ok;
}
