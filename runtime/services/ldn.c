// ldn:u (local wireless) over the LAN or a VPN, with nothing to set up (runtime/lan.h).
//
// Discovery: every running game sends a small HELLO every 2 s to each interface's broadcast address, and - since
// broadcasts don't cross a VPN - one to every address of each private /24 (or smaller) network it is on (every 5 s
// while the local wireless menu is open, every 30 s otherwise), plus to the addresses typed in the F12 menu's
// Multiplayer tab. A game that gets one swept HELLO answers, so one side's sweep is enough.
// The session: a host (CreateNetwork) answers PROBEs with an OFFER (its NetworkInfo); a station's Scan sends PROBEs
// the same ways and returns the fresh offers; Connect sends JOIN until the host's ACCEPT. Then the host sends
// NETINFO (the network, with each node's real address) every second and on every change, the stations ALIVE; six
// seconds without them and the other side is gone. LEAVE ends it at once.
// The game sees the network as on a console: addresses 169.254.S.(node + 1)/24; runtime/services/bsd.c maps them to
// the real ones. Command shapes: switchbrew LDN_services, Atmosphere's ldn_mitm, Super3D's lan.cpp.
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../ipc.h"
#include "../lan.h"
#include "../nex.h"
#include "../net_compat.h"
#include "../settings.h"

#ifndef _WIN32
#include <sys/time.h>
#endif

// ------------------------------------------------------------------ the console's structures
#pragma pack(push, 1)
typedef struct { uint8_t raw[6]; } Mac;
typedef struct { uint8_t len; char raw[33]; } Ssid;
typedef struct { uint64_t lcid; uint8_t u1[2]; uint16_t scene; uint8_t u2[4]; } IntentId;
typedef struct { IntentId intent; uint8_t session[16]; } NetworkId;
typedef struct { Mac bssid; Ssid ssid; int16_t channel; int8_t link; uint8_t type; uint32_t unk; } CommonInfo;
typedef struct {
    uint32_t ip;  // host byte order
    Mac mac;
    int8_t id, connected;
    char name[33];
    uint8_t u1;
    int16_t version;
    uint8_t u2[16];
} NodeInfo;
typedef struct {
    uint8_t random[16];
    uint16_t security;
    uint8_t policy, u1[3], max, count;
    NodeInfo nodes[8];
    uint16_t u2, adsize;
    uint8_t ad[384], u3[148];
} LdnInfo;
typedef struct { NetworkId id; CommonInfo common; LdnInfo ldn; } NetworkInfo;
typedef struct { uint16_t mode, len; uint8_t pass[64]; } SecurityConfig;
typedef struct { uint8_t random[16], session[16]; } SecurityParameter;
typedef struct { char name[33]; uint8_t u[15]; } UserConfig;
typedef struct { IntentId intent; uint16_t channel; uint8_t max, u1; uint16_t version; uint8_t u2[10]; } NetworkConfig;
typedef struct { NetworkId id; uint32_t type; Mac bssid; Ssid ssid; uint8_t unk[16]; uint32_t flag; } ScanFilter;
#pragma pack(pop)
_Static_assert(sizeof(NodeInfo) == 64, "NodeInfo");
_Static_assert(sizeof(NetworkInfo) == 0x480, "NetworkInfo");
_Static_assert(offsetof(NetworkInfo, ldn.ad) == 0x26c, "ad");
_Static_assert(sizeof(SecurityConfig) == 0x44 && sizeof(UserConfig) == 0x30 && sizeof(NetworkConfig) == 0x20, "cfg");
_Static_assert(sizeof(ScanFilter) == 0x60, "ScanFilter");

enum { ST_NONE, ST_INIT, ST_AP, ST_AP_CREATED, ST_STATION, ST_STATION_CONNECTED, ST_ERROR };
enum { DR_NONE, DR_USER, DR_SYSTEM, DR_DESTROYED_BY_USER, DR_DESTROYED_BY_SYSTEM, DR_ADMIN, DR_SIGNAL_LOST };
#define LDN_MODULE 203
#define R_INVALID_STATE MAKE_RESULT(LDN_MODULE, 32)
#define R_CONNECT_FAILURE MAKE_RESULT(LDN_MODULE, 64)
#define R_CONNECT_NOT_FOUND MAKE_RESULT(LDN_MODULE, 65)
#define R_CONNECT_TIMEOUT MAKE_RESULT(LDN_MODULE, 66)
#define R_CONNECT_REJECTED MAKE_RESULT(LDN_MODULE, 67)
#define R_INVALID_ARGUMENT MAKE_RESULT(LDN_MODULE, 96)
#define R_TOO_MANY_PLAYERS MAKE_RESULT(LDN_MODULE, 144)

// ------------------------------------------------------------------ the wire (little-endian)
#define PKT_MAGIC 0x4e4c474cu  // "LGLN"
#define PKT_VERSION 2  // (2: real addresses IPv6-sized)
enum { P_HELLO = 1, P_PROBE, P_OFFER, P_JOIN, P_ACCEPT, P_REJECT, P_NETINFO, P_ALIVE, P_LEAVE, P_NEX, P_COOP };  // (P_NEX: online play's game servers, runtime/nex.c; P_COOP: runtime/hle/coop.c)
#pragma pack(push, 1)
typedef struct { uint32_t magic; uint16_t version, type; uint64_t from; uint16_t port, u; } PktHdr;  // port: its control socket's
typedef struct { PktHdr h; char name[33]; uint8_t state, count, max, reply; uint64_t lcid; } PktHello;
typedef struct { PktHdr h; NetworkInfo net; } PktOffer;
typedef struct { PktHdr h; uint8_t session[16]; NodeInfo node; SecurityConfig sec; } PktJoin;
typedef struct { PktHdr h; NetworkInfo net; uint8_t real[8][16]; uint8_t your_id; } PktNet;  // ACCEPT / NETINFO
typedef struct { PktHdr h; uint8_t session[16]; uint32_t reason; uint8_t node; } PktBye;   // REJECT / ALIVE / LEAVE
#pragma pack(pop)

// ------------------------------------------------------------------ state (L.mu)
typedef struct { uint32_t ip, mask; } Iface;  // network byte order
typedef struct {
    LanAddr ip;  // port: its control socket's
    uint16_t port;
    uint64_t id;
    char name[33];
    int state, count, max;
    uint64_t seen, offer_time;
    NetworkInfo offer;
} Peer;
typedef struct { char text[48]; LanAddr ip; bool ok; } Manual;

static struct {
    pthread_mutex_t mu;
    bool started;
    hsock_t sock, sweep;  // sweep: its own socket (its packets to absent addresses wait for ARP and fill a send buffer)
    hsock_t sock6;        // IPv6 only: for typed IPv6 addresses (no search over IPv6)
    uint16_t port_self;
    uint64_t self;
    Mac mac;
    char hostname[33];
    Iface ifs[16];
    int nifs;
    char v6[8][48];  // this computer's global IPv6 addresses (the menu, online.c's offers)
    LanAddr v6a[8];
    int nv6;
    // online (runtime/online.c): other players' addresses from the trackers, punched until they answer
    struct { LanAddr a; uint16_t port; uint64_t id, until; } cand[16];
    int ncand;
    uint64_t t_punch;
    Peer peers[32];
    int npeers;
    Manual manual[16];
    int nmanual;
    bool manual_dirty;
    uint64_t t_ifs, t_hello, t_sweep, t_keep, t_resolve;
    // ldn
    int state, sessions;
    KEvent *event;
    NetworkInfo net;
    LanAddr real[8];  // each node's real address; [own id] unused
    LanAddr join_ip;  // the host we are joining (only its ACCEPT / REJECT count)
    uint16_t port[8];  // their control ports
    uint64_t node_from[8], node_seen[8];
    uint8_t updates[8];
    int my_id;
    uint32_t subnet;  // the network's 169.254.S.0 (host byte order)
    uint32_t reason;
    SecurityConfig sec;
    UserConfig user;
    uint16_t version;
    uint8_t ad[384];
    uint16_t adsize;
    uint8_t policy;
    int join;  // Connect's answer: 0 waiting, 1 accepted, 2 rejected (full / refused)
} L = {.mu = PTHREAD_MUTEX_INITIALIZER, .sock = HSOCK_BAD, .sweep = HSOCK_BAD, .sock6 = HSOCK_BAD};

// the next item of a ',' / ';' / ' ' separated list: copies it to t, returns the rest (NULL at the end)
static const char *next_tok(const char *p, char *t, size_t n) {
    while (*p == ',' || *p == ';' || *p == ' ') p++;
    if (!*p) return NULL;
    size_t k = 0;
    while (*p && *p != ',' && *p != ';' && *p != ' ') {
        if (k + 1 < n) t[k++] = *p;
        p++;
    }
    t[k] = 0;
    return p;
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
static void rand_bytes(void *p, size_t n) {
    static uint64_t s;
    if (!s) s = (uint64_t)time(NULL) ^ ((uint64_t)now_ms() << 20) ^ (uint64_t)(uintptr_t)&s;
    for (size_t i = 0; i < n; i++) {  // splitmix64: no secrecy needed (ids, the session)
        uint64_t z = (s += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        ((uint8_t *)p)[i] = (uint8_t)(z ^ (z >> 31));
    }
}
#define astr lan_addr_str  // (b: 64 bytes)
static const char *ipstr(uint32_t ip_be, char *b) {
    struct in_addr a = {.s_addr = ip_be};
    inet_ntop(AF_INET, &a, b, 16);
    return b;
}

static void signal_event(void) {  // (L.mu held)
    if (!L.event) return;
    pthread_mutex_lock(&g_klock);
    kernel_signal(L.event);
    pthread_mutex_unlock(&g_klock);
}
static void set_state(int s) {
    if (L.state != s) LOG("[ldn] state %d -> %d\n", L.state, s);
    L.state = s;
    signal_event();
}

// ------------------------------------------------------------------ interfaces
static void add_v6(const struct sockaddr *sa) {  // a global one (not link-local / loopback / multicast) for the menu
    LanAddr a = lan_addr_from_sa(sa, NULL);
    if (L.nv6 >= 8 || lan_addr_is_v4(&a) || a.b[0] == 0xff || (a.b[0] == 0xfe && (a.b[1] & 0xc0) == 0x80)) return;
    static const uint8_t lo[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    if (!memcmp(a.b, lo, 16)) return;
    char b[64];
    L.v6a[L.nv6] = a;
    snprintf(L.v6[L.nv6++], 48, "%s", astr(&a, b));
}
static void ifaces_refresh(void) {
    L.nifs = 0;
    L.nv6 = 0;
#ifdef _WIN32
    ULONG size = 32768;
    IP_ADAPTER_ADDRESSES *list = malloc(size);
    ULONG rc = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                    NULL, list, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        free(list);
        list = malloc(size);
        rc = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                  NULL, list, &size);
    }
    if (rc == NO_ERROR)
        for (IP_ADAPTER_ADDRESSES *a = list; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u && L.nifs < 16; u = u->Next) {
                if (u->Address.lpSockaddr->sa_family == AF_INET6) { add_v6(u->Address.lpSockaddr); continue; }
                if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
                uint32_t ip = ((struct sockaddr_in *)u->Address.lpSockaddr)->sin_addr.s_addr;
                int pl = u->OnLinkPrefixLength;
                L.ifs[L.nifs++] = (Iface){ip, pl <= 0 ? 0 : htonl(0xffffffffu << (32 - (pl > 32 ? 32 : pl)))};
            }
        }
    free(list);
#else
    struct ifaddrs *list;
    if (getifaddrs(&list)) return;
    for (struct ifaddrs *a = list; a && L.nifs < 16; a = a->ifa_next) {
        if (!a->ifa_addr || !(a->ifa_flags & IFF_UP) || (a->ifa_flags & IFF_LOOPBACK)) continue;
        if (a->ifa_addr->sa_family == AF_INET6) { add_v6(a->ifa_addr); continue; }
        if (a->ifa_addr->sa_family != AF_INET) continue;
        uint32_t ip = ((struct sockaddr_in *)a->ifa_addr)->sin_addr.s_addr;
        uint32_t mask = a->ifa_netmask ? ((struct sockaddr_in *)a->ifa_netmask)->sin_addr.s_addr : 0xffffffffu;
        L.ifs[L.nifs++] = (Iface){ip, mask};
    }
    freeifaddrs(list);
#endif
}
static bool is_own_ip(const LanAddr *a) {
    static const uint8_t lo[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    if (!lan_addr_is_v4(a)) return !memcmp(a->b, lo, 16);
    uint32_t ip = lan_addr_get_v4(a);
    for (int i = 0; i < L.nifs; i++)
        if (L.ifs[i].ip == ip) return true;
    return (ntohl(ip) >> 24) == 127;
}

// ------------------------------------------------------------------ sending
static void send_on(hsock_t s, uint32_t ip, uint16_t port, const void *p, size_t n) {
    if (s == HSOCK_BAD) return;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = ip};
    sendto(s, (const char *)p, (int)n, 0, (struct sockaddr *)&a, sizeof a);
}
static void send4(uint32_t ip, uint16_t port, const void *p, size_t n) { send_on(L.sock, ip, port, p, n); }
static void send_to(const LanAddr *a, uint16_t port, const void *p, size_t n) {  // IPv4: the IPv4 socket, else the IPv6 one
    if (lan_addr_is_v4(a)) { send4(lan_addr_get_v4(a), port, p, n); return; }
    struct sockaddr_storage ss;
    hsocklen_t sl = lan_addr_to_sa(a, port, AF_INET6, &ss);
    if (L.sock6 != HSOCK_BAD && sl) sendto(L.sock6, (const char *)p, (int)n, 0, (struct sockaddr *)&ss, sl);
}
static void hdr(PktHdr *h, int type) { *h = (PktHdr){PKT_MAGIC, PKT_VERSION, (uint16_t)type, L.self, L.port_self, 0}; }

// to everyone reachable: each subnet's broadcast, 255.255.255.255, the known peers, the typed addresses, and with
// sweep every address of the private /24-or-smaller networks
static void send_all(const void *p, size_t n, bool sweep, const void *sweep_p, size_t sweep_n) {
    send4(0xffffffffu, LAN_PORT, p, n);
    for (int i = 0; i < L.nifs; i++) {
        uint32_t ip = ntohl(L.ifs[i].ip), mask = ntohl(L.ifs[i].mask);
        if (mask != 0xffffffffu && mask != 0xfffffffeu) send4(htonl(ip | ~mask), LAN_PORT, p, n);
    }
    uint64_t t = now_ms();
    for (int i = 0; i < L.npeers; i++)
        if (t - L.peers[i].seen < 30000) send_to(&L.peers[i].ip, L.peers[i].port, sweep_p, sweep_n);
    for (int i = 0; i < L.nmanual; i++)
        if (L.manual[i].ok) send_to(&L.manual[i].ip, LAN_PORT, sweep_p, sweep_n);
    if (!sweep) return;
    for (int i = 0; i < L.nifs; i++) {
        uint32_t ip = ntohl(L.ifs[i].ip), mask = ntohl(L.ifs[i].mask);
        if (!net_is_private(L.ifs[i].ip) || mask < 0xffffff00u || mask >= 0xfffffffeu) continue;  // /24 .. /30
        uint32_t base = ip & mask, hosts = ~mask;
        for (uint32_t h = 1; h < hosts; h++)
            if ((base | h) != ip) send_on(L.sweep != HSOCK_BAD ? L.sweep : L.sock, htonl(base | h), LAN_PORT, sweep_p, sweep_n);
    }
}

static void make_hello(PktHello *p, bool reply) {
    memset(p, 0, sizeof *p);
    hdr(&p->h, P_HELLO);
    snprintf(p->name, sizeof p->name, "%s", L.user.name[0] ? L.user.name : L.hostname);
    p->state = L.state == ST_AP_CREATED ? 2 : L.state == ST_STATION_CONNECTED ? 3 : L.state >= ST_INIT ? 1 : 0;
    p->count = L.state == ST_AP_CREATED ? L.net.ldn.count : 0;
    p->max = L.state == ST_AP_CREATED ? L.net.ldn.max : 0;
    p->lcid = L.state == ST_AP_CREATED ? L.net.id.intent.lcid : 0;
    p->reply = reply;
}
static void hello_all(bool sweep) {
    PktHello a, b;
    make_hello(&a, false);
    make_hello(&b, true);  // (unicast ones ask for an answer: the other side may not reach us by broadcast)
    send_all(&a, sizeof a, sweep, &b, sizeof b);
}
static void probe_all(bool sweep) {
    PktHdr p;
    hdr(&p, P_PROBE);
    send_all(&p, sizeof p, sweep, &p, sizeof p);
}

static void send_net(int type, int node) {  // ACCEPT / NETINFO to one station (L.mu)
    PktNet p;
    memset(&p, 0, sizeof p);
    hdr(&p.h, type);
    p.net = L.net;
    for (int i = 0; i < 8; i++) memcpy(p.real[i], L.real[i].b, 16);
    p.your_id = (uint8_t)node;
    send_to(&L.real[node], L.port[node], &p, sizeof p);
}
static void netinfo_all(void) {
    for (int i = 1; i < 8; i++)
        if (L.net.ldn.nodes[i].connected) send_net(P_NETINFO, i);
}
static void send_bye(int type, const LanAddr *ip, uint16_t port, uint32_t reason, int node) {
    PktBye p;
    memset(&p, 0, sizeof p);
    hdr(&p.h, type);
    memcpy(p.session, L.net.id.session, 16);
    p.reason = reason;
    p.node = (uint8_t)node;
    send_to(ip, port, &p, sizeof p);
}

// ------------------------------------------------------------------ the network
static uint32_t vip_of(int node) { return L.subnet | (uint32_t)(node + 1); }

static void make_node(NodeInfo *n, int id) {
    memset(n, 0, sizeof *n);
    n->ip = vip_of(id);
    n->mac = L.mac;
    n->id = (int8_t)id;
    n->connected = 1;
    memcpy(n->name, L.user.name, 32);
    n->version = (int16_t)L.version;
}

static void drop_node(int i, uint32_t why) {  // host: a station left / timed out / was rejected
    char b[64];
    LOG("[ldn] node %d (%s) gone (%u)\n", i, astr(&L.real[i], b), why);
    memset(&L.net.ldn.nodes[i], 0, sizeof(NodeInfo));
    memset(&L.real[i], 0, sizeof L.real[i]);
    L.node_from[i] = 0;
    L.updates[i] |= 2;
    if (L.net.ldn.count > 1) L.net.ldn.count--;
    netinfo_all();
    signal_event();
}

static void leave_network(uint32_t reason) {  // ours ends: tell the others
    if (L.state == ST_AP_CREATED) {
        for (int i = 1; i < 8; i++)
            if (L.net.ldn.nodes[i].connected) send_bye(P_LEAVE, &L.real[i], L.port[i], reason, 0xff);
    } else if (L.state == ST_STATION_CONNECTED) {
        send_bye(P_LEAVE, &L.real[0], L.port[0], reason, L.my_id);
    }
    memset(&L.net, 0, sizeof L.net);
    memset(L.real, 0, sizeof L.real);
    memset(L.node_from, 0, sizeof L.node_from);
    memset(L.updates, 0, sizeof L.updates);
    L.my_id = 0;
}

// ------------------------------------------------------------------ receiving (the thread, L.mu held)
// A player's address isn't taken over by whoever claims its id (online the trackers show the ids): a packet with a
// known id from another address is still handled (a player with several addresses sends from either; what it carries is
// guarded on its own: Pia's encryption, the session token, the session id), but the address we send to stays, until
// the known one has been silent for 30 s (roaming).
static Peer *peer_for(const LanAddr *ip, uint16_t port, uint64_t id) {
    for (int i = 0; i < L.npeers; i++)
        if (L.peers[i].id == id) {
            if (lan_addr_eq(&L.peers[i].ip, ip)) L.peers[i].port = port;
            else if (now_ms() - L.peers[i].seen >= 30000) {
                char a[64];
                LOG("[ldn] peer %016llx moved to %s\n", (unsigned long long)id, astr(ip, a));
                L.peers[i].ip = *ip, L.peers[i].port = port;
            }
            return &L.peers[i];
        }
    int slot = L.npeers < 32 ? L.npeers++ : 0;
    if (slot == 0 && L.npeers == 32)  // full: the oldest
        for (int i = 1; i < 32; i++)
            if (L.peers[i].seen < L.peers[slot].seen) slot = i;
    memset(&L.peers[slot], 0, sizeof(Peer));
    L.peers[slot].ip = *ip, L.peers[slot].port = port, L.peers[slot].id = id;
    char b[64];
    LOG("[ldn] new peer %s:%u\n", astr(ip, b), port);
    return &L.peers[slot];
}

static void on_join(const PktJoin *j, const LanAddr *ip, uint16_t port, uint64_t from) {
    if (L.state != ST_AP_CREATED || memcmp(j->session, L.net.id.session, 16)) {
        LOG("[ldn] %llu: JOIN ignored (state %d, session %s)\n", (unsigned long long)now_ms() % 100000, L.state,
            memcmp(j->session, L.net.id.session, 16) ? "other" : "same");
        return;
    }
    for (int i = 1; i < 8; i++)  // already in: say so again
        if (L.net.ldn.nodes[i].connected && L.node_from[i] == from) {
            L.node_seen[i] = now_ms();
            LOG("[ldn] %llu: JOIN again from node %d\n", (unsigned long long)now_ms() % 100000, i);
            send_net(P_ACCEPT, i);
            return;
        }
    uint32_t why = 0;
    if (L.policy == 1) why = 1;  // reject all
    if (L.sec.len && (j->sec.len != L.sec.len || memcmp(j->sec.pass, L.sec.pass, L.sec.len))) why = 2;
    int slot = -1;
    for (int i = 1; i < L.net.ldn.max && i < 8; i++)
        if (!L.net.ldn.nodes[i].connected) { slot = i; break; }
    if (slot < 0) why = 3;
    char b[64];
    if (why) {
        LOG("[ldn] join from %s refused (%u)\n", astr(ip, b), why);
        PktBye p;
        memset(&p, 0, sizeof p);
        hdr(&p.h, P_REJECT);
        memcpy(p.session, j->session, 16);
        p.reason = why;
        send_to(ip, port, &p, sizeof p);
        return;
    }
    NodeInfo *n = &L.net.ldn.nodes[slot];
    *n = j->node;
    n->name[32] = 0;
    n->ip = vip_of(slot);
    n->id = (int8_t)slot;
    n->connected = 1;
    L.real[slot] = *ip, L.port[slot] = port, L.node_from[slot] = from, L.node_seen[slot] = now_ms();
    L.net.ldn.count++;
    L.updates[slot] |= 1;
    LOG("[ldn] %llu: %s:%u joined as node %d (%s)\n", (unsigned long long)now_ms() % 100000, astr(ip, b), port, slot, n->name);
    send_net(P_ACCEPT, slot);
    for (int i = 1; i < 8; i++)
        if (i != slot && L.net.ldn.nodes[i].connected) send_net(P_NETINFO, i);
    signal_event();
}

static void on_net(const PktNet *p, const LanAddr *ip, uint16_t port, bool accept) {
    // (ACCEPT only from the host we asked to join, NETINFO only from the host we are in)
    bool joining = L.state == ST_STATION && L.join == 0 && accept && lan_addr_eq(ip, &L.join_ip);
    if (!joining && !(L.state == ST_STATION_CONNECTED && !memcmp(p->net.id.session, L.net.id.session, 16) && lan_addr_eq(ip, &L.real[0]))) {
        if (accept) LOG("[ldn] %llu: ACCEPT ignored (state %d, join %d)\n", (unsigned long long)now_ms() % 100000, L.state, L.join);
        return;
    }
    if (p->your_id < 1 || p->your_id > 7) return;
    NetworkInfo old = L.net;
    L.net = p->net;
    L.subnet = L.net.ldn.nodes[0].ip & 0xffffff00u;
    for (int i = 0; i < 8; i++) memset(&L.real[i], 0, sizeof L.real[i]), memcpy(L.real[i].b, p->real[i], 16);
    L.real[0] = *ip, L.port[0] = port;  // the host as we see it
    L.my_id = p->your_id;
    L.node_seen[0] = now_ms();
    for (int i = 0; i < 8; i++) {
        bool was = old.ldn.nodes[i].connected, is = L.net.ldn.nodes[i].connected;
        if (joining || was != is) L.updates[i] |= is ? 1 : 2;
    }
    if (joining) {
        L.join = 1;
        char b[64];
        LOG("[ldn] joined %s as node %d\n", astr(ip, b), L.my_id);
        set_state(ST_STATION_CONNECTED);
    } else if (memcmp(&old, &L.net, sizeof old)) {
        signal_event();
    }
}

static void on_packet(const uint8_t *buf, int n, const LanAddr *ip, uint16_t port) {
    if (n < (int)sizeof(PktHdr)) return;
    const PktHdr *h = (const PktHdr *)buf;
    if (h->magic != PKT_MAGIC || h->version != PKT_VERSION || h->from == L.self) return;
    if (h->port) port = h->port;  // (answers go to its control socket, also for what its sweep socket sent)
    Peer *pe = peer_for(ip, port, h->from);
    pe->seen = now_ms();
    switch (h->type) {
    case P_NEX:
        nex_on_peer(h->from, buf + sizeof(PktHdr), (size_t)n - sizeof(PktHdr));
        break;
    case P_COOP:
        coop_on_packet(h->from, buf + sizeof(PktHdr), (size_t)n - sizeof(PktHdr));
        break;
    case P_HELLO:
        if (n < (int)sizeof(PktHello)) return;
        {
            const PktHello *p = (const PktHello *)buf;
            memcpy(pe->name, p->name, 32);
            pe->name[32] = 0;
            pe->state = p->state, pe->count = p->count, pe->max = p->max;
            if (p->reply) {
                PktHello r;
                make_hello(&r, false);
                send_to(ip, port, &r, sizeof r);
            }
        }
        break;
    case P_PROBE:
        if (L.state == ST_AP_CREATED) {
            PktOffer o;
            hdr(&o.h, P_OFFER);
            o.net = L.net;
            send_to(ip, port, &o, sizeof o);
        }
        break;
    case P_OFFER:
        if (n < (int)sizeof(PktOffer)) return;
        pe->offer = ((const PktOffer *)buf)->net;
        pe->offer_time = now_ms();
        pe->state = 2;
        break;
    case P_JOIN:
        if (n >= (int)sizeof(PktJoin)) on_join((const PktJoin *)buf, ip, port, h->from);
        break;
    case P_ACCEPT:
    case P_NETINFO:
        if (n >= (int)sizeof(PktNet)) on_net((const PktNet *)buf, ip, port, h->type == P_ACCEPT);
        break;
    case P_REJECT:  // (only the host we asked)
        if (L.state == ST_STATION && L.join == 0 && lan_addr_eq(ip, &L.join_ip)) L.join = 2;
        break;
    case P_ALIVE:
    case P_LEAVE: {
        if (n < (int)sizeof(PktBye)) return;
        const PktBye *p = (const PktBye *)buf;
        if (memcmp(p->session, L.net.id.session, 16)) return;
        if (L.state == ST_AP_CREATED) {
            for (int i = 1; i < 8; i++)
                if (L.net.ldn.nodes[i].connected && L.node_from[i] == h->from && lan_addr_eq(ip, &L.real[i])) {
                    if (h->type == P_ALIVE) L.node_seen[i] = now_ms();
                    else drop_node(i, p->reason);
                }
        } else if (L.state == ST_STATION_CONNECTED && h->type == P_LEAVE && lan_addr_eq(ip, &L.real[0])) {
            LOG("[ldn] the host closed the network\n");
            leave_network(0);
            L.reason = DR_DESTROYED_BY_USER;
            set_state(ST_STATION);
        }
        break;
    }
    }
}

// ------------------------------------------------------------------ the thread
static void manual_resolve(void) {  // (L.mu held; names resolve without it below)
    Manual m[16];
    int nm = 0;
    char t[48];
    for (const char *p = g_settings.lan_peers; nm < 16 && (p = next_tok(p, t, sizeof t));) {
        memset(&m[nm], 0, sizeof m[nm]);
        strlcpy(m[nm].text, t, sizeof m[nm].text);
        nm++;
    }
    pthread_mutex_unlock(&L.mu);
    for (int i = 0; i < nm; i++) m[i].ok = lan_addr_resolve(m[i].text, &m[i].ip);
    pthread_mutex_lock(&L.mu);
    memcpy(L.manual, m, sizeof m);
    L.nmanual = nm;
}

static void tick(void) {  // (L.mu held)
    uint64_t t = now_ms();
    if (!L.t_ifs || t - L.t_ifs > 10000) { ifaces_refresh(); L.t_ifs = t; }
    if (L.manual_dirty || !L.t_resolve || t - L.t_resolve > 30000) {
        L.manual_dirty = false;
        L.t_resolve = t;
        manual_resolve();
    }
    if (t - L.t_punch >= 500) {  // online: HELLOs (answer wanted) to each other player not heard yet
        L.t_punch = t;
        int k = 0;
        for (int i = 0; i < L.ncand; i++) {
            if (t > L.cand[i].until) continue;
            L.cand[k++] = L.cand[i];
            bool heard = false;
            for (int j = 0; j < L.npeers; j++)
                if (L.peers[j].id == L.cand[i].id && t - L.peers[j].seen < 3000) heard = true;
            if (heard) continue;
            PktHello h;
            make_hello(&h, true);
            send_to(&L.cand[i].a, L.cand[i].port, &h, sizeof h);
        }
        L.ncand = k;
    }
    bool active = L.state >= ST_INIT;
    if (!L.t_sweep || t - L.t_sweep > (active ? 5000u : 30000u)) {
        L.t_sweep = L.t_hello = t;
        hello_all(true);
    } else if (t - L.t_hello > 2000) {
        L.t_hello = t;
        hello_all(false);
    }
    if (t - L.t_keep > 1000) {
        L.t_keep = t;
        if (L.state == ST_AP_CREATED) {
            netinfo_all();
            for (int i = 1; i < 8; i++)
                if (L.net.ldn.nodes[i].connected && t - L.node_seen[i] > 6000) drop_node(i, DR_SIGNAL_LOST);
        } else if (L.state == ST_STATION_CONNECTED) {
            send_bye(P_ALIVE, &L.real[0], L.port[0], 0, L.my_id);
            if (t - L.node_seen[0] > 6000) {
                LOG("[ldn] the host stopped answering\n");
                leave_network(DR_SIGNAL_LOST);
                L.reason = DR_SIGNAL_LOST;
                set_state(ST_STATION);
            }
        }
    }
}

static void *lan_thread(void *arg) {
    (void)arg;
    static uint8_t buf[2048];
    for (;;) {
        hpollfd pf[2] = {{.fd = L.sock, .events = POLLIN}, {.fd = L.sock6, .events = POLLIN}};
        int np = L.sock6 != HSOCK_BAD ? 2 : 1;
        int r = L.sock != HSOCK_BAD ? hpoll(pf, np, 100) : (sleep_ms(100), 0);
        pthread_mutex_lock(&L.mu);
        for (int k = 0; r > 0 && k < np; k++)
            for (;;) {
                struct sockaddr_storage from;
                hsocklen_t fl = sizeof from;
                int n = recvfrom(pf[k].fd, (char *)buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
                if (n < 0) break;
                uint16_t port;
                LanAddr a = lan_addr_from_sa((struct sockaddr *)&from, &port);
                if (k == 1 && online_on_stun(buf, n)) continue;  // (online.c's STUN answers)
                on_packet(buf, n, &a, port);
            }
        tick();
        pthread_mutex_unlock(&L.mu);
    }
    return NULL;
}

void lan_start(void) {
    pthread_mutex_lock(&L.mu);
    if (L.started) { pthread_mutex_unlock(&L.mu); return; }
    L.started = true;
    hsock_startup();
    rand_bytes(&L.self, sizeof L.self);
    rand_bytes(L.mac.raw, 6);
    L.mac.raw[0] = (L.mac.raw[0] & 0xfe) | 0x02;  // locally administered, unicast
    if (gethostname(L.hostname, sizeof L.hostname - 1)) strcpy(L.hostname, "Player");
    L.hostname[32] = 0;
    L.manual_dirty = true;
    if (!ENV("LARECOMP_LAN_OFF")) {
        hsock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        int one = 1;
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one);
#ifdef _WIN32
        BOOL no = FALSE;
        DWORD ret;
        WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &no, sizeof no, NULL, 0, &ret, NULL, NULL);
#endif
        struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(LAN_PORT)};
        if (bind(s, (struct sockaddr *)&a, sizeof a)) {
            // (another game on this computer has the port: answers still come back to an own port, but broadcasts
            // and sweeps from others reach only the first)
            LOG("[ldn] UDP %d is taken (another game here?): using any port\n", LAN_PORT);
            a.sin_port = 0;
            bind(s, (struct sockaddr *)&a, sizeof a);
        }
        hsock_nonblock(s, true);
        int buf = 1 << 20;
        setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&buf, sizeof buf);
        L.sock = s;
        hsocklen_t al = sizeof a;
        if (!getsockname(s, (struct sockaddr *)&a, &al)) L.port_self = ntohs(a.sin_port);
        L.sweep = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (L.sweep != HSOCK_BAD) {
            hsock_nonblock(L.sweep, true);
            setsockopt(L.sweep, SOL_SOCKET, SO_SNDBUF, (const char *)&buf, sizeof buf);
        }
        // IPv6, for typed IPv6 addresses only: its own socket (IPv6 only) on the same port
        L.sock6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        if (L.sock6 != HSOCK_BAD) {
            int on = 1;
            setsockopt(L.sock6, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&on, sizeof on);
#ifdef _WIN32
            WSAIoctl(L.sock6, _WSAIOW(IOC_VENDOR, 12), &no, sizeof no, NULL, 0, &ret, NULL, NULL);
#endif
            struct sockaddr_in6 a6;
            memset(&a6, 0, sizeof a6);
            a6.sin6_family = AF_INET6;
            a6.sin6_port = htons(L.port_self);
            if (bind(L.sock6, (struct sockaddr *)&a6, sizeof a6)) {
                LOG("[ldn] no IPv6 on UDP %u\n", L.port_self);
                hsock_close(L.sock6);
                L.sock6 = HSOCK_BAD;
            } else {
                hsock_nonblock(L.sock6, true);
            }
        }
        LOG("[ldn] LAN discovery on UDP %d%s\n", L.port_self, L.sock6 != HSOCK_BAD ? " (IPv4, IPv6 for typed addresses)" : "");
    }
    pthread_t th;
    pthread_create(&th, NULL, lan_thread, NULL);
    pthread_detach(th);
    pthread_mutex_unlock(&L.mu);
    if (L.sock6 != HSOCK_BAD) online_start();
}

// ------------------------------------------------------------------ for online.c
int lan_search_state(void) {
    pthread_mutex_lock(&L.mu);
    int s = L.state == ST_STATION_CONNECTED || (L.state == ST_AP_CREATED && L.net.ldn.count > 1) ? 2
          : L.state >= ST_INIT && L.state != ST_ERROR ? 1 : 0;
    pthread_mutex_unlock(&L.mu);
    return s;
}
uint64_t lan_self_id(void) { return L.self; }
uint16_t lan_port(void) { return L.port_self; }
bool lan_send6(const LanAddr *a, uint16_t port, const void *p, size_t n) {
    if (L.sock6 == HSOCK_BAD) return false;
    struct sockaddr_storage ss;
    hsocklen_t sl = lan_addr_to_sa(a, port, AF_INET6, &ss);
    return sl && sendto(L.sock6, (const char *)p, (int)n, 0, (struct sockaddr *)&ss, sl) >= 0;
}
int lan_global_v6(LanAddr *out, int max) {
    pthread_mutex_lock(&L.mu);
    int n = L.sock6 == HSOCK_BAD ? 0 : L.nv6;
    if (out) {
        if (n > max) n = max;
        memcpy(out, L.v6a, (size_t)n * sizeof *out);
    }
    pthread_mutex_unlock(&L.mu);
    return n;
}
void lan_online_peer(const LanAddr *a, uint16_t port, uint64_t id) {
    pthread_mutex_lock(&L.mu);
    uint64_t until = now_ms() + 60000;  // (punched for a minute after the tracker last named it)
    int i = 0;
    while (i < L.ncand && !(lan_addr_eq(&L.cand[i].a, a) && L.cand[i].port == port)) i++;
    if (i == L.ncand) {
        if (L.ncand == 16) i = 0;  // (full: the first, the oldest)
        else L.ncand++;
        L.cand[i].a = *a, L.cand[i].port = port;
        L.t_punch = 0;  // (at once: the other side punches now too)
    }
    L.cand[i].id = id, L.cand[i].until = until;
    pthread_mutex_unlock(&L.mu);
}

// ------------------------------------------------------------------ for bsd.c
bool lan_sockets_allowed(void) {
    const char *e = ENV("LARECOMP_LAN_SOCKETS");
    if (e) return atoi(e) != 0;
    return L.state >= ST_INIT || g_settings.online;  // (online: the game's internet play, runtime/online.c)
}
uint32_t lan_own_vip(void) {
    pthread_mutex_lock(&L.mu);
    uint32_t v = (L.state == ST_AP_CREATED || L.state == ST_STATION_CONNECTED) ? htonl(vip_of(L.my_id)) : 0;
    pthread_mutex_unlock(&L.mu);
    return v;
}
bool lan_vip_is_local_subnet(uint32_t vip) {
    pthread_mutex_lock(&L.mu);
    bool r = (L.state == ST_AP_CREATED || L.state == ST_STATION_CONNECTED) &&
             (ntohl(vip) & 0xffffff00u) == L.subnet;
    pthread_mutex_unlock(&L.mu);
    return r;
}
// ------------------------------------------------------------------ for nex.c (online play: the game servers' messages)
static bool peer_send_type(uint64_t id, int type, const void *p, size_t n) {
    uint8_t b[1400];
    if (n > sizeof b - sizeof(PktHdr)) return false;
    pthread_mutex_lock(&L.mu);
    bool ok = false;
    for (int i = 0; i < L.npeers; i++)
        if (L.peers[i].id == id && now_ms() - L.peers[i].seen < 15000) {
            hdr((PktHdr *)b, type);
            memcpy(b + sizeof(PktHdr), p, n);
            send_to(&L.peers[i].ip, L.peers[i].port, b, sizeof(PktHdr) + n);
            ok = true;
            break;
        }
    pthread_mutex_unlock(&L.mu);
    return ok;
}
bool lan_peer_send(uint64_t id, const void *p, size_t n) { return peer_send_type(id, P_NEX, p, n); }
bool lan_coop_send(uint64_t id, const void *p, size_t n) { return peer_send_type(id, P_COOP, p, n); }
int lan_peer_ids(uint64_t *ids, int max) {  // the other games heard in the last 10 s
    pthread_mutex_lock(&L.mu);
    int n = 0;
    for (int i = 0; i < L.npeers && n < max; i++)
        if (now_ms() - L.peers[i].seen < 10000) ids[n++] = L.peers[i].id;
    pthread_mutex_unlock(&L.mu);
    return n;
}

// online play: a player's made-up 10.250.x.y (lan_online_vip) <-> its real address (the one its packets come from)
static bool online_vip_to_real(uint32_t vip, LanAddr *real) {  // (L.mu held)
    if (!g_settings.online || (ntohl(vip) & 0xffff0000u) != 0x0afa0000u) return false;
    if (vip == lan_online_vip(L.self)) { *real = lan_addr_v4(htonl(0x7f000001u)); return true; }
    for (int i = 0; i < L.npeers; i++)
        if (lan_online_vip(L.peers[i].id) == vip && now_ms() - L.peers[i].seen < 60000) { *real = L.peers[i].ip; return true; }
    return false;
}
static uint32_t online_real_to_vip(const LanAddr *real) {  // (L.mu held) 0: not a player's
    if (!g_settings.online) return 0;
    for (int i = 0; i < L.npeers; i++)
        if (lan_addr_eq(&L.peers[i].ip, real)) return lan_online_vip(L.peers[i].id);
    return 0;
}

bool lan_vip_to_real(uint32_t vip, LanAddr *real) {
    uint32_t v = ntohl(vip);
    bool r = false;
    pthread_mutex_lock(&L.mu);
    if (online_vip_to_real(vip, real)) { pthread_mutex_unlock(&L.mu); return true; }
    if ((L.state == ST_AP_CREATED || L.state == ST_STATION_CONNECTED) && (v & 0xffffff00u) == L.subnet) {
        int id = (int)(v & 0xff) - 1;
        if (id == L.my_id) *real = lan_addr_v4(htonl(0x7f000001u)), r = true;
        else if (id >= 0 && id < 8 && L.net.ldn.nodes[id].connected && lan_addr_set(&L.real[id])) *real = L.real[id], r = true;
    }
    pthread_mutex_unlock(&L.mu);
    return r;
}
uint32_t lan_real_to_vip(const LanAddr *real) {
    uint32_t v = lan_addr_get_v4(real);
    pthread_mutex_lock(&L.mu);
    if (L.state == ST_AP_CREATED || L.state == ST_STATION_CONNECTED) {
        if (is_own_ip(real)) v = htonl(vip_of(L.my_id));
        else
            for (int i = 0; i < 8; i++)
                if (i != L.my_id && L.net.ldn.nodes[i].connected && lan_addr_eq(&L.real[i], real)) { v = htonl(vip_of(i)); break; }
    } else {
        uint32_t o = online_real_to_vip(real);
        if (o) v = o;
    }
    pthread_mutex_unlock(&L.mu);
    return v;
}
int lan_broadcast_targets(LanAddr *real, int max) {
    int n = 0;
    pthread_mutex_lock(&L.mu);
    if (L.state == ST_AP_CREATED || L.state == ST_STATION_CONNECTED)
        for (int i = 0; i < 8 && n < max; i++)
            if (i != L.my_id && L.net.ldn.nodes[i].connected && lan_addr_set(&L.real[i])) real[n++] = L.real[i];
    pthread_mutex_unlock(&L.mu);
    return n;
}

// ------------------------------------------------------------------ for the menu
int lan_peers(LanPeerInfo *out, int max) {
    lan_start();
    int n = 0;
    uint64_t t = now_ms();
    pthread_mutex_lock(&L.mu);
    for (int i = 0; i < L.npeers && n < max; i++) {
        Peer *p = &L.peers[i];
        if (t - p->seen > 10000) continue;
        LanPeerInfo *o = &out[n++];
        memset(o, 0, sizeof *o);
        snprintf(o->name, sizeof o->name, "%s", p->name[0] ? p->name : "?");
        char b[64];
        snprintf(o->addr, sizeof o->addr, "%s", astr(&p->ip, b));
        o->state = p->state, o->players = p->count, o->max = p->max;
        o->age_ms = (int)(t - p->seen);
        for (int k = 0; k < L.nmanual; k++)
            if (L.manual[k].ok && lan_addr_eq(&L.manual[k].ip, &p->ip)) o->manual = true;
        for (int k = 0; k < L.ncand; k++)
            if (L.cand[k].id == p->id) o->online = true;
    }
    pthread_mutex_unlock(&L.mu);
    return n;
}
int lan_local_addrs(char (*out)[48], int max) {
    lan_start();
    int n = 0;
    pthread_mutex_lock(&L.mu);
    for (int i = 0; i < L.nifs && n < max; i++) {
        uint32_t m = ntohl(L.ifs[i].mask);
        int pl = 0;
        while (pl < 32 && (m & (0x80000000u >> pl))) pl++;
        char b[16];
        snprintf(out[n++], 48, "%s/%d", ipstr(L.ifs[i].ip, b), pl);
    }
    for (int i = 0; i < L.nv6 && n < max; i++) snprintf(out[n++], 48, "%s", L.v6[i]);
    pthread_mutex_unlock(&L.mu);
    return n;
}
const char *lan_status(char *buf, int size) {
    lan_start();
    pthread_mutex_lock(&L.mu);
    const char *s = L.sock == HSOCK_BAD ? "off" : "";
    switch (L.state) {
    case ST_NONE: case ST_ERROR: snprintf(buf, size, "%s", *s ? s : "idle"); break;
    case ST_INIT: snprintf(buf, size, "local wireless menu"); break;
    case ST_AP: snprintf(buf, size, "opening a network"); break;
    case ST_AP_CREATED: snprintf(buf, size, "hosting (%d/%d players)", L.net.ldn.count, L.net.ldn.max); break;
    case ST_STATION: snprintf(buf, size, "searching"); break;
    case ST_STATION_CONNECTED: snprintf(buf, size, "connected (%d/%d players)", L.net.ldn.count, L.net.ldn.max); break;
    }
    pthread_mutex_unlock(&L.mu);
    return buf;
}
void lan_manual_changed(void) {
    pthread_mutex_lock(&L.mu);
    L.manual_dirty = true;
    L.t_sweep = 0;  // (the next tick says hello to them)
    pthread_mutex_unlock(&L.mu);
}
bool lan_manual_add(const char *addr) {
    char t[48];
    size_t k = 0;
    for (const char *p = addr; *p && k < sizeof t - 1; p++)
        if (*p != ' ' && *p != ',' && *p != ';') t[k++] = *p;
    t[k] = 0;
    if (!k) return false;
    LanAddr a;
    if (!lan_addr_resolve(t, &a)) return false;
    char tok[48];
    for (const char *p = g_settings.lan_peers; (p = next_tok(p, tok, sizeof tok));)
        if (!strcmp(tok, t)) return true;
    size_t len = strlen(g_settings.lan_peers);
    if (len + k + 2 >= sizeof g_settings.lan_peers) return false;
    if (len) strlcat(g_settings.lan_peers, ",", sizeof g_settings.lan_peers);
    strlcat(g_settings.lan_peers, t, sizeof g_settings.lan_peers);
    settings_save();
    lan_manual_changed();
    return true;
}
void lan_manual_remove(const char *addr) {
    char out[sizeof g_settings.lan_peers] = "", tok[48];
    for (const char *p = g_settings.lan_peers; (p = next_tok(p, tok, sizeof tok));) {
        if (!strcmp(tok, addr)) continue;
        if (out[0]) strlcat(out, ",", sizeof out);
        strlcat(out, tok, sizeof out);
    }
    strlcpy(g_settings.lan_peers, out, sizeof g_settings.lan_peers);
    settings_save();
    lan_manual_changed();
}

// ------------------------------------------------------------------ ldn:u
static bool filter_ok(const NetworkInfo *n, const ScanFilter *f) {
    if ((f->flag & 1) && f->id.intent.lcid != n->id.intent.lcid) return false;
    if ((f->flag & 2) && memcmp(f->id.session, n->id.session, 16)) return false;
    if ((f->flag & 4) && f->type != n->common.type) return false;
    if ((f->flag & 16) && (f->ssid.len != n->common.ssid.len || memcmp(f->ssid.raw, n->common.ssid.raw, f->ssid.len)))
        return false;
    if ((f->flag & 32) && f->id.intent.scene != n->id.intent.scene) return false;
    return true;
}

// Scan: PROBE everyone (with the sweep) and collect the offers for a moment (L.mu held; released while waiting)
static int scan(NetworkInfo *out, int max, const ScanFilter *f) {
    probe_all(true);
    for (int w = 0; w < 30; w++) {  // 300 ms
        pthread_mutex_unlock(&L.mu);
        sleep_ms(10);
        pthread_mutex_lock(&L.mu);
    }
    int n = 0;
    uint64_t t = now_ms();
    for (int i = 0; i < L.npeers && n < max; i++) {
        Peer *p = &L.peers[i];
        if (!p->offer_time || t - p->offer_time > 2500 || !p->offer.ldn.count) continue;
        if (f && !filter_ok(&p->offer, f)) continue;
        out[n++] = p->offer;
    }
    return n;
}

static Peer *find_host(const uint8_t session[16]) {
    uint64_t t = now_ms();
    for (int i = 0; i < L.npeers; i++)
        if (L.peers[i].offer_time && t - L.peers[i].offer_time < 5000 && !memcmp(L.peers[i].offer.id.session, session, 16))
            return &L.peers[i];
    return NULL;
}

static uint32_t create_network(const SecurityConfig *sec, const SecurityParameter *sp, const UserConfig *user,
                               const NetworkConfig *cfg) {
    if (L.state != ST_AP) return R_INVALID_STATE;
    L.sec = *sec;
    L.user = *user;
    L.user.name[32] = 0;
    L.version = cfg->version;
    memset(&L.net, 0, sizeof L.net);
    L.net.id.intent = cfg->intent;
    if (sp) {
        memcpy(L.net.id.session, sp->session, 16);
        memcpy(L.net.ldn.random, sp->random, 16);
    } else {
        rand_bytes(L.net.id.session, 16);
        rand_bytes(L.net.ldn.random, 16);
    }
    L.net.common.bssid = L.mac;
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) L.net.common.ssid.raw[i] = hex[(L.net.id.session[i / 2] >> (i % 2 ? 0 : 4)) & 15];
    L.net.common.ssid.len = 16;
    L.net.common.channel = cfg->channel ? (int16_t)cfg->channel : 6;
    L.net.common.link = 3;
    L.net.common.type = 2;
    L.net.ldn.security = sec->mode;
    L.net.ldn.policy = L.policy;
    L.net.ldn.max = cfg->max < 1 ? 1 : cfg->max > 8 ? 8 : cfg->max;
    L.net.ldn.count = 1;
    L.net.ldn.adsize = L.adsize;
    memcpy(L.net.ldn.ad, L.ad, L.adsize);
    uint8_t sub;
    rand_bytes(&sub, 1);
    L.subnet = 0xa9fe0000u | ((uint32_t)(sub % 254 + 1) << 8);  // 169.254.S.0
    L.my_id = 0;
    make_node(&L.net.ldn.nodes[0], 0);
    memset(L.updates, 0, sizeof L.updates);
    memset(L.real, 0, sizeof L.real);
    L.updates[0] = 1;
    L.reason = DR_NONE;
    char b[16];
    LOG("[ldn] hosting: lcid %016llx scene %u, max %d, version %d, vip %s, %s\n",
        (unsigned long long)cfg->intent.lcid, cfg->intent.scene, L.net.ldn.max, cfg->version,
        ipstr(htonl(vip_of(0)), b), sp ? "private" : "open");
    set_state(ST_AP_CREATED);
    hello_all(false);
    return 0;
}

static uint32_t connect_to(const uint8_t session[16], const SecurityConfig *sec, const UserConfig *user, uint16_t version) {
    if (L.state != ST_STATION) return R_INVALID_STATE;
    Peer *h = find_host(session);
    for (int tries = 0; !h && tries < 4; tries++) {  // (ConnectPrivate comes without a Scan: look for it)
        scan(NULL, 0, NULL);
        h = find_host(session);
    }
    if (!h) { LOG("[ldn] connect: host not found\n"); return R_CONNECT_NOT_FOUND; }
    L.user = *user;
    L.user.name[32] = 0;
    L.version = version;
    PktJoin j;
    memset(&j, 0, sizeof j);
    hdr(&j.h, P_JOIN);
    memcpy(j.session, session, 16);
    j.node.mac = L.mac;
    j.node.connected = 1;
    memcpy(j.node.name, L.user.name, 32);
    j.node.version = (int16_t)version;
    j.sec = *sec;
    LanAddr ip = h->ip;
    uint16_t port = h->port;
    uint64_t host_id = h->id;
    L.join = 0;
    L.join_ip = ip;
    char b[64];
    LOG("[ldn] %llu: joining %s:%u\n", (unsigned long long)now_ms() % 100000, astr(&ip, b), port);
    for (int i = 0; i < 300 && L.join == 0; i++) {  // 3 s
        if (i % 20 == 0) send_to(&ip, port, &j, sizeof j);
        pthread_mutex_unlock(&L.mu);
        sleep_ms(10);
        pthread_mutex_lock(&L.mu);
    }
    if (L.join == 1) { L.node_from[0] = 0; (void)host_id; return 0; }
    LOG("[ldn] %llu: connect: %s\n", (unsigned long long)now_ms() % 100000, L.join == 2 ? "refused" : "no answer");
    return L.join == 2 ? R_CONNECT_REJECTED : R_CONNECT_TIMEOUT;
}

static void write_buf(IpcBuf *b, const void *p, size_t n) {
    if (b && b->addr && b->size) memcpy((void *)(uintptr_t)b->addr, p, b->size < n ? b->size : n);
}

static void ldn_user(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    pthread_mutex_lock(&L.mu);
    uint32_t r = 0;
    int cmd = (int)req->cmd;
    if (cmd != 0 && cmd != 1 && cmd != 2 && cmd != 3 && cmd != 101 && cmd != 102 && cmd != 103)
        LOG("[ldn] cmd %d (state %d)\n", cmd, L.state);
    switch (cmd) {
    case 0: OUT(uint32_t, 0) = (uint32_t)L.state; resp_size(resp, 4); break;  // GetState
    case 1:  // GetNetworkInfo
        if (L.state != ST_AP_CREATED && L.state != ST_STATION_CONNECTED) { r = R_INVALID_STATE; break; }
        write_buf(out_buf(req, 0), &L.net, sizeof L.net);
        break;
    case 2:  // GetIpv4Address
        if (L.state != ST_AP_CREATED && L.state != ST_STATION_CONNECTED) { r = R_INVALID_STATE; break; }
        OUT(uint32_t, 0) = vip_of(L.my_id);
        OUT(uint32_t, 4) = 0xffffff00u;
        resp_size(resp, 8);
        break;
    case 3: OUT(uint32_t, 0) = L.reason; resp_size(resp, 4); break;  // GetDisconnectReason
    case 4:  // GetSecurityParameter
        if (L.state != ST_AP_CREATED && L.state != ST_STATION_CONNECTED) { r = R_INVALID_STATE; break; }
        memcpy(resp->data, L.net.ldn.random, 16);
        memcpy(resp->data + 16, L.net.id.session, 16);
        resp_size(resp, 32);
        break;
    case 5: {  // GetNetworkConfig
        if (L.state != ST_AP_CREATED && L.state != ST_STATION_CONNECTED) { r = R_INVALID_STATE; break; }
        NetworkConfig c;
        memset(&c, 0, sizeof c);
        c.intent = L.net.id.intent;
        c.channel = (uint16_t)L.net.common.channel;
        c.max = L.net.ldn.max;
        c.version = (uint16_t)L.net.ldn.nodes[0].version;
        memcpy(resp->data, &c, sizeof c);
        resp_size(resp, sizeof c);
        break;
    }
    case 100: {  // AttachStateChangeEvent
        uint32_t w, rd;
        if (!L.event) L.event = kernel_create_event_pair(&w, &rd);
        else rd = kernel_new_handle(L.event);
        resp->copy_handles[resp->ncopy++] = rd;
        break;
    }
    case 101: {  // GetNetworkInfoLatestUpdate
        if (L.state != ST_AP_CREATED && L.state != ST_STATION_CONNECTED) { r = R_INVALID_STATE; break; }
        write_buf(out_buf(req, 0), &L.net, sizeof L.net);
        IpcBuf *u = out_buf(req, 1);
        if (u && u->addr) {
            uint8_t up[8 * 8] = {0};
            for (int i = 0; i < 8; i++) up[i * 8] = L.updates[i];
            write_buf(u, up, sizeof up);
        }
        memset(L.updates, 0, sizeof L.updates);
        break;
    }
    case 102:  // Scan
    case 103: {  // ScanPrivate
        if (L.state < ST_AP || L.state == ST_ERROR) { r = R_INVALID_STATE; break; }
        ScanFilter f;
        memcpy(&f, req->data + 8, sizeof f);
        IpcBuf *b = out_buf(req, 0);
        int max = b ? (int)(b->size / sizeof(NetworkInfo)) : 0;
        NetworkInfo found[8];
        int n = scan(found, max < 8 ? max : 8, &f);
        if (n) write_buf(b, found, n * sizeof(NetworkInfo));
        if (n) LOG("[ldn] scan (filter %x, lcid %016llx): %d found\n", f.flag, (unsigned long long)f.id.intent.lcid, n);
        OUT(uint32_t, 0) = (uint32_t)n;
        resp_size(resp, 4);
        break;
    }
    case 104: break;  // SetWirelessControllerRestriction
    case 200:  // OpenAccessPoint
        if (L.state != ST_INIT && L.state != ST_AP) { r = R_INVALID_STATE; break; }
        L.adsize = 0;
        L.policy = 0;
        set_state(ST_AP);
        break;
    case 201:  // CloseAccessPoint
    case 204:  // DestroyNetwork
        if (L.state == ST_AP_CREATED) leave_network(DR_DESTROYED_BY_USER);
        if (L.state == ST_AP || L.state == ST_AP_CREATED) set_state(cmd == 201 ? ST_INIT : ST_AP);
        break;
    case 202: {  // CreateNetwork
        SecurityConfig sec;
        UserConfig user;
        NetworkConfig cfg;
        memcpy(&sec, req->data, sizeof sec);
        memcpy(&user, req->data + 0x44, sizeof user);
        memcpy(&cfg, req->data + 0x78, sizeof cfg);
        r = create_network(&sec, NULL, &user, &cfg);
        break;
    }
    case 203: {  // CreateNetworkPrivate (+ an address list, not used: the addresses are ours)
        SecurityConfig sec;
        SecurityParameter sp;
        UserConfig user;
        NetworkConfig cfg;
        memcpy(&sec, req->data, sizeof sec);
        memcpy(&sp, req->data + 0x44, sizeof sp);
        memcpy(&user, req->data + 0x64, sizeof user);
        memcpy(&cfg, req->data + 0x98, sizeof cfg);
        IpcBuf *al = in_buf(req, 0);
        (void)al;
        r = create_network(&sec, &sp, &user, &cfg);
        break;
    }
    case 205: {  // Reject(node)
        uint32_t id = IN(uint32_t, 0);
        if (L.state == ST_AP_CREATED && id >= 1 && id < 8 && L.net.ldn.nodes[id].connected) {
            send_bye(P_LEAVE, &L.real[id], L.port[id], DR_ADMIN, 0xff);
            drop_node((int)id, DR_ADMIN);
        }
        break;
    }
    case 206: {  // SetAdvertiseData
        IpcBuf *b = in_buf(req, 0);
        uint64_t n = b ? b->size : 0;
        if (n > 384) { r = R_INVALID_ARGUMENT; break; }
        L.adsize = (uint16_t)n;
        memset(L.ad, 0, sizeof L.ad);
        if (n) memcpy(L.ad, (const void *)(uintptr_t)b->addr, n);
        if (L.state == ST_AP_CREATED) {
            L.net.ldn.adsize = L.adsize;
            memcpy(L.net.ldn.ad, L.ad, sizeof L.ad);
            netinfo_all();
        }
        break;
    }
    case 207:  // SetStationAcceptPolicy
        L.policy = IN(uint8_t, 0);
        if (L.state == ST_AP_CREATED) L.net.ldn.policy = L.policy;
        break;
    case 208: case 209: break;  // Add / ClearAcceptFilter
    case 300:  // OpenStation
        if (L.state != ST_INIT && L.state != ST_STATION) { r = R_INVALID_STATE; break; }
        L.reason = DR_NONE;
        set_state(ST_STATION);
        probe_all(true);  // (the offers are in when the Scan comes)
        break;
    case 301:  // CloseStation
    case 304:  // Disconnect
        if (L.state == ST_STATION_CONNECTED) { leave_network(DR_USER); L.reason = DR_USER; }
        if (L.state == ST_STATION || L.state == ST_STATION_CONNECTED) set_state(cmd == 301 ? ST_INIT : ST_STATION);
        break;
    case 302: {  // Connect(ConnectNetworkData, NetworkInfo)
        SecurityConfig sec;
        UserConfig user;
        memcpy(&sec, req->data, sizeof sec);
        memcpy(&user, req->data + 0x44, sizeof user);
        uint32_t version = IN(uint32_t, 0x74);
        IpcBuf *b = in_buf(req, 0);
        if (!b || b->size < sizeof(NetworkInfo)) { r = R_INVALID_ARGUMENT; break; }
        const NetworkInfo *ni = (const NetworkInfo *)(uintptr_t)b->addr;
        r = connect_to(ni->id.session, &sec, &user, (uint16_t)version);
        break;
    }
    case 303: {  // ConnectPrivate(SecurityConfig, SecurityParameter, UserConfig, version, option, NetworkConfig)
        SecurityConfig sec;
        SecurityParameter sp;
        UserConfig user;
        memcpy(&sec, req->data, sizeof sec);
        memcpy(&sp, req->data + 0x44, sizeof sp);
        memcpy(&user, req->data + 0x64, sizeof user);
        uint32_t version = IN(uint32_t, 0x94);
        r = connect_to(sp.session, &sec, &user, (uint16_t)version);
        break;
    }
    case 400:  // Initialize
    case 402:  // InitializeSystem2
        if (L.state == ST_NONE || L.state == ST_ERROR) { L.reason = DR_NONE; set_state(ST_INIT); }
        L.t_sweep = 0;  // (sweep now)
        break;
    case 401:  // Finalize
        if (L.state == ST_AP_CREATED || L.state == ST_STATION_CONNECTED) leave_network(DR_USER);
        set_state(ST_NONE);
        break;
    default:
        LOG("[ldn] IUserLocalCommunicationService cmd %d not handled\n", cmd);
    }
    if (r && cmd != 1) LOG("[ldn] cmd %d -> %x\n", cmd, r);
    resp->result = r;
    pthread_mutex_unlock(&L.mu);
}

static void ldn_closed(Service *s) {
    (void)s;
    pthread_mutex_lock(&L.mu);
    if (--L.sessions <= 0) {
        L.sessions = 0;
        if (L.state == ST_AP_CREATED || L.state == ST_STATION_CONNECTED) leave_network(DR_USER);
        if (L.state != ST_NONE) set_state(ST_NONE);
    }
    pthread_mutex_unlock(&L.mu);
}

SERVICE("ldn:u", ldn_u) {
    (void)s;
    if (req->cmd == 0) {  // CreateUserLocalCommunicationService
        lan_start();
        Service *o = service_new("IUserLocalCommunicationService", ldn_user, NULL);
        o->on_close = ldn_closed;
        pthread_mutex_lock(&L.mu);
        L.sessions++;
        pthread_mutex_unlock(&L.mu);
        ipc_return_object(resp, o);
    } else {
        LOG("[ldn] ldn:u cmd %u (ok)\n", req->cmd);
    }
}

RT_ON_RESET(ldn_reset) {  // (the guest's handles are gone: a new event at the next attach)
    pthread_mutex_lock(&L.mu);
    if (L.state == ST_AP_CREATED || L.state == ST_STATION_CONNECTED) leave_network(DR_SYSTEM);
    L.state = ST_NONE;
    L.event = NULL;
    L.sessions = 0;
    pthread_mutex_unlock(&L.mu);
}
