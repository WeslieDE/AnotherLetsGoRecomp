// Minimal WebSocket client (runtime/ws.h). Everything runs on non-blocking sockets with poll and a deadline.
// TLS: OpenSSL loaded at run time with dlopen (POSIX; no headers or link dependency, the AppImage runs on any distro)
// or SChannel (Windows, certificates checked against the Windows store).
#include "ws.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#endif
#ifdef _WIN32
#define SECURITY_WIN32
#define Service WsWinService  // (ntsecapi.h's enum value clashes with the runtime's Service type)
#include <schannel.h>
#include <security.h>
#include <sspi.h>
#undef Service
#else
#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#endif

#ifdef WS_TEST
#define LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#include "hle.h"
#endif
#include "net_compat.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define WS_MAX_MSG (16u << 20)
#define WS_HDR_MAX 16384

// ------------------------------------------------------------------ small helpers
static int64_t now_ms(void) {
#ifdef _WIN32
    return (int64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}
static int remaining(int64_t deadline) {
    int64_t r = deadline - now_ms();
    return r < 0 ? 0 : r > 0x7fffffff ? 0x7fffffff : (int)r;
}
static void seterr(char *err, int errlen, const char *fmt, ...) {
    if (!err || errlen <= 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, (size_t)errlen, fmt, ap);
    va_end(ap);
}
static void random_bytes(void *p, size_t n) {
    uint8_t *b = p;
    size_t got = 0;
#ifdef _WIN32
    for (; got + 4 <= n; got += 4) {
        unsigned int v;
        if (rand_s(&v)) break;
        memcpy(b + got, &v, 4);
    }
    if (got + 4 > n && got < n) {
        unsigned int v;
        if (!rand_s(&v)) { memcpy(b + got, &v, n - got); got = n; }
    }
#else
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) { got = fread(b, 1, n, f); fclose(f); }
#endif
    static unsigned ctr;  // last resort only
    for (; got < n; got++) b[got] = (uint8_t)(now_ms() * 2654435761u + (++ctr) * 40503u + got);
}

// SHA-1 (Sec-WebSocket-Accept, runtime/hle/coop.c's HMAC) and base64
void ws_sha1(const uint8_t *d, size_t n, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    uint8_t buf[2048];  // (inputs here are up to ~1.5 KB: a co-op message with the HMAC's key block)
    size_t pl = ((n + 8) / 64 + 1) * 64;
    if (pl > sizeof buf) { memset(out, 0, 20); return; }
    memset(buf, 0, pl);
    memcpy(buf, d, n);
    buf[n] = 0x80;
    uint64_t bits = (uint64_t)n * 8;
    for (int i = 0; i < 8; i++) buf[pl - 1 - i] = (uint8_t)(bits >> (8 * i));
    for (size_t off = 0; off < pl; off += 64) {
        const uint8_t *blk = buf + off;
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)blk[4 * i] << 24 | (uint32_t)blk[4 * i + 1] << 16 | (uint32_t)blk[4 * i + 2] << 8 | blk[4 * i + 3];
        for (int i = 16; i < 80; i++) {
            uint32_t x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
            w[i] = x << 1 | x >> 31;
        }
        uint32_t a = h[0], b = h[1], c = h[2], dd = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) f = (b & c) | (~b & dd), k = 0x5A827999;
            else if (i < 40) f = b ^ c ^ dd, k = 0x6ED9EBA1;
            else if (i < 60) f = (b & c) | (b & dd) | (c & dd), k = 0x8F1BBCDC;
            else f = b ^ c ^ dd, k = 0xCA62C1D6;
            uint32_t t = (a << 5 | a >> 27) + f + e + k + w[i];
            e = dd, dd = c, c = b << 30 | b >> 2, b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += dd, h[4] += e;
    }
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < 4; j++) out[4 * i + j] = (uint8_t)(h[i] >> (24 - 8 * j));
}
static void base64(const uint8_t *d, size_t n, char *out) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)d[i] << 16 | (i + 1 < n ? (uint32_t)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        out[o++] = T[v >> 18 & 63];
        out[o++] = T[v >> 12 & 63];
        out[o++] = i + 1 < n ? T[v >> 6 & 63] : '=';
        out[o++] = i + 2 < n ? T[v & 63] : '=';
    }
    out[o] = 0;
}

// (the in-process server's handshake, runtime/nex.c)
void ws_accept_key(const char *key, char out[32]) {
    char in[128];
    uint8_t h[20];
    snprintf(in, sizeof in, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    ws_sha1((const uint8_t *)in, strlen(in), h);
    base64(h, 20, out);
}

// ------------------------------------------------------------------ the connection
struct WsConn {
    hsock_t s;
    bool closed;
    bool tls;
    uint8_t *rb;  // received (decrypted) bytes: [rpos, rlen)
    size_t rpos, rlen, rcap;
    uint8_t *msg;  // the message being reassembled
    size_t mlen, mcap;
    int mop;  // its opcode (1 text, 2 binary), 0 = none
    char host[256];
#ifdef _WIN32
    CredHandle cred;
    CtxtHandle ctx;
    bool have_cred, have_ctx;
    SecPkgContext_StreamSizes sizes;
    uint8_t *enc;  // received, still encrypted
    size_t elen, ecap;
    uint8_t *dec;  // decrypted, not yet handed out
    size_t dpos, dlen, dcap;
#else
    void *ssl;
#endif
};

// ---- raw socket I/O with a deadline
static bool wait_fd(hsock_t s, short ev, int ms) {  // true = ready
    hpollfd p;
    memset(&p, 0, sizeof p);
    p.fd = s;
    p.events = ev;
    for (;;) {
        int r = hpoll(&p, 1, ms);
        if (r > 0) return true;
        if (r == 0) return false;
#ifndef _WIN32
        if (errno == EINTR) continue;
#endif
        return true;  // error: let the next recv/send report it
    }
}
// >0 bytes, 0 = timeout, -1 = closed/error
static int raw_recv(hsock_t s, void *buf, size_t n, int64_t deadline) {
    for (;;) {
        int r = (int)recv(s, (char *)buf, (int)(n > 0x40000000 ? 0x40000000 : n), 0);
        if (r > 0) return r;
        if (r == 0) return -1;
        int e = hsock_err();
        if (!HSOCK_WOULDBLOCK(e)) {
#ifndef _WIN32
            if (e == EINTR) continue;
#endif
            return -1;
        }
        int rem = remaining(deadline);
        if (!wait_fd(s, POLLIN, rem)) return 0;
    }
}
static int raw_send_all(hsock_t s, const uint8_t *p, size_t n, int64_t deadline) {
    while (n) {
        int r = (int)send(s, (const char *)p, (int)(n > 0x40000000 ? 0x40000000 : n), MSG_NOSIGNAL);
        if (r > 0) { p += r; n -= (size_t)r; continue; }
        int e = hsock_err();
        if (r < 0 && HSOCK_WOULDBLOCK(e)) {
            if (!wait_fd(s, POLLOUT, remaining(deadline)) && remaining(deadline) == 0) return -1;
            continue;
        }
#ifndef _WIN32
        if (r < 0 && e == EINTR) continue;
#endif
        return -1;
    }
    return 0;
}

// ------------------------------------------------------------------ TLS: OpenSSL via dlopen (POSIX)
#ifndef _WIN32
typedef struct {
    void *(*TLS_client_method)(void);
    void *(*SSL_CTX_new)(const void *);
    int (*SSL_CTX_set_default_verify_paths)(void *);
    int (*SSL_CTX_load_verify_locations)(void *, const char *, const char *);
    void (*SSL_CTX_set_verify)(void *, int, void *);
    void *(*SSL_new)(void *);
    int (*SSL_set_fd)(void *, int);
    long (*SSL_ctrl)(void *, int, long, void *);
    int (*SSL_set1_host)(void *, const char *);
    int (*SSL_connect)(void *);
    int (*SSL_read)(void *, void *, int);
    int (*SSL_write)(void *, const void *, int);
    int (*SSL_pending)(const void *);
    int (*SSL_get_error)(const void *, int);
    int (*SSL_shutdown)(void *);
    void (*SSL_free)(void *);
    void (*SSL_CTX_free)(void *);
    long (*SSL_get_verify_result)(const void *);
    void (*ERR_clear_error)(void);
    unsigned long (*ERR_get_error)(void);
    void (*ERR_error_string_n)(unsigned long, char *, size_t);
} Ossl;

static Ossl g_ossl;
static void *g_ctx;
static char g_ossl_err[160] = "not initialised";
static pthread_once_t g_once = PTHREAD_ONCE_INIT;

static void ossl_init(void) {
    static const char *const ssl_names[] = {"libssl.so.3", "libssl.so", "libssl.so.1.1"};
    static const char *const cry_names[] = {"libcrypto.so.3", "libcrypto.so", "libcrypto.so.1.1"};
    void *hs = NULL, *hc = NULL;
    for (int i = 0; i < 3 && !(hs && hc); i++) {
        if (hs) dlclose(hs);
        if (hc) dlclose(hc);
        hs = dlopen(ssl_names[i], RTLD_NOW | RTLD_LOCAL);
        hc = dlopen(cry_names[i], RTLD_NOW | RTLD_LOCAL);
    }
    if (!hs || !hc) {
        snprintf(g_ossl_err, sizeof g_ossl_err, "OpenSSL (libssl/libcrypto) not found, wss:// unavailable");
        return;
    }
    Ossl o;
    memset(&o, 0, sizeof o);
#define LS(n) (*(void **)&o.n = dlsym(hs, #n))
#define LC(n) (*(void **)&o.n = dlsym(hc, #n))
    LS(TLS_client_method), LS(SSL_CTX_new), LS(SSL_CTX_set_default_verify_paths), LS(SSL_CTX_load_verify_locations);
    LS(SSL_CTX_set_verify), LS(SSL_new), LS(SSL_set_fd), LS(SSL_ctrl), LS(SSL_set1_host), LS(SSL_connect);
    LS(SSL_read), LS(SSL_write), LS(SSL_pending), LS(SSL_get_error), LS(SSL_shutdown), LS(SSL_free);
    LS(SSL_CTX_free), LS(SSL_get_verify_result);
    LC(ERR_clear_error), LC(ERR_get_error), LC(ERR_error_string_n);
#undef LS
#undef LC
    if (!o.TLS_client_method || !o.SSL_CTX_new || !o.SSL_CTX_set_default_verify_paths || !o.SSL_CTX_load_verify_locations ||
        !o.SSL_CTX_set_verify || !o.SSL_new || !o.SSL_set_fd || !o.SSL_ctrl || !o.SSL_set1_host || !o.SSL_connect ||
        !o.SSL_read || !o.SSL_write || !o.SSL_pending || !o.SSL_get_error || !o.SSL_shutdown || !o.SSL_free ||
        !o.SSL_CTX_free || !o.SSL_get_verify_result || !o.ERR_clear_error || !o.ERR_get_error || !o.ERR_error_string_n) {
        snprintf(g_ossl_err, sizeof g_ossl_err, "OpenSSL found but too old/incompatible, wss:// unavailable");
        return;
    }
    void *ctx = o.SSL_CTX_new(o.TLS_client_method());
    if (!ctx) {
        snprintf(g_ossl_err, sizeof g_ossl_err, "SSL_CTX_new failed");
        return;
    }
    o.SSL_CTX_set_default_verify_paths(ctx);
    static const char *const bundles[] = {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
                                          "/etc/ssl/cert.pem", "/etc/ssl/ca-bundle.pem",
                                          "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem"};
    for (size_t i = 0; i < sizeof bundles / sizeof *bundles; i++)
        if (access(bundles[i], R_OK) == 0 && o.SSL_CTX_load_verify_locations(ctx, bundles[i], NULL) == 1) break;
    o.SSL_CTX_set_verify(ctx, 1 /* SSL_VERIFY_PEER */, NULL);
    g_ossl = o;
    g_ctx = ctx;
    g_ossl_err[0] = 0;
    // a write to a closed connection must be an error, not the default SIGPIPE death
    struct sigaction sa;
    if (sigaction(SIGPIPE, NULL, &sa) == 0 && sa.sa_handler == SIG_DFL) signal(SIGPIPE, SIG_IGN);
}

static bool tls_connect(WsConn *c, int64_t deadline, char *err, int errlen) {
    pthread_once(&g_once, ossl_init);
    if (!g_ctx) { seterr(err, errlen, "%s", g_ossl_err); return false; }
    const Ossl *o = &g_ossl;
    void *ssl = o->SSL_new(g_ctx);
    if (!ssl) { seterr(err, errlen, "SSL_new failed"); return false; }
    o->SSL_set_fd(ssl, (int)c->s);
    o->SSL_ctrl(ssl, 55 /* SSL_CTRL_SET_TLSEXT_HOSTNAME */, 0 /* host_name */, c->host);
    o->SSL_set1_host(ssl, c->host);
    for (;;) {
        o->ERR_clear_error();
        int r = o->SSL_connect(ssl);
        if (r == 1) break;
        int e = o->SSL_get_error(ssl, r);
        if (e == 2 || e == 3) {  // WANT_READ / WANT_WRITE
            int rem = remaining(deadline);
            if (rem == 0 || !wait_fd(c->s, e == 2 ? POLLIN : POLLOUT, rem)) {
                seterr(err, errlen, "TLS handshake timed out");
                o->SSL_free(ssl);
                return false;
            }
            continue;
        }
        char es[120] = "";
        unsigned long ec = o->ERR_get_error();
        if (ec) o->ERR_error_string_n(ec, es, sizeof es);
        long vr = o->SSL_get_verify_result(ssl);
        seterr(err, errlen, "TLS handshake failed: %s%s(verify result %ld)", es, es[0] ? " " : "", vr);
        LOG("[ws] TLS error for %s: %s (verify %ld)\n", c->host, es, vr);
        o->SSL_free(ssl);
        return false;
    }
    c->ssl = ssl;
    return true;
}
static int tls_read(WsConn *c, void *buf, size_t n, int64_t deadline) {
    const Ossl *o = &g_ossl;
    for (;;) {
        o->ERR_clear_error();
        int r = o->SSL_read(c->ssl, buf, (int)(n > 0x40000000 ? 0x40000000 : n));
        if (r > 0) return r;
        int e = o->SSL_get_error(c->ssl, r);
        if (e != 2 && e != 3) return -1;
        int rem = remaining(deadline);
        if (!wait_fd(c->s, e == 2 ? POLLIN : POLLOUT, rem)) return 0;
    }
}
static int tls_send_all(WsConn *c, const uint8_t *p, size_t n, int64_t deadline) {
    const Ossl *o = &g_ossl;
    while (n) {
        o->ERR_clear_error();
        int r = o->SSL_write(c->ssl, p, (int)(n > 0x40000000 ? 0x40000000 : n));
        if (r > 0) { p += r; n -= (size_t)r; continue; }
        int e = o->SSL_get_error(c->ssl, r);
        if (e != 2 && e != 3) return -1;
        if (!wait_fd(c->s, e == 2 ? POLLIN : POLLOUT, remaining(deadline)) && remaining(deadline) == 0) return -1;
    }
    return 0;
}
static void tls_free(WsConn *c) {
    if (!c->ssl) return;
    g_ossl.ERR_clear_error();
    g_ossl.SSL_shutdown(c->ssl);
    g_ossl.SSL_free(c->ssl);
    c->ssl = NULL;
}

// ------------------------------------------------------------------ TLS: SChannel (Windows)
#else
#ifndef SCH_USE_STRONG_CRYPTO
#define SCH_USE_STRONG_CRYPTO 0x00400000
#endif
#ifndef SCH_CRED_NO_DEFAULT_CREDS
#define SCH_CRED_NO_DEFAULT_CREDS 0x00000010
#endif

static bool buf_reserve(uint8_t **p, size_t *cap, size_t need) {
    if (*cap >= need) return true;
    size_t nc = *cap ? *cap : 4096;
    while (nc < need) nc *= 2;
    uint8_t *np = realloc(*p, nc);
    if (!np) return false;
    *p = np;
    *cap = nc;
    return true;
}
// more encrypted bytes from the socket: >0, 0 timeout, -1 error
static int enc_more(WsConn *c, int64_t deadline) {
    if (!buf_reserve(&c->enc, &c->ecap, c->elen + 8192)) return -1;
    int r = raw_recv(c->s, c->enc + c->elen, c->ecap - c->elen, deadline);
    if (r > 0) c->elen += (size_t)r;
    return r;
}
static bool tls_connect(WsConn *c, int64_t deadline, char *err, int errlen) {
    SCHANNEL_CRED sc;
    memset(&sc, 0, sizeof sc);
    sc.dwVersion = SCHANNEL_CRED_VERSION;
    sc.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;  // (not SCH_CRED_MANUAL_CRED_VALIDATION)
    SECURITY_STATUS st = AcquireCredentialsHandleA(NULL, (SEC_CHAR *)"Microsoft Unified Security Protocol Provider",
                                                   SECPKG_CRED_OUTBOUND, NULL, &sc, NULL, NULL, &c->cred, NULL);
    if (st != SEC_E_OK) { seterr(err, errlen, "SChannel credentials failed (0x%lx)", (unsigned long)st); return false; }
    c->have_cred = true;

    const DWORD flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY |
                        ISC_RET_EXTENDED_ERROR | ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM;
    DWORD attrs = 0;
    bool first = true, need_more = false;
    for (;;) {
        if (need_more) {
            int r = enc_more(c, deadline);
            if (r == 0) { seterr(err, errlen, "TLS handshake timed out"); return false; }
            if (r < 0) { seterr(err, errlen, "TLS handshake: connection closed"); return false; }
        }
        SecBuffer in[2], out[1];
        bool had_input = !first;
        in[1].pvBuffer = NULL, in[1].cbBuffer = 0, in[1].BufferType = SECBUFFER_EMPTY;
        SecBufferDesc ind, outd;
        out[0].pvBuffer = NULL, out[0].cbBuffer = 0, out[0].BufferType = SECBUFFER_TOKEN;
        outd.ulVersion = SECBUFFER_VERSION, outd.cBuffers = 1, outd.pBuffers = out;
        if (first) {
            st = InitializeSecurityContextA(&c->cred, NULL, (SEC_CHAR *)c->host, flags, 0, 0, NULL, 0, &c->ctx, &outd,
                                            &attrs, NULL);
            first = false;
        } else {
            in[0].pvBuffer = c->enc, in[0].cbBuffer = (ULONG)c->elen, in[0].BufferType = SECBUFFER_TOKEN;
            in[1].pvBuffer = NULL, in[1].cbBuffer = 0, in[1].BufferType = SECBUFFER_EMPTY;
            ind.ulVersion = SECBUFFER_VERSION, ind.cBuffers = 2, ind.pBuffers = in;
            st = InitializeSecurityContextA(&c->cred, &c->ctx, (SEC_CHAR *)c->host, flags, 0, 0, &ind, 0, NULL, &outd,
                                            &attrs, NULL);
        }
        if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED || st == SEC_E_INCOMPLETE_MESSAGE || st == SEC_I_INCOMPLETE_CREDENTIALS)
            c->have_ctx = true;
        if (out[0].pvBuffer) {
            if (out[0].cbBuffer && raw_send_all(c->s, out[0].pvBuffer, out[0].cbBuffer, deadline) < 0) {
                FreeContextBuffer(out[0].pvBuffer);
                seterr(err, errlen, "TLS handshake: send failed");
                return false;
            }
            FreeContextBuffer(out[0].pvBuffer);
        }
        if (st == SEC_E_INCOMPLETE_MESSAGE) { need_more = true; continue; }
        if (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED) {
            // bytes after the consumed message stay for the next step / the data phase
            if (had_input) {
                size_t extra = (in[1].BufferType == SECBUFFER_EXTRA) ? in[1].cbBuffer : 0;
                if (extra) memmove(c->enc, c->enc + c->elen - extra, extra);
                c->elen = extra;
            }
            if (st == SEC_E_OK) break;
            need_more = c->elen == 0;
            continue;
        }
        seterr(err, errlen, "TLS handshake failed (SChannel 0x%lx%s)", (unsigned long)st,
               st == (SECURITY_STATUS)SEC_E_UNTRUSTED_ROOT || st == (SECURITY_STATUS)SEC_E_CERT_EXPIRED ||
                       st == (SECURITY_STATUS)SEC_E_WRONG_PRINCIPAL
                   ? ", certificate rejected"
                   : "");
        LOG("[ws] TLS error for %s: SChannel 0x%lx\n", c->host, (unsigned long)st);
        return false;
    }
    if (QueryContextAttributes(&c->ctx, SECPKG_ATTR_STREAM_SIZES, &c->sizes) != SEC_E_OK) {
        seterr(err, errlen, "SChannel: stream sizes unavailable");
        return false;
    }
    return true;
}
// >0 bytes, 0 timeout, -1 closed/error
static int tls_read(WsConn *c, void *buf, size_t n, int64_t deadline) {
    for (;;) {
        if (c->dpos < c->dlen) {
            size_t k = c->dlen - c->dpos < n ? c->dlen - c->dpos : n;
            memcpy(buf, c->dec + c->dpos, k);
            c->dpos += k;
            return (int)k;
        }
        c->dpos = c->dlen = 0;
        if (c->elen) {
            SecBuffer b[4];
            b[0].pvBuffer = c->enc, b[0].cbBuffer = (ULONG)c->elen, b[0].BufferType = SECBUFFER_DATA;
            for (int i = 1; i < 4; i++) b[i].pvBuffer = NULL, b[i].cbBuffer = 0, b[i].BufferType = SECBUFFER_EMPTY;
            SecBufferDesc d = {SECBUFFER_VERSION, 4, b};
            SECURITY_STATUS st = DecryptMessage(&c->ctx, &d, 0, NULL);
            if (st == SEC_E_OK) {
                SecBuffer *data = NULL, *extra = NULL;
                for (int i = 1; i < 4; i++) {
                    if (b[i].BufferType == SECBUFFER_DATA && !data) data = &b[i];
                    if (b[i].BufferType == SECBUFFER_EXTRA && !extra) extra = &b[i];
                }
                if (data && data->cbBuffer) {
                    if (!buf_reserve(&c->dec, &c->dcap, data->cbBuffer)) return -1;
                    memcpy(c->dec, data->pvBuffer, data->cbBuffer);
                    c->dlen = data->cbBuffer;
                }
                size_t ex = extra ? extra->cbBuffer : 0;
                if (ex) memmove(c->enc, c->enc + c->elen - ex, ex);
                c->elen = ex;
                continue;  // (a record without payload loops again)
            }
            if (st == SEC_I_CONTEXT_EXPIRED) return -1;
            if (st != SEC_E_INCOMPLETE_MESSAGE) return -1;  // (SEC_I_RENEGOTIATE and errors)
        }
        int r = enc_more(c, deadline);
        if (r <= 0) return r;
    }
}
static int tls_send_all(WsConn *c, const uint8_t *p, size_t n, int64_t deadline) {
    size_t hdr = c->sizes.cbHeader, trl = c->sizes.cbTrailer, mx = c->sizes.cbMaximumMessage;
    uint8_t *buf = malloc(hdr + mx + trl);
    if (!buf) return -1;
    int rc = 0;
    while (n && rc == 0) {
        size_t k = n < mx ? n : mx;
        memcpy(buf + hdr, p, k);
        SecBuffer b[4];
        b[0].pvBuffer = buf, b[0].cbBuffer = (ULONG)hdr, b[0].BufferType = SECBUFFER_STREAM_HEADER;
        b[1].pvBuffer = buf + hdr, b[1].cbBuffer = (ULONG)k, b[1].BufferType = SECBUFFER_DATA;
        b[2].pvBuffer = buf + hdr + k, b[2].cbBuffer = (ULONG)trl, b[2].BufferType = SECBUFFER_STREAM_TRAILER;
        b[3].pvBuffer = NULL, b[3].cbBuffer = 0, b[3].BufferType = SECBUFFER_EMPTY;
        SecBufferDesc d = {SECBUFFER_VERSION, 4, b};
        if (EncryptMessage(&c->ctx, 0, &d, 0) != SEC_E_OK) { rc = -1; break; }
        size_t total = (size_t)b[0].cbBuffer + b[1].cbBuffer + b[2].cbBuffer;
        if (raw_send_all(c->s, buf, total, deadline) < 0) rc = -1;
        p += k;
        n -= k;
    }
    free(buf);
    return rc;
}
static void tls_free(WsConn *c) {
    if (c->have_ctx) DeleteSecurityContext(&c->ctx);
    if (c->have_cred) FreeCredentialsHandle(&c->cred);
    c->have_ctx = c->have_cred = false;
    free(c->enc);
    free(c->dec);
    c->enc = c->dec = NULL;
}
#endif

// ---- transport dispatch
static int tr_read(WsConn *c, void *buf, size_t n, int64_t deadline) {
    return c->tls ? tls_read(c, buf, n, deadline) : raw_recv(c->s, buf, n, deadline);
}
static int tr_send_all(WsConn *c, const uint8_t *p, size_t n, int64_t deadline) {
    return c->tls ? tls_send_all(c, p, n, deadline) : raw_send_all(c->s, p, n, deadline);
}

// ------------------------------------------------------------------ receive buffer
// reads some more bytes into rb; >0, 0 timeout, -1 error
static int rb_more(WsConn *c, int64_t deadline) {
    if (c->rpos == c->rlen) c->rpos = c->rlen = 0;
    if (c->rcap - c->rlen < 4096) {
        if (c->rpos) {
            memmove(c->rb, c->rb + c->rpos, c->rlen - c->rpos);
            c->rlen -= c->rpos;
            c->rpos = 0;
        }
        if (c->rcap - c->rlen < 4096) {
            size_t nc = c->rcap ? c->rcap * 2 : 8192;
            uint8_t *np = realloc(c->rb, nc);
            if (!np) return -1;
            c->rb = np;
            c->rcap = nc;
        }
    }
    int r = tr_read(c, c->rb + c->rlen, c->rcap - c->rlen, deadline);
    if (r > 0) c->rlen += (size_t)r;
    return r;
}
// at least need bytes available: 1, 0 timeout, -1 error
static int rb_fill(WsConn *c, size_t need, int64_t deadline) {
    while (c->rlen - c->rpos < need) {
        int r = rb_more(c, deadline);
        if (r <= 0) return r;
    }
    return 1;
}

// ------------------------------------------------------------------ framing
// one masked client frame
static int send_frame(WsConn *c, int op, const void *data, size_t n, int timeout_ms) {
    if (c->closed) return -1;
    uint8_t *f = malloc(n + 14);
    if (!f) return -1;
    size_t h = 0;
    f[h++] = (uint8_t)(0x80 | op);
    if (n < 126) f[h++] = (uint8_t)(0x80 | n);
    else if (n <= 0xffff) { f[h++] = 0x80 | 126; f[h++] = (uint8_t)(n >> 8); f[h++] = (uint8_t)n; }
    else {
        f[h++] = 0x80 | 127;
        for (int i = 7; i >= 0; i--) f[h++] = (uint8_t)((uint64_t)n >> (8 * i));
    }
    uint8_t key[4];
    random_bytes(key, 4);
    memcpy(f + h, key, 4);
    h += 4;
    const uint8_t *s = data;
    for (size_t i = 0; i < n; i++) f[h + i] = s[i] ^ key[i & 3];
    int r = tr_send_all(c, f, h + n, now_ms() + timeout_ms);
    free(f);
    if (r < 0) c->closed = true;
    return r;
}
int ws_send_text(WsConn *c, const char *s, size_t n) {
    if (!c || c->closed) return -1;
    return send_frame(c, 1, s, n, 10000);
}

int ws_recv(WsConn *c, char **out, int timeout_ms) {
    if (!c || c->closed) return -1;
    int64_t deadline = now_ms() + (timeout_ms < 0 ? 0 : timeout_ms);
    for (;;) {
        int r = rb_fill(c, 2, deadline);
        if (r <= 0) { if (r < 0) c->closed = true; return r; }
        const uint8_t *p = c->rb + c->rpos;
        int op = p[0] & 15;
        bool fin = p[0] & 0x80, masked = p[1] & 0x80;
        uint64_t len = p[1] & 0x7f;
        size_t hl = 2;
        if (p[0] & 0x70) { c->closed = true; return -1; }  // reserved bits (no extension negotiated)
        size_t ext = len == 126 ? 2 : len == 127 ? 8 : 0;
        if (ext) {
            r = rb_fill(c, 2 + ext, deadline);
            if (r <= 0) { if (r < 0) c->closed = true; return r; }
            p = c->rb + c->rpos;
            len = 0;
            for (size_t i = 0; i < ext; i++) len = len << 8 | p[2 + i];
            hl += ext;
        }
        if (masked) hl += 4;
        if (len > WS_MAX_MSG || (op >= 8 && (len > 125 || !fin))) { c->closed = true; return -1; }
        r = rb_fill(c, hl + (size_t)len, deadline);
        if (r <= 0) { if (r < 0) c->closed = true; return r; }
        p = c->rb + c->rpos;
        uint8_t *pl = (uint8_t *)p + hl;
        if (masked)
            for (size_t i = 0; i < len; i++) pl[i] ^= p[hl - 4 + (i & 3)];
        // the frame is complete: act on it, then drop it from rb
        size_t total = hl + (size_t)len;
        int result = 2;  // 2 = keep looping
        if (op == 9) {
            send_frame(c, 10, pl, (size_t)len, 5000);
        } else if (op == 8) {
            send_frame(c, 8, pl, len >= 2 ? 2 : 0, 1000);
            c->closed = true;
            result = -1;
        } else if (op == 10) {
            // pong: ignored
        } else if (op == 1 || op == 2 || op == 0) {
            if (op == 0 ? c->mop == 0 : c->mop != 0) { c->closed = true; result = -1; }
            else if (c->mlen + (size_t)len > WS_MAX_MSG) { c->closed = true; result = -1; }
            else {
                if (op) c->mop = op;
                if (c->mcap < c->mlen + (size_t)len + 1) {
                    size_t nc = c->mcap ? c->mcap : 1024;
                    while (nc < c->mlen + (size_t)len + 1) nc *= 2;
                    uint8_t *np = realloc(c->msg, nc);
                    if (!np) { c->closed = true; result = -1; }
                    else c->msg = np, c->mcap = nc;
                }
                if (result == 2) {
                    memcpy(c->msg + c->mlen, pl, (size_t)len);
                    c->mlen += (size_t)len;
                    if (fin) {
                        int n = (int)c->mlen;
                        c->rpos += total;
                        if (n > 0) {
                            c->msg[c->mlen] = 0;
                            *out = (char *)c->msg;
                            c->msg = NULL, c->mcap = 0;
                            c->mlen = 0, c->mop = 0;
                            return n;
                        }
                        c->mlen = 0, c->mop = 0;  // empty message: skip
                        continue;
                    }
                }
            }
        } else {
            c->closed = true;
            result = -1;
        }
        c->rpos += total;
        if (result == -1) return -1;
    }
}

// ------------------------------------------------------------------ connect
typedef struct {
    bool tls;
    char host[256], hostport[300], path[1024], port[8];
} Url;
static bool parse_url(const char *u, Url *o) {
    memset(o, 0, sizeof *o);
    if (!strncmp(u, "wss://", 6)) o->tls = true, u += 6;
    else if (!strncmp(u, "ws://", 5)) u += 5;
    else return false;
    const char *end = u + strcspn(u, "/?#");
    const char *hp = u, *colon = NULL;
    size_t hl;
    if (*u == '[') {
        const char *rb = memchr(u, ']', (size_t)(end - u));
        if (!rb) return false;
        hl = (size_t)(rb - u - 1);
        if (hl == 0 || hl >= sizeof o->host) return false;
        memcpy(o->host, u + 1, hl);
        if (rb + 1 < end) { if (rb[1] != ':') return false; colon = rb + 1; }
        snprintf(o->hostport, sizeof o->hostport, "[%s]", o->host);
    } else {
        for (const char *q = u; q < end; q++) if (*q == ':') colon = q;
        hl = (size_t)((colon ? colon : end) - hp);
        if (hl == 0 || hl >= sizeof o->host) return false;
        memcpy(o->host, hp, hl);
        snprintf(o->hostport, sizeof o->hostport, "%s", o->host);
    }
    if (colon) {
        size_t pl = (size_t)(end - colon - 1);
        if (pl == 0 || pl >= sizeof o->port) return false;
        for (size_t i = 0; i < pl; i++) if (colon[1 + i] < '0' || colon[1 + i] > '9') return false;
        memcpy(o->port, colon + 1, pl);
        if (atoi(o->port) <= 0 || atoi(o->port) > 65535) return false;
        if (atoi(o->port) != (o->tls ? 443 : 80)) {
            size_t l = strlen(o->hostport);
            snprintf(o->hostport + l, sizeof o->hostport - l, ":%s", o->port);
        }
    } else {
        snprintf(o->port, sizeof o->port, o->tls ? "443" : "80");
    }
    const char *path = end;
    if (*path == '#') path = "/";
    if (!*path) path = "/";
    if (*path == '?') snprintf(o->path, sizeof o->path, "/%s", path);
    else snprintf(o->path, sizeof o->path, "%s", path);
    for (const char *q = o->path; *q; q++) if ((unsigned char)*q <= ' ') return false;  // header injection
    for (const char *q = o->host; *q; q++) if ((unsigned char)*q <= ' ') return false;
    return true;
}

static hsock_t tcp_connect(const Url *u, int64_t deadline, char *err, int errlen) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int gr = getaddrinfo(u->host, u->port, &hints, &res);
    if (gr || !res) { seterr(err, errlen, "cannot resolve %s", u->host); LOG("[ws] cannot resolve %s\n", u->host); return HSOCK_BAD; }
    int left = 0;
    for (struct addrinfo *a = res; a; a = a->ai_next) left++;
    hsock_t s = HSOCK_BAD;
    int lasterr = 0;
    for (struct addrinfo *a = res; a; a = a->ai_next, left--) {
        int rem = remaining(deadline);
        if (rem == 0) break;
        int slice = rem / left;
        if (slice < 2000) slice = rem < 2000 ? rem : 2000;
        hsock_t t = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (t == HSOCK_BAD) continue;
        hsock_nonblock(t, true);
        int cr = connect(t, a->ai_addr, (int)a->ai_addrlen);
        bool ok = cr == 0;
        if (!ok) {
            int e = hsock_err();
#ifdef _WIN32
            bool inprog = HSOCK_WOULDBLOCK(e);
#else
            bool inprog = e == EINPROGRESS || e == EINTR;
#endif
            if (inprog && wait_fd(t, POLLOUT, slice)) {
                int so = 0;
                hsocklen_t sl = sizeof so;
                if (getsockopt(t, SOL_SOCKET, SO_ERROR, (char *)&so, &sl) == 0 && so == 0) ok = true;
                else lasterr = so;
            } else lasterr = e;
        }
        if (ok) { s = t; break; }
        hsock_close(t);
    }
    freeaddrinfo(res);
    if (s == HSOCK_BAD) {
        seterr(err, errlen, "cannot connect to %s:%s (%d)", u->host, u->port, lasterr);
        LOG("[ws] connect to %s:%s failed (%d)\n", u->host, u->port, lasterr);
    } else {
        int one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    }
    return s;
}

static void conn_free(WsConn *c) {
    if (c->tls) tls_free(c);
    if (c->s != HSOCK_BAD) hsock_close(c->s);
    free(c->rb);
    free(c->msg);
    free(c);
}

static bool ci_eq(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return false;
    }
    return true;
}
static bool find_header(const char *hdr, const char *name, char *val, size_t vn) {
    size_t nl = strlen(name);
    for (const char *l = strstr(hdr, "\r\n"); l; l = strstr(l + 2, "\r\n")) {
        const char *h = l + 2;
        if (ci_eq(h, name, nl) && h[nl] == ':') {
            h += nl + 1;
            while (*h == ' ' || *h == '\t') h++;
            size_t n = strcspn(h, "\r");
            while (n && (h[n - 1] == ' ' || h[n - 1] == '\t')) n--;
            if (n >= vn) n = vn - 1;
            memcpy(val, h, n);
            val[n] = 0;
            return true;
        }
    }
    return false;
}

WsConn *ws_connect(const char *url, int timeout_ms, char *err, int errlen) {
    if (err && errlen > 0) err[0] = 0;
    Url u;
    if (!url || !parse_url(url, &u)) { seterr(err, errlen, "bad URL"); return NULL; }
    hsock_startup();
    int64_t deadline = now_ms() + (timeout_ms < 1 ? 1 : timeout_ms);
    WsConn *c = calloc(1, sizeof *c);
    if (!c) { seterr(err, errlen, "out of memory"); return NULL; }
    c->s = HSOCK_BAD;
    c->tls = u.tls;
    snprintf(c->host, sizeof c->host, "%s", u.host);
    c->s = tcp_connect(&u, deadline, err, errlen);
    if (c->s == HSOCK_BAD) { c->tls = false; conn_free(c); return NULL; }
    if (u.tls && !tls_connect(c, deadline, err, errlen)) {
        conn_free(c);  // (tls_free copes with a half-open handshake)
        return NULL;
    }

    // HTTP upgrade
    uint8_t keyraw[16];
    char key[32], expect[32], req[2048];
    random_bytes(keyraw, 16);
    base64(keyraw, 16, key);
    {
        char cat[80];
        uint8_t dg[20];
        snprintf(cat, sizeof cat, "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
        ws_sha1((const uint8_t *)cat, strlen(cat), dg);
        base64(dg, 20, expect);
    }
    int rl = snprintf(req, sizeof req,
                      "GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\nUser-Agent: letsgo-recomp\r\n\r\n",
                      u.path, u.hostport, key);
    if (rl <= 0 || rl >= (int)sizeof req || tr_send_all(c, (const uint8_t *)req, (size_t)rl, deadline) < 0) {
        seterr(err, errlen, "handshake send failed");
        conn_free(c);
        return NULL;
    }
    char *hdr_end = NULL;
    for (;;) {
        if (c->rlen > 3) {
            // search for the blank line without relying on NUL termination
            for (size_t i = 0; i + 3 < c->rlen; i++)
                if (!memcmp(c->rb + i, "\r\n\r\n", 4)) { hdr_end = (char *)c->rb + i; break; }
        }
        if (hdr_end) break;
        if (c->rlen > WS_HDR_MAX) { seterr(err, errlen, "handshake response too large"); conn_free(c); return NULL; }
        int r = rb_more(c, deadline);
        if (r <= 0) {
            seterr(err, errlen, r == 0 ? "handshake timed out" : "connection closed during handshake");
            conn_free(c);
            return NULL;
        }
    }
    size_t hn = (size_t)(hdr_end - (char *)c->rb);
    char *hdr = malloc(hn + 3);
    if (!hdr) { conn_free(c); seterr(err, errlen, "out of memory"); return NULL; }
    memcpy(hdr, c->rb, hn);
    memcpy(hdr + hn, "\r\n", 3);  // (so that the last header line also ends in CRLF)
    c->rpos = hn + 4;
    bool ok = !strncmp(hdr, "HTTP/1.1 101", 12) || !strncmp(hdr, "HTTP/1.0 101", 12);
    char acc[64] = "";
    if (!ok) {
        char line[64];
        size_t l = strcspn(hdr, "\r");
        snprintf(line, sizeof line, "%.*s", (int)(l < 63 ? l : 63), hdr);
        seterr(err, errlen, "upgrade refused: %s", line);
        LOG("[ws] %s: upgrade refused: %s\n", u.host, line);
    } else if (!find_header(hdr, "Sec-WebSocket-Accept", acc, sizeof acc) || strcmp(acc, expect)) {
        ok = false;
        seterr(err, errlen, "bad Sec-WebSocket-Accept");
        LOG("[ws] %s: bad Sec-WebSocket-Accept\n", u.host);
    }
    free(hdr);
    if (!ok) { conn_free(c); return NULL; }
    return c;
}

void ws_close(WsConn *c) {
    if (!c) return;
    if (!c->closed) {
        uint8_t code[2] = {0x03, 0xE8};  // 1000
        send_frame(c, 8, code, 2, 200);
    }
    conn_free(c);
}
