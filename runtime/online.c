// Online play (runtime/lan.h): local wireless with players over the internet, over IPv6 only. On by default
// (g_settings.online, can be turned off): it tells the trackers, and through them other players, this computer's IPv6 address.
//
// While the game looks for players (its local wireless menu, runtime/services/ldn.c), this:
// - asks the STUN servers (g_settings.online_stun) what this computer's public IPv6 address and the port of ldn.c's
//   IPv6 socket look like from outside (sent from that socket, so the port is its own), every 30 s;
// - announces itself to every WebTorrent tracker in g_settings.online_trackers at once (redundancy: any one is
//   enough), with one fixed info hash for this game, every 30 s while the search lasts. WebTorrent trackers give no
//   addresses: they pass WebRTC offers / answers between the peers of a torrent. Ours carry, as SDP candidates, the
//   public address and port; whoever gets an offer answers with its own;
// - hands each other player's addresses to ldn.c (lan_online_peer), which sends it HELLOs from both sides at once
//   (UDP hole punching through both stateful firewalls) and then, as with any player, a packet every 2 s (keeping the
//   firewalls' entries alive). From there it is the LAN's session (PROBE / JOIN / NETINFO) over IPv6, and the game's
//   own UDP goes straight to the other player's address (runtime/services/bsd.c, dual-stack sockets).
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "hle.h"
#include "lan.h"
#include "net_compat.h"
#include "settings.h"
#include "ws.h"

#ifndef _WIN32
#include <sys/time.h>
#endif

// The torrent all copies of this game meet in (20 bytes, ASCII: the trackers take the JSON string as it is). The "v2"
// follows ldn.c's PKT_VERSION: games that can't talk to each other don't meet.
#define INFO_HASH "ALGR-ldn-v2-a7f3c91e"
#define SDP_NAME "AnotherLetsGoRecomp"
#define SDP_VERSION 2
#define ANNOUNCE_MS 30000    // a new announce while searching (or the tracker's interval when shorter)
#define STUN_MS 30000        // the public address asked again
#define LINGER_MS 10000      // the search counts as running this long after the game stopped it (its menus close and
                             // reopen the local wireless between steps)
#define OFFERS 5             // offers per announce (the tracker passes each to one other peer)
#define NTRACK 8

typedef struct {
    char url[160];
    int gen;           // bumped when the list changes: the thread reconnects
    int state;         // ONLINE_T_*
    char err[80];
    int peers;         // (the tracker's complete + incomplete count for the torrent)
} Tracker;

static struct {
    pthread_mutex_t mu;
    bool started;
    Tracker t[NTRACK];
    int nt;
    char peer_id[21];
    // STUN
    LanAddr pub;           // the public IPv6 address and port (host order) as the STUN servers see them
    uint16_t pub_port;
    uint64_t pub_time;     // 0: none yet
    uint8_t tid[12];       // the last request's transaction id
    uint64_t stun_sent;
    char stun_err[80];
    // the search
    uint64_t active_until;
    bool active;
    // online co-op (runtime/hle/coop.c): its torrent while set
    char coop_hash[21];
} O = {.mu = PTHREAD_MUTEX_INITIALIZER};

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
static void rand_ascii(char *p, int n) {  // (ids for the trackers: letters and digits)
    static const char al[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    static uint64_t s;
    if (!s) s = (uint64_t)time(NULL) ^ (now_ms() << 21) ^ (uint64_t)(uintptr_t)&s;
    for (int i = 0; i < n; i++) {
        uint64_t z = (s += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        p[i] = al[(z ^ (z >> 31)) % (sizeof al - 1)];
    }
    p[n] = 0;
}

// ------------------------------------------------------------------ a little JSON reading
// The value of key in the object at js (top level), and with sub, of sub inside that value (an object). Strings come
// unescaped (\uXXXX below 0x100 as that byte), numbers / literals as their text. false when missing.
static const char *jskip_ws(const char *p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}
static const char *jskip_str(const char *p) {  // p at '"' -> after the closing one (NULL: broken)
    for (p++; *p && *p != '"'; p++)
        if (*p == '\\' && !*++p) return NULL;
    return *p ? p + 1 : NULL;
}
static const char *jskip_val(const char *p) {
    p = jskip_ws(p);
    if (*p == '"') return jskip_str(p);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (*p) {
            if (*p == '"') { if (!(p = jskip_str(p))) return NULL; continue; }
            if (*p == '{' || *p == '[') depth++;
            else if ((*p == '}' || *p == ']') && --depth == 0) return p + 1;
            p++;
        }
        return NULL;
    }
    while (*p && *p != ',' && *p != '}' && *p != ']') p++;
    return p;
}
static bool jstr(const char *p, char *out, size_t n) {  // p at '"'
    size_t k = 0;
    for (p++; *p && *p != '"'; p++) {
        int c = (unsigned char)*p;
        if (c == '\\') {
            p++;
            switch (*p) {
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'u': {
                unsigned v = 0;
                for (int i = 1; i <= 4; i++) {
                    char h = p[i];
                    if (!h) return false;
                    v = v * 16 + (unsigned)(h >= 'a' ? h - 'a' + 10 : h >= 'A' ? h - 'A' + 10 : h - '0');
                }
                p += 4;
                c = v < 0x100 ? (int)v : '?';
                break;
            }
            case 0: return false;
            default: c = (unsigned char)*p;
            }
        }
        if (k + 1 < n) out[k++] = (char)c;
    }
    out[k] = 0;
    return *p == '"';
}
static const char *jfind(const char *p, const char *key) {  // p at '{' -> the value of key (NULL: none)
    p = jskip_ws(p);
    if (*p != '{') return NULL;
    p++;
    char k[48];
    for (;;) {
        p = jskip_ws(p);
        if (*p != '"') return NULL;
        if (!jstr(p, k, sizeof k)) return NULL;
        if (!(p = jskip_str(p))) return NULL;
        p = jskip_ws(p);
        if (*p != ':') return NULL;
        p = jskip_ws(p + 1);
        if (!strcmp(k, key)) return p;
        if (!(p = jskip_val(p))) return NULL;
        p = jskip_ws(p);
        if (*p != ',') return NULL;
        p++;
    }
}
static bool json_get(const char *js, const char *key, const char *sub, char *out, size_t n) {
    const char *v = jfind(js, key);
    if (v && sub) v = jfind(v, sub);
    if (!v) return false;
    if (*v == '"') return jstr(v, out, n);
    const char *e = jskip_val(v);
    if (!e) return false;
    size_t len = (size_t)(e - v) < n - 1 ? (size_t)(e - v) : n - 1;
    memcpy(out, v, len);
    out[len] = 0;
    return true;
}
static void jesc(char *out, size_t n, const char *s) {  // a JSON string's contents
    size_t k = 0;
    for (; *s && k + 7 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') out[k++] = '\\', out[k++] = (char)c;
        else if (c == '\n') out[k++] = '\\', out[k++] = 'n';
        else if (c == '\r') out[k++] = '\\', out[k++] = 'r';
        else if (c < 0x20) k += (size_t)snprintf(out + k, n - k, "\\u%04x", c);
        else out[k++] = (char)c;
    }
    out[k] = 0;
}

// ------------------------------------------------------------------ the offers' SDP: this game's addresses
// Global unicast (2000::/3) or unique local (fc00::/7) IPv6 only
static bool v6_usable(const LanAddr *a) {
    return !lan_addr_is_v4(a) && ((a->b[0] & 0xe0) == 0x20 || (a->b[0] & 0xfe) == 0xfc);
}
// (Lock order: ldn.c calls online_on_stun with its lock held, so nothing here calls lan_* while holding O.mu.)
static int own_candidates(LanAddr *a, uint16_t *port, int max, bool *srflx) {  // (O.mu not held)
    int n = 0;
    uint16_t p = lan_port();
    pthread_mutex_lock(&O.mu);
    if (O.pub_time && v6_usable(&O.pub)) a[n] = O.pub, port[n] = O.pub_port, n++;
    pthread_mutex_unlock(&O.mu);
    *srflx = n > 0;
    LanAddr l[8];
    int nl = lan_global_v6(l, 8);
    for (int i = 0; i < nl && n < max; i++) {
        bool dup = false;
        for (int k = 0; k < n; k++) dup |= lan_addr_eq(&a[k], &l[i]) && port[k] == p;
        if (!dup && v6_usable(&l[i])) a[n] = l[i], port[n] = p, n++;
    }
    return n;
}
static bool make_sdp(char *out, size_t n) {  // (O.mu not held) false: no IPv6 address to give
    LanAddr a[6];
    uint16_t pt[6];
    bool srflx;
    int na = own_candidates(a, pt, 6, &srflx);
    if (!na) return false;
    char b[64];
    int k = snprintf(out, n, "v=0\r\no=- %llu 1 IN IP6 %s\r\ns=%s %d\r\nt=0 0\r\n", (unsigned long long)lan_self_id(),
                     lan_addr_str(&a[0], b), SDP_NAME, SDP_VERSION);
    for (int i = 0; i < na && k < (int)n; i++)
        k += snprintf(out + k, n - (size_t)k, "a=candidate:%d 1 udp %d %s %u typ %s\r\n", i + 1, 100 - i,
                      lan_addr_str(&a[i], b), pt[i], i == 0 && srflx ? "srflx" : "host");
    return k < (int)n;
}
// Another player's SDP -> its addresses to ldn.c. false: not this game's (or its own)
static bool take_sdp(const char *sdp, const char *what, bool coop) {
    char line[256];
    uint64_t id = 0;
    bool ours = false;
    LanAddr a[6];
    uint16_t pt[6];
    int na = 0;
    for (const char *p = sdp; *p;) {
        size_t len = strcspn(p, "\r\n");
        snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line ? len : sizeof line - 1), p);
        p += len;
        while (*p == '\r' || *p == '\n') p++;
        int ver;
        char name[40];
        if (sscanf(line, "s=%39s %d", name, &ver) == 2 && !strcmp(name, SDP_NAME) && ver == SDP_VERSION) ours = true;
        unsigned long long oid;
        if (sscanf(line, "o=- %llu", &oid) == 1) id = oid;
        char addr[64], typ[16];
        unsigned port;
        int f, c, pr;
        if (na < 6 && sscanf(line, "a=candidate:%d %d udp %d %63s %u typ %15s", &f, &c, &pr, addr, &port, typ) == 6 && port &&
            port < 65536) {
            struct in6_addr v;
            if (inet_pton(AF_INET6, addr, &v) != 1) continue;
            memset(&a[na], 0, sizeof a[na]);
            memcpy(a[na].b, &v, 16);
            if (!v6_usable(&a[na])) continue;
            pt[na++] = (uint16_t)port;
        }
    }
    if (!ours || !id || id == lan_self_id() || !na) return false;
    char b[64];
    LOG("[online] %s from %016llx: %s:%u%s\n", what, (unsigned long long)id, lan_addr_str(&a[0], b), pt[0],
        na > 1 ? " (+ more)" : "");
    for (int i = 0; i < na; i++) lan_online_peer(&a[i], pt[i], id);
    if (coop) coop_on_found(id);
    return true;
}

// ------------------------------------------------------------------ STUN (RFC 5389): the public address
static void stun_ask(void) {  // (no lock: DNS) one binding request to each server's IPv6 address
    char list[sizeof g_settings.online_stun], host[128];
    pthread_mutex_lock(&O.mu);
    snprintf(list, sizeof list, "%s", g_settings.online_stun);
    uint8_t req[20] = {0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xa4, 0x42};
    char t[13];
    rand_ascii(t, 12);
    memcpy(O.tid, t, 12);
    memcpy(req + 8, t, 12);
    O.stun_sent = now_ms();
    pthread_mutex_unlock(&O.mu);
    int sent = 0;
    for (const char *p = list; *p;) {
        while (*p == ',' || *p == ' ' || *p == ';') p++;
        size_t len = strcspn(p, ", ;");
        if (!len) break;
        snprintf(host, sizeof host, "%.*s", (int)(len < sizeof host ? len : sizeof host - 1), p);
        p += len;
        char *port = strrchr(host, ':');  // host:port, [v6]:port
        if (host[0] == '[') {
            char *e = strchr(host, ']');
            port = e && e[1] == ':' ? e + 1 : NULL;
            if (e) *e = 0;
            memmove(host, host + 1, strlen(host));
        } else if (port && strchr(host, ':') != port) {
            port = NULL;  // (a bare IPv6 address)
        }
        if (port) *port++ = 0;
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET6;  // (IPv6 only: the address the other players will use)
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host, port ? port : "3478", &hints, &res) || !res) continue;
        uint16_t pp;
        LanAddr a = lan_addr_from_sa(res->ai_addr, &pp);
        freeaddrinfo(res);
        if (lan_send6(&a, pp, req, sizeof req)) sent++;
    }
    pthread_mutex_lock(&O.mu);
    if (!sent) snprintf(O.stun_err, sizeof O.stun_err, "no STUN server reachable over IPv6");
    pthread_mutex_unlock(&O.mu);
}

bool online_on_stun(const uint8_t *b, int n) {
    if (n < 20 || b[0] != 0x01 || b[1] != 0x01 || b[4] != 0x21 || b[5] != 0x12 || b[6] != 0xa4 || b[7] != 0x42) return false;
    pthread_mutex_lock(&O.mu);
    if (memcmp(b + 8, O.tid, 12)) { pthread_mutex_unlock(&O.mu); return true; }  // (an old one)
    int len = (b[2] << 8) | b[3];
    if (len > n - 20) len = n - 20;
    for (int off = 20; off + 4 <= 20 + len;) {
        int type = (b[off] << 8) | b[off + 1], al = (b[off + 2] << 8) | b[off + 3];
        const uint8_t *v = b + off + 4;
        if (off + 4 + al > 20 + len) break;
        if ((type == 0x0020 || type == 0x0001) && al >= 20 && v[1] == 2) {  // (XOR-)MAPPED-ADDRESS, IPv6
            LanAddr a;
            memset(&a, 0, sizeof a);
            uint16_t port = (uint16_t)((v[2] << 8) | v[3]);
            memcpy(a.b, v + 4, 16);
            if (type == 0x0020) {
                port ^= 0x2112;
                for (int i = 0; i < 16; i++) a.b[i] ^= b[4 + i];  // (the cookie, then the transaction id)
            }
            bool changed = !O.pub_time || !lan_addr_eq(&a, &O.pub) || port != O.pub_port;
            O.pub = a, O.pub_port = port, O.pub_time = now_ms();
            O.stun_err[0] = 0;
            if (changed) {
                char s[64];
                LOG("[online] public address %s port %u\n", lan_addr_str(&a, s), port);
            }
            if (type == 0x0020) break;
        }
        off += 4 + ((al + 3) & ~3);
    }
    pthread_mutex_unlock(&O.mu);
    return true;
}

// ------------------------------------------------------------------ the trackers
static bool send_announce(WsConn *c, const char *event, const char *hash) {  // (with offers carrying our addresses)
    static char msg[8192];
    char sdp[1024], esdp[1400], oid[21];
    bool have = event && !strcmp(event, "stopped") ? false : make_sdp(sdp, sizeof sdp);
    pthread_mutex_lock(&O.mu);
    int k = snprintf(msg, sizeof msg,
                     "{\"action\":\"announce\",\"info_hash\":\"%s\",\"peer_id\":\"%s\",\"numwant\":%d,\"uploaded\":0,"
                     "\"downloaded\":0,\"left\":0%s%s%s,\"offers\":[",
                     hash, O.peer_id, have ? OFFERS : 0, event ? ",\"event\":\"" : "", event ? event : "", event ? "\"" : "");
    pthread_mutex_unlock(&O.mu);
    if (have) {
        jesc(esdp, sizeof esdp, sdp);
        for (int i = 0; i < OFFERS; i++) {
            rand_ascii(oid, 20);
            k += snprintf(msg + k, sizeof msg - (size_t)k, "%s{\"offer_id\":\"%s\",\"offer\":{\"type\":\"offer\",\"sdp\":\"%s\"}}",
                          i ? "," : "", oid, esdp);
        }
    }
    k += snprintf(msg + k, sizeof msg - (size_t)k, "]}");
    return k < (int)sizeof msg && ws_send_text(c, msg, (size_t)k) == 0;
}

static void on_message(WsConn *c, Tracker *t, const char *m, int *interval) {
    char v[2048], pid[64], oid[64];
    if (json_get(m, "failure reason", NULL, v, sizeof v)) {
        pthread_mutex_lock(&O.mu);
        snprintf(t->err, sizeof t->err, "%s", v);
        pthread_mutex_unlock(&O.mu);
        LOG("[online] %s: %s\n", t->url, v);
        return;
    }
    char hash[24] = INFO_HASH;
    bool coop = false;
    if (json_get(m, "info_hash", NULL, v, sizeof v)) {
        pthread_mutex_lock(&O.mu);
        coop = O.coop_hash[0] && !strcmp(v, O.coop_hash);
        pthread_mutex_unlock(&O.mu);
        if (!coop && strcmp(v, INFO_HASH)) return;
        snprintf(hash, sizeof hash, "%s", v);
    }
    if (json_get(m, "interval", NULL, v, sizeof v) && atoi(v) > 0) *interval = atoi(v);
    char a[16] = "", b[16] = "";
    bool ca = json_get(m, "complete", NULL, a, sizeof a), cb = json_get(m, "incomplete", NULL, b, sizeof b);
    if (ca || cb) {
        pthread_mutex_lock(&O.mu);
        t->peers = atoi(a) + atoi(b);
        pthread_mutex_unlock(&O.mu);
    }
    if (!json_get(m, "peer_id", NULL, pid, sizeof pid) || !strcmp(pid, O.peer_id)) return;
    if (json_get(m, "offer", "sdp", v, sizeof v) && json_get(m, "offer_id", NULL, oid, sizeof oid)) {
        if (!take_sdp(v, coop ? "co-op offer" : "offer", coop)) return;
        char sdp[1024], esdp[1400], epid[128], eoid[128];
        if (!make_sdp(sdp, sizeof sdp)) return;
        jesc(esdp, sizeof esdp, sdp);
        jesc(epid, sizeof epid, pid);
        jesc(eoid, sizeof eoid, oid);
        char msg[4096];  // (one thread per tracker: no static buffer)
        int k = snprintf(msg, sizeof msg,
                         "{\"action\":\"announce\",\"info_hash\":\"%s\",\"peer_id\":\"%s\",\"to_peer_id\":\"%s\",\"offer_id\":\"%s\","
                         "\"answer\":{\"type\":\"answer\",\"sdp\":\"%s\"}}",
                         hash, O.peer_id, epid, eoid, esdp);
        if (k < (int)sizeof msg) ws_send_text(c, msg, (size_t)k);
    } else if (json_get(m, "answer", "sdp", v, sizeof v)) {
        take_sdp(v, coop ? "co-op answer" : "answer", coop);
    }
}

static void *tracker_thread(void *arg) {
    Tracker *t = (Tracker *)arg;
    WsConn *c = NULL;
    int gen = -1, interval = 0, backoff = 5000;
    uint64_t retry_at = 0, next = 0, coop_next = 0;
    char url[sizeof t->url], coop[21] = "", coop_sent[21] = "";  // (the co-op torrent: wanted, last announced)
    bool search_sent = false;
    for (;;) {
        pthread_mutex_lock(&O.mu);
        bool search = O.active && g_settings.online;
        snprintf(coop, sizeof coop, "%s", O.coop_hash);
        bool want = (search || coop[0]) && t->url[0];
        bool moved = t->gen != gen;
        snprintf(url, sizeof url, "%s", t->url);
        pthread_mutex_unlock(&O.mu);
        if (c && (!want || moved)) {
            if (search_sent) send_announce(c, "stopped", INFO_HASH);
            if (coop_sent[0]) send_announce(c, "stopped", coop_sent);
            ws_close(c);
            c = NULL;
        }
        if (!c) search_sent = false, coop_sent[0] = 0;
        if (c && search_sent && !search) send_announce(c, "stopped", INFO_HASH), search_sent = false, next = 0;
        if (c && coop_sent[0] && strcmp(coop_sent, coop)) send_announce(c, "stopped", coop_sent), coop_sent[0] = 0, coop_next = 0;
        if (moved) gen = t->gen, retry_at = 0, backoff = 5000;
        if (!want) {
            pthread_mutex_lock(&O.mu);
            t->state = ONLINE_T_OFF, t->peers = 0;
            pthread_mutex_unlock(&O.mu);
            sleep_ms(300);
            continue;
        }
        uint64_t now = now_ms();
        if (!c) {
            if (now < retry_at) { sleep_ms(300); continue; }
            pthread_mutex_lock(&O.mu);
            t->state = ONLINE_T_CONNECTING;
            pthread_mutex_unlock(&O.mu);
            char err[80] = "";
            c = ws_connect(url, 8000, err, sizeof err);
            pthread_mutex_lock(&O.mu);
            if (!c) {
                t->state = ONLINE_T_ERROR;
                snprintf(t->err, sizeof t->err, "%s", err[0] ? err : "can't connect");
                retry_at = now_ms() + (uint64_t)backoff;
                backoff = backoff < 120000 ? backoff * 2 : 120000;
            } else {
                t->state = ONLINE_T_CONNECTED, t->err[0] = 0;
                backoff = 5000, next = 0, coop_next = 0, interval = 0;
            }
            pthread_mutex_unlock(&O.mu);
            if (!c) { LOG("[online] %s: %s\n", url, err); continue; }
            LOG("[online] tracker %s connected\n", url);
        }
        pthread_mutex_lock(&O.mu);
        bool have = O.pub_time != 0;
        pthread_mutex_unlock(&O.mu);
        have = have || lan_global_v6(NULL, 0) > 0;  // (no address yet: STUN is still asking)
        int ms = interval > 0 && interval * 1000 < ANNOUNCE_MS ? interval * 1000 : ANNOUNCE_MS;
        if (search && have && now >= next) {
            if (!send_announce(c, search_sent ? NULL : "started", INFO_HASH)) { ws_close(c), c = NULL; retry_at = now + 5000; continue; }
            search_sent = true;
            next = now + (uint64_t)ms;
        }
        if (coop[0] && have && now >= coop_next) {
            if (!send_announce(c, coop_sent[0] ? NULL : "started", coop)) { ws_close(c), c = NULL; retry_at = now + 5000; continue; }
            snprintf(coop_sent, sizeof coop_sent, "%s", coop);
            coop_next = now + (uint64_t)ms;
        }
        char *m = NULL;
        int r = ws_recv(c, &m, 250);
        if (r < 0) {
            LOG("[online] %s: closed\n", url);
            ws_close(c), c = NULL;
            pthread_mutex_lock(&O.mu);
            t->state = ONLINE_T_ERROR;
            snprintf(t->err, sizeof t->err, "connection closed");
            pthread_mutex_unlock(&O.mu);
            retry_at = now_ms() + 5000;
            continue;
        }
        if (r > 0) on_message(c, t, m, &interval);
        free(m);
    }
    return NULL;
}

// ------------------------------------------------------------------ the search, STUN, the tracker list
static void load_trackers(void) {  // (O.mu held) g_settings.online_trackers -> the threads' URLs
    char list[sizeof g_settings.online_trackers], u[160];
    snprintf(list, sizeof list, "%s", g_settings.online_trackers);
    int n = 0;
    for (const char *p = list; *p && n < NTRACK;) {
        while (*p == ',' || *p == ' ' || *p == ';') p++;
        size_t len = strcspn(p, ", ;");
        if (!len) break;
        snprintf(u, sizeof u, "%.*s", (int)(len < sizeof u ? len : sizeof u - 1), p);
        p += len;
        if (strncmp(u, "ws://", 5) && strncmp(u, "wss://", 6)) continue;
        if (strcmp(O.t[n].url, u)) snprintf(O.t[n].url, sizeof O.t[n].url, "%s", u), O.t[n].gen++, O.t[n].err[0] = 0;
        n++;
    }
    for (int i = n; i < NTRACK; i++)
        if (O.t[i].url[0]) O.t[i].url[0] = 0, O.t[i].gen++;
    O.nt = n;
}

static void *online_thread(void *arg) {
    (void)arg;
    for (;;) {
        uint64_t t = now_ms();
        pthread_mutex_lock(&O.mu);
        bool was = O.active;
        O.active = g_settings.online && t < O.active_until;
        if (O.active != was) LOG("[online] search %s\n", O.active ? "started" : "stopped");
        bool stun = (O.active || O.coop_hash[0]) && (!O.stun_sent || t - O.stun_sent > (O.pub_time ? STUN_MS : 3000u));
        pthread_mutex_unlock(&O.mu);
        if (stun) stun_ask();
        sleep_ms(250);
    }
    return NULL;
}

void online_start(void) {
    pthread_mutex_lock(&O.mu);
    if (O.started) { pthread_mutex_unlock(&O.mu); return; }
    O.started = true;
    memcpy(O.peer_id, "-AL0100-", 8);  // (Azureus style: client AL, version 1.0.0)
    rand_ascii(O.peer_id + 8, 12);
    load_trackers();
    pthread_t th;
    for (int i = 0; i < NTRACK; i++) {
        pthread_create(&th, NULL, tracker_thread, &O.t[i]);
        pthread_detach(th);
    }
    pthread_create(&th, NULL, online_thread, NULL);
    pthread_detach(th);
    pthread_mutex_unlock(&O.mu);
}

// The search runs while the game's online matchmaking asks for it (the NEX server's, runtime/nex.c): called again and
// again while it lasts, it ends LINGER_MS after the last call
void online_search(void) {
    online_start();
    pthread_mutex_lock(&O.mu);
    O.active_until = now_ms() + LINGER_MS;
    pthread_mutex_unlock(&O.mu);
}

void online_coop_set(const char *hash) {
    online_start();
    pthread_mutex_lock(&O.mu);
    if (strcmp(O.coop_hash, hash ? hash : "")) LOG("[online] co-op torrent %s\n", hash ? "on" : "off");
    snprintf(O.coop_hash, sizeof O.coop_hash, "%s", hash ? hash : "");
    pthread_mutex_unlock(&O.mu);
}

void online_settings_changed(void) {
    online_start();
    pthread_mutex_lock(&O.mu);
    load_trackers();
    if (!g_settings.online && !O.coop_hash[0]) O.pub_time = 0, O.stun_sent = 0;
    pthread_mutex_unlock(&O.mu);
}

// ------------------------------------------------------------------ for the menu
int online_trackers(OnlineTrackerInfo *out, int max) {
    online_start();
    pthread_mutex_lock(&O.mu);
    int n = 0;
    for (int i = 0; i < NTRACK && n < max; i++) {
        if (!O.t[i].url[0]) continue;
        OnlineTrackerInfo *o = &out[n++];
        snprintf(o->url, sizeof o->url, "%s", O.t[i].url);
        snprintf(o->err, sizeof o->err, "%s", O.t[i].err);
        o->state = O.t[i].state;
        o->peers = O.t[i].peers;
    }
    pthread_mutex_unlock(&O.mu);
    return n;
}

int online_status(char *buf, int size) {
    online_start();
    bool own_v6 = lan_global_v6(NULL, 0) > 0;
    pthread_mutex_lock(&O.mu);
    int r = ONLINE_S_OFF;
    if (!g_settings.online) {
        snprintf(buf, size, "off");
    } else if (!O.active) {
        r = ONLINE_S_IDLE;
        snprintf(buf, size, "on: waiting for the game's internet play");
    } else {
        int up = 0;
        for (int i = 0; i < NTRACK; i++) up += O.t[i].url[0] && O.t[i].state == ONLINE_T_CONNECTED;
        char a[64];
        bool v6 = O.pub_time || own_v6;
        r = v6 ? ONLINE_S_SEARCHING : ONLINE_S_NO_V6;
        if (!v6) snprintf(buf, size, "no IPv6 internet connection%s%s", O.stun_err[0] ? ": " : "", O.stun_err);
        else snprintf(buf, size, "searching: %d of %d trackers, address %s", up, O.nt,
                      O.pub_time ? lan_addr_str(&O.pub, a) : "(this computer's)");
    }
    pthread_mutex_unlock(&O.mu);
    return r;
}
