// Local wireless (nn::ldn) over the LAN or a VPN: runtime/services/ldn.c (discovery, the session, ldn:u) and
// runtime/services/bsd.c (bsd:u on the host's sockets). Every running game announces itself (UDP broadcast on each
// interface, plus one packet to every address of a private /24 or smaller, for VPNs where broadcasts don't pass, plus
// the addresses typed in the F12 menu's Multiplayer tab). The game sees an ordinary local wireless network with
// addresses 169.254.x.y; bsd.c turns them into the players' real addresses.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LAN_PORT 11453  // UDP: discovery and the session (ldn_mitm's is 11452)

// A player's real address: IPv6, an IPv4 one as ::ffff:a.b.c.d. Plain IPv6 only comes from an address typed in the
// Multiplayer tab (the search itself is IPv4 only); scope: an IPv6 link-local address's zone ("fe80::1%eth0").
typedef struct { uint8_t b[16]; uint32_t scope; } LanAddr;
static inline LanAddr lan_addr_v4(uint32_t be) {  // (network order)
    LanAddr a = {{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff}, 0};
    a.b[12] = (uint8_t)be, a.b[13] = (uint8_t)(be >> 8), a.b[14] = (uint8_t)(be >> 16), a.b[15] = (uint8_t)(be >> 24);
    return a;
}
static inline bool lan_addr_is_v4(const LanAddr *a) {
    static const uint8_t pre[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    for (int i = 0; i < 12; i++)
        if (a->b[i] != pre[i]) return false;
    return true;
}
static inline uint32_t lan_addr_get_v4(const LanAddr *a) {  // (network order; 0 for an IPv6 one)
    return lan_addr_is_v4(a) ? (uint32_t)a->b[12] | (uint32_t)a->b[13] << 8 | (uint32_t)a->b[14] << 16 | (uint32_t)a->b[15] << 24 : 0;
}
static inline bool lan_addr_set(const LanAddr *a) {
    for (int i = 0; i < 16; i++)
        if (a->b[i] && !(i == 10 || i == 11)) return true;
    return false;
}
static inline bool lan_addr_eq(const LanAddr *a, const LanAddr *b) {
    for (int i = 0; i < 16; i++)
        if (a->b[i] != b->b[i]) return false;
    return true;
}

// ---- for bsd.c (virtual addresses: IPv4, network byte order)
bool lan_sockets_allowed(void);                       // the game is in local wireless (or LARECOMP_LAN_SOCKETS=1)
bool lan_vip_to_real(uint32_t vip, LanAddr *real);    // a node's virtual address -> its real one (own: 127.0.0.1)
// a real source address -> the node's virtual one; else the IPv4 address itself, or 0 (an unknown IPv6 one)
uint32_t lan_real_to_vip(const LanAddr *real);
bool lan_vip_is_local_subnet(uint32_t vip);           // in the network's virtual /24 (incl. its broadcast)
int lan_broadcast_targets(LanAddr *real, int max);    // the other nodes' real addresses
uint32_t lan_own_vip(void);                           // 0 when not in a network

// ---- for the menu (runtime/ui/menu.mm)
typedef struct {
    char name[40];     // the player's name (or the computer's until the game gives one)
    char addr[48];     // "a.b.c.d" or an IPv6 address
    int state;         // 0 idle, 1 in the local wireless menu, 2 hosting, 3 connected to a host
    int players, max;  // when hosting
    bool manual;       // from the typed list
    bool online;       // found through the trackers (online)
    int age_ms;        // since the last packet from it
} LanPeerInfo;
void lan_start(void);                               // the discovery thread (idempotent)
int lan_peers(LanPeerInfo *out, int max);           // the other games seen recently, newest first
int lan_local_addrs(char (*out)[48], int max);      // this computer's addresses (IPv4, then global IPv6)
const char *lan_status(char *buf, int size);        // a line about the local wireless state
// The typed addresses ("1.2.3.4", an IPv6 address, "[::1]", or a host name - IPv4 preferred -, ',' between them):
// settings g_settings.lan_peers
void lan_manual_changed(void);
bool lan_manual_add(const char *addr);              // false: not an address / name that resolves
void lan_manual_remove(const char *addr);

// ---- online (runtime/online.c, over IPv6: players found through WebTorrent trackers; g_settings.online)
// ldn.c for nex.c (online play's game servers talk to each other through the control sockets)
bool lan_peer_send(uint64_t id, const void *p, size_t n);  // to that player's game (false: not heard lately)
int lan_peer_ids(uint64_t *ids, int max);                  // the players heard in the last 10 s
// ldn.c for runtime/hle/coop.c (online co-op): its messages, through the same control sockets
bool lan_coop_send(uint64_t id, const void *p, size_t n);   // (false: not heard lately)
void coop_on_packet(uint64_t from, const uint8_t *p, size_t n);  // (coop.c; called with ldn's lock held: only queue)
static inline uint32_t lan_online_vip(uint64_t id) {      // a player's made-up 10.250.x.y (network order)
    uint32_t h = (uint32_t)(id ^ id >> 32);
    h = (h ^ h >> 16) & 0xfffeu;
    return 0x0au | 0xfau << 8 | (h >> 8) << 16 | ((h & 0xffu) | 1u) << 24;  // (as lan_addr_get_v4)
}
// ldn.c for online.c
int lan_search_state(void);  // 0 the game isn't in its local wireless, 1 it looks for players, 2 in a session with others
uint64_t lan_self_id(void);
uint16_t lan_port(void);     // the control sockets' port
bool lan_send6(const LanAddr *a, uint16_t port, const void *p, size_t n);  // from the IPv6 control socket
int lan_global_v6(LanAddr *out, int max);  // this computer's global IPv6 addresses (out NULL: just the count)
void lan_online_peer(const LanAddr *a, uint16_t port, uint64_t id);  // another player's address from a tracker: punch
// online.c
void online_start(void);
// Online co-op (runtime/hle/coop.c): a second torrent, the co-op code's, announced while hash is set (20 ASCII
// characters; NULL: none). Players found in it are handed to ldn.c as above and to coop_on_found.
void online_coop_set(const char *hash);
void coop_on_found(uint64_t id);
void online_search(void);  // the game's online matchmaking runs: keep searching (call again and again)
void online_settings_changed(void);           // after g_settings.online / online_trackers / online_stun changed
bool online_on_stun(const uint8_t *b, int n); // a packet on the IPv6 socket: true when it was a STUN answer
enum { ONLINE_T_OFF, ONLINE_T_CONNECTING, ONLINE_T_CONNECTED, ONLINE_T_ERROR };
typedef struct { char url[160]; int state; char err[80]; int peers; } OnlineTrackerInfo;
int online_trackers(OnlineTrackerInfo *out, int max);
enum { ONLINE_S_OFF, ONLINE_S_IDLE, ONLINE_S_NO_V6, ONLINE_S_SEARCHING };
int online_status(char *buf, int size);       // ONLINE_S_*, and a line about it

#ifdef __cplusplus
}
#endif
