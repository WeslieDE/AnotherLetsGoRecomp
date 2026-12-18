// Online co-op (docs/COOP.md): two games, one world. The other player appears as the game's own second player (the
// two-player "support" play: a second Joy-Con shaken in joins as a second trainer; here runtime/hle/input.c's virtual
// controller g_p2_*), steered with that controller's stick towards where the other game says its player is.
//
// Finding each other: the host turns co-op on and gets a code (8 letters / digits, kept: the same code connects again
// and again); the guest types it. Both announce a torrent named after the code to the WebTorrent trackers
// (runtime/online.c, online_coop_set), which hand over each other's IPv6 addresses; ldn.c punches through and carries
// the messages (P_COOP). Every message carries an HMAC (SHA-1, key from the code): the trackers see only the torrent's
// name, and a game without the code can neither read along nor pose as the other player.
//
// Game addresses: Let's Go Eevee 1.0.0 (runtime/fnhook.c translates them for the other builds).
//  - f_7000245750(w0 = index, x8 -> out): the player object (0 the player, 1 the second player), a reference (the
//    object's refcount interface at +0x48: [vtable+0x10] add, [vtable+0x18] release; x0 = object + 0x48).
//    Player object: position float[3] at +0x90, rotation quaternion (x, y, z, w) at +0xa0, visible byte at +0x248
//    (the script native SetFieldObjectVisibility_). The second player's object exists once the second controller is
//    seen, at 0, 0, 0 until it first joins.
//  - f_700024a390(x0 -> u64 out, w1 = 1): the player's zone (PlayerGetZoneID)
//  - f_7000248e60(x8 -> out): the camera (a reference as above): position float[3] at +0x400, looked-at point +0x410
//  - f_70002f7a20(x0 = field, x1 -> requests): the frame's requests ([x1+0x18] flags), carried out by
//    f_70002f8bb0 (the field's update, once per frame while the world runs): 0x10 the second player joins,
//    0x20 the second player back to the player (too far apart, > 3000 units, or off the camera).
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../lan.h"
#include "../settings.h"
#include "../gamesetup.h"
#include "../ws.h"
#include "coop.h"

void rt_register_fnhook(uint64_t addr, int (*fn)(Cpu *c, uint64_t addr));  // runtime/fnhook.c
void rt_call_original(Cpu *c, uint64_t addr);
uint64_t rt_addr(uint64_t eevee);
int rt_build(void);  // GAME_BUILD_* (runtime/gamesetup.h)
extern uint64_t renderer_game_frame(void);
extern void settings_save(void);
// runtime/hle/input.c: the second controller
extern int32_t g_p2_lx, g_p2_ly;
void input_p2_connect(bool on);
bool input_local_p2_present(void);

#define FIELD_UPDATE 0x70002f8bb0ull
#define FIELD_REQUESTS 0x70002f7a20ull
#define GET_PLAYER 0x7000245750ull
#define GET_ZONE 0x700024a390ull
#define GET_CAMERA 0x7000248e60ull
#define GET_P_BUDDY 0x700024aa00ull
#define BUDDY_HELD 0x70001938c0ull
#define P2_LET_GO 0x700026cf40ull
// The model's animation parameters (the owner: [[player + 0x3c8] + 0x60] - 0x50; its animator at +0x2c0): f_70005eda20(owner,
// x1 -> key {u64 FNV-1a hash, const char *name, u64 length, 0}, x8 -> out {u8 found, u32 index}) looks a float one up,
// f_70005eda30(owner, x1 -> that, s0 = value) sets it. "fi_move_speed" drives the walk / run (0 standing .. 1 full
// speed); the player's control states set it every frame (f_70002cbd80 ...).
// The second player's animated leave (the script native Player2Eject without "now"): f_700018fdd0(x0 = [[*GOT
// 0x70015fad08] + 0x68], x1 = the allocator [[*GOT 0x70015faab8] + 0x68], x8 -> out) starts its process
#define P2_LEAVE_PROCESS 0x700018fdd0ull
#define GOT_FIELD 0x70015fad08ull
#define GOT_ALLOC 0x70015faab8ull
#define ANIM_FLOAT_FIND 0x70005eda20ull
#define ANIM_FLOAT_SET 0x70005eda30ull
#define ANIM_FLOAT_SET_IN 0x70005f6210ull  // (the animator's own setter: x0 = animator, x1 -> {found, index}, s0)  // (w0 = index, x8 -> out): the player's following Pokémon (as GET_PLAYER)
// The trainers' looks. The save data manager: [[[*GOT 0x70015fad08]] + 0x98]; its player status ("MyStatus", the
// save block at +0x58, 0x168 bytes): [[manager + 0x58] + 0x78]. In it: the sex at +0x5d (0 boy, 1 girl), the name
// at +0x90 (13 UTF-16), the partner Pokémon's dress-up at +0x110 and the trainer's at +0x160 (0x50 bytes each:
// byte 0 the sex, then 8 FNV-1a hashes of the parts skin, eye, hair, tops, bottoms, shoes, cap, bag).
// The first player's model takes its look from there (f_7000afc5c0), the second player's from the manager's own
// +0xc38 (f_7000afc810: the default, a girl in the starting clothes) when it joins.
#define SAVE_MGR_OFF 0x98
#define MYSTATUS_SEX 0x5d
#define MYSTATUS_NAME 0x90
#define MYSTATUS_BUDDY_DRESS 0x110
#define MYSTATUS_DRESS 0x160
#define P2_DRESS 0xc38
// The models (x8 -> out, x0 -> the table reference, x1, x2, x3 -> a reference): f_7000afc5c0 the first player with
// its partner Pokémon on the head / shoulder (x4 -> the partner's reaction object, may be empty; x5 = player + 0x178,
// w6 = w7 = 1, 4 zero words on the stack), from the player status' two dress-ups; f_7000afc810 the second player
// alone (x4 = player + 0xb98).
// The walking Pokémon ("follow partner"): f_7000244920(w0 = player index) makes it (StartCreatePartner_), from the
// Pokémon f_7000245020 picks: the party slot f_70002462e0(w0 = index, x1 -> u32 slot) gives (the first player's
// the party's partner index, party + 0x89; the second player's the next one - so the game's second player walks
// with the player's own next Pokémon). f_7000244440(w0 = index) sends it away at once ([vtable + 0x68]).
// The party: [manager + 0x60]; count + 0x88, its Pokémon at + 0x58 (6 pointers); a Pokémon's core [pp + 0x98]:
// + 0x10 -> its data (0xe8 bytes, the save's PB7 layout), + 8 -> the party values (0x1c), + 0x18 encrypted now.
#define FOLLOW_CREATE 0x7000244920ull
#define FOLLOW_DELETE 0x7000244440ull
#define FOLLOW_APPEAR 0x70002440a0ull
#define PLAYER_FOLLOW_TICK 0x7000303c50ull  // (x2 -> player index: each frame, the look of the player's walking Pokémon from its Pokémon)  // (w0 = index: out of its ball - StartFollowPartnerAppearFromTheBall_; made, it waits in it)
#define FOLLOW_SLOT 0x70002462e0ull
#define PK_SPECIES 0x7000724950ull  // (x0 = pp: its species)
#define PK_CORE 0xe8
#define PK_PARTY 0x1c
#define MODEL_P1 0x7000afc5c0ull
#define MODEL_P2 0x7000afc810ull
#define DRESS_LEN 0x50
#define REQ_P2_JOIN 0x10
#define REQ_P2_RETURN 0x20

#define R64(p, o) (*(volatile uint64_t *)(uintptr_t)((p) + (o)))
#define RF(p, o) (*(volatile float *)(uintptr_t)((p) + (o)))
#define R8(p, o) (*(volatile uint8_t *)(uintptr_t)((p) + (o)))
#define R32(p, o) (*(volatile uint32_t *)(uintptr_t)((p) + (o)))

// ------------------------------------------------------------------ the code, the torrent, the key
static const char CODE_CHARS[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";  // (no 0 / O, 1 / I: read aloud or typed)

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void rand_fill(uint8_t *b, size_t n) {
    FILE *f = fopen("/dev/urandom", "rb");
    size_t got = f ? fread(b, 1, n, f) : 0;
    if (f) fclose(f);
    static uint64_t ctr;
    for (; got < n; got++) {  // (Windows: no /dev/urandom)
        uint64_t x = (now_ms() + (uint64_t)clock() + ++ctr) * 0x9E3779B97F4A7C15ull;
        b[got] = (uint8_t)(x >> 40);
    }
}

bool coop_code_normalize(const char *in, char out[COOP_CODE_LEN + 1]) {
    int n = 0;
    for (const char *p = in; *p; p++) {
        char ch = *p;
        if (ch == ' ' || ch == '-') continue;
        if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) || n == COOP_CODE_LEN) return false;
        out[n++] = ch;
    }
    out[n] = 0;
    return n == COOP_CODE_LEN;
}

void coop_new_code(void) {
    uint8_t r[COOP_CODE_LEN];
    rand_fill(r, sizeof r);
    for (int i = 0; i < COOP_CODE_LEN; i++) g_settings.coop_code[i] = CODE_CHARS[r[i] % 32];
    g_settings.coop_code[COOP_CODE_LEN] = 0;
}

static void derive(const char *code, char hash[21], uint8_t key[20]) {
    char buf[64];
    uint8_t h[20];
    snprintf(buf, sizeof buf, "AnotherLetsGoRecomp co-op torrent|%s", code);
    ws_sha1((const uint8_t *)buf, strlen(buf), h);
    snprintf(hash, 21, "ALGR-coop1-%02x%02x%02x%02x%x", h[0], h[1], h[2], h[3], h[4] >> 4);
    snprintf(buf, sizeof buf, "AnotherLetsGoRecomp co-op key|%s", code);
    ws_sha1((const uint8_t *)buf, strlen(buf), key);
}

static void hmac_sha1(const uint8_t key[20], const uint8_t *m, size_t n, uint8_t out[20]) {
    uint8_t b[64 + 1400], ih[20], o[64 + 20];
    if (n > 1400) n = 1400;
    for (int i = 0; i < 64; i++) b[i] = (uint8_t)((i < 20 ? key[i] : 0) ^ 0x36), o[i] = (uint8_t)((i < 20 ? key[i] : 0) ^ 0x5c);
    memcpy(b + 64, m, n);
    ws_sha1(b, 64 + n, ih);
    memcpy(o + 64, ih, 20);
    ws_sha1(o, sizeof o, out);
}

// ------------------------------------------------------------------ messages
enum { M_HELLO = 1, M_STATE, M_BYE, M_LOOK, M_FOLLOW };
#define PROTO 1
typedef struct {
    uint8_t kind, proto;
    uint16_t len;      // payload bytes
    uint32_t seq;
    uint8_t mac[8];    // HMAC(key, sender id (8, little endian) | this header with mac zero | payload), first 8 bytes
} Hdr;
typedef struct {
    uint8_t role;      // COOP_HOST / COOP_GUEST
    uint8_t pad[7];
    char name[24];
} Hello;
typedef struct {
    uint64_t zone;
    float pos[3], rot[4], vel[3];  // (units per second)
    uint8_t in_field;  // the world runs (not a menu / battle / loading)
    uint8_t pad[3];
    uint32_t tick;
} State;

typedef struct {
    uint8_t partner;   // the game: 1 Let's Go Pikachu, 2 Eevee (the partner Pokémon itself comes with the save: buddy_dress)
    uint8_t sex;       // 0 boy, 1 girl
    uint8_t pad[2];
    uint16_t name[13]; // the trainer's name (UTF-16)
    uint8_t pad2[2];
    uint8_t dress[DRESS_LEN];        // the trainer's dress-up (MyStatus + 0x160)
    uint8_t buddy_dress[DRESS_LEN];  // the partner Pokémon's (MyStatus + 0x110)
} Look;
#define LOOK_EVERY_MS 1000
typedef struct {
    uint8_t out;       // the walking Pokémon is out (not in its ball)
    uint8_t enc[2];    // its core's + 0x18 / + 0x19 (the data's state)
    uint8_t has_party;
    uint8_t core[PK_CORE];
    uint8_t party[PK_PARTY];
} Follow;

// The other game's player as last heard, and this game's own as the field hook last saw it.
typedef struct {
    bool valid;
    State s;
    uint64_t at;       // now_ms when received / taken
} Seen;

static struct {
    pthread_mutex_t mu;
    bool started;
    int mode;              // COOP_* as wanted (the settings), 0 off
    bool paused;           // a second player of this computer's own is in the game
    char code[COOP_CODE_LEN + 1];
    char hash[21];
    uint8_t key[20];
    uint32_t seq;
    // the other game
    uint64_t partner;      // its ldn id (0: none)
    uint64_t partner_seen;
    uint32_t partner_seq;
    char partner_name[24];
    uint64_t found[8];     // ids from the co-op torrent (hello'd at once)
    int nfound;
    Seen remote, local;
    bool remote_look_ok, local_look_ok;
    Look remote_look, local_look;
    bool remote_follow_ok, local_follow_ok;
    uint64_t leaving_at, leaving_zone;  // (this player went through an exit - a door - in that zone)
    bool look_dirty;            // (this player's look / walking Pokémon changed: send at once)
    uint32_t follow_event;      // (the other player's walking Pokémon changed: act at once)
    Follow remote_follow, local_follow;
    char my_name[24];      // this game's trainer (UTF-8, for the hello)
    uint64_t connected_at;
} C = {.mu = PTHREAD_MUTEX_INITIALIZER};

static void seal(uint8_t *pkt, size_t n) {  // (C.mu held) pkt = Hdr + payload
    Hdr *h = (Hdr *)pkt;
    memset(h->mac, 0, sizeof h->mac);
    uint8_t m[8 + 1400], mac[20];
    uint64_t self = lan_self_id();
    for (int i = 0; i < 8; i++) m[i] = (uint8_t)(self >> (8 * i));
    memcpy(m + 8, pkt, n);
    hmac_sha1(C.key, m, 8 + n, mac);
    memcpy(h->mac, mac, 8);
}

static bool open_pkt(uint64_t from, const uint8_t *p, size_t n, Hdr *h) {  // (C.mu held) MAC checked
    if (n < sizeof(Hdr) || n > 1200) return false;
    memcpy(h, p, sizeof *h);
    if (h->proto != PROTO || h->len != n - sizeof(Hdr)) return false;
    uint8_t m[8 + 1200], mac[20];
    for (int i = 0; i < 8; i++) m[i] = (uint8_t)(from >> (8 * i));
    memcpy(m + 8, p, n);
    memset(m + 8 + offsetof(Hdr, mac), 0, 8);
    hmac_sha1(C.key, m, 8 + n, mac);
    uint8_t d = 0;
    for (int i = 0; i < 8; i++) d |= (uint8_t)(mac[i] ^ h->mac[i]);
    return d == 0;
}

static bool send_msg(uint64_t to, int kind, const void *payload, size_t len) {  // (C.mu not held)
    uint8_t pkt[sizeof(Hdr) + 512];
    if (len > 512) return false;
    pthread_mutex_lock(&C.mu);
    Hdr *h = (Hdr *)pkt;
    h->kind = (uint8_t)kind, h->proto = PROTO, h->len = (uint16_t)len, h->seq = ++C.seq;
    memcpy(pkt + sizeof(Hdr), payload, len);
    seal(pkt, sizeof(Hdr) + len);
    pthread_mutex_unlock(&C.mu);
    return lan_coop_send(to, pkt, sizeof(Hdr) + len);
}

// ldn.c, with its lock held: nothing here calls lan_*
void coop_on_packet(uint64_t from, const uint8_t *p, size_t n) {
    pthread_mutex_lock(&C.mu);
    Hdr h;
    if (!C.mode || C.paused || !C.code[0] || !open_pkt(from, p, n, &h)) { pthread_mutex_unlock(&C.mu); return; }
    const uint8_t *pl = p + sizeof(Hdr);
    uint64_t t = now_ms();
    bool partner_alive = C.partner && t - C.partner_seen < COOP_TIMEOUT_MS;
    if (h.kind == M_HELLO && h.len >= sizeof(Hello)) {
        Hello hi;
        memcpy(&hi, pl, sizeof hi);
        hi.name[sizeof hi.name - 1] = 0;
        if (hi.role == C.mode || (partner_alive && from != C.partner)) { pthread_mutex_unlock(&C.mu); return; }  // (same role / taken)
        if (from != C.partner || !partner_alive) {
            LOG("[coop] connected to %016llx (%s, %s)\n", (unsigned long long)from, hi.name, hi.role == COOP_HOST ? "host" : "guest");
            C.partner = from;
            C.partner_seq = 0;
            C.remote.valid = false;
            C.remote_look_ok = false;
            C.remote_follow_ok = false;
            C.connected_at = t;
        }
        snprintf(C.partner_name, sizeof C.partner_name, "%s", hi.name);
        C.partner_seen = t;
        C.partner_seq = h.seq > C.partner_seq ? h.seq : C.partner_seq;
    } else if (from == C.partner && partner_alive) {
        if (h.seq <= C.partner_seq) { pthread_mutex_unlock(&C.mu); return; }  // (old / replayed)
        C.partner_seq = h.seq;
        C.partner_seen = t;
        if (h.kind == M_STATE && h.len >= sizeof(State)) {
            memcpy(&C.remote.s, pl, sizeof(State));
            C.remote.valid = true;
            C.remote.at = t;
        } else if (h.kind == M_LOOK && h.len >= sizeof(Look)) {
            memcpy(&C.remote_look, pl, sizeof(Look));
            if (!C.remote_look_ok)
                LOG("[coop] the other player's look: %s (Let's Go %s)\n", C.remote_look.sex ? "a girl" : "a boy",
                    C.remote_look.partner == 1 ? "Pikachu" : "Eevee");
            C.remote_look_ok = true;
        } else if (h.kind == M_FOLLOW && h.len >= sizeof(Follow)) {
            const Follow *nf = (const Follow *)pl;
            if (!C.remote_follow_ok || nf->out != C.remote_follow.out || memcmp(nf->core, C.remote_follow.core, 4)) C.follow_event++;
            memcpy(&C.remote_follow, pl, sizeof(Follow));
            C.remote_follow_ok = true;
        } else if (h.kind == M_BYE) {
            LOG("[coop] %016llx left\n", (unsigned long long)from);
            C.partner = 0;
            C.remote.valid = false;
        }
    }
    pthread_mutex_unlock(&C.mu);
}

void coop_on_found(uint64_t id) {  // (online.c: from the co-op torrent)
    pthread_mutex_lock(&C.mu);
    int i = 0;
    while (i < C.nfound && C.found[i] != id) i++;
    if (i == C.nfound) {
        if (C.nfound == 8) memmove(C.found, C.found + 1, 7 * sizeof *C.found), C.nfound--;
        C.found[C.nfound++] = id;
    }
    pthread_mutex_unlock(&C.mu);
}

// ------------------------------------------------------------------ the network thread
static void make_hello(Hello *h, int mode) {  // (C.mu held)
    memset(h, 0, sizeof *h);
    h->role = (uint8_t)mode;
    snprintf(h->name, sizeof h->name, "%s", C.my_name[0] ? C.my_name : "Player");
}

static void *coop_thread(void *arg) {
    (void)arg;
    uint64_t t_hello = 0, t_state = 0, t_look = 0;
    uint64_t look_partner = 0;
    int mode_was = 0;
    bool paused_was = false;
    for (;;) {
        uint64_t t = now_ms();
        // what's wanted: the settings, minus a second player of this computer's own
        int mode = g_settings.coop_mode;
        const char *code = mode == COOP_HOST ? g_settings.coop_code : mode == COOP_GUEST ? g_settings.coop_join : "";
        char norm[COOP_CODE_LEN + 1] = "";
        if (mode && !coop_code_normalize(code, norm)) mode = 0;
        bool paused = mode && input_local_p2_present();
        pthread_mutex_lock(&C.mu);
        uint64_t partner = C.partner;
        bool changed = mode != C.mode || (mode && strcmp(norm, C.code)) || paused != C.paused;
        if (changed && C.partner) {
            pthread_mutex_unlock(&C.mu);
            send_msg(partner, M_BYE, "", 0);
            pthread_mutex_lock(&C.mu);
        }
        if (changed) {
            C.mode = mode;
            C.paused = paused;
            C.partner = 0;
            C.remote.valid = false;
            C.nfound = 0;
            if (mode) {
                snprintf(C.code, sizeof C.code, "%s", norm);
                derive(C.code, C.hash, C.key);
            } else {
                C.code[0] = 0, C.hash[0] = 0;
            }
        }
        bool active = C.mode && !C.paused;
        char hash[21];
        snprintf(hash, sizeof hash, "%s", active ? C.hash : "");
        if (C.partner && t - C.partner_seen > COOP_TIMEOUT_MS) {
            LOG("[coop] %016llx not heard for %d s: disconnected\n", (unsigned long long)C.partner, COOP_TIMEOUT_MS / 1000);
            C.partner = 0;
            C.remote.valid = false;
        }
        partner = C.partner;
        uint64_t found[8];
        int nfound = C.nfound;
        memcpy(found, C.found, sizeof found);
        Seen local = C.local;
        Hello hi;
        make_hello(&hi, mode);
        bool look_ok = C.local_look_ok;
        Look look = C.local_look;
        bool follow_ok = C.local_follow_ok;
        Follow follow = C.local_follow;
        bool look_dirty = C.look_dirty;
        // (leaving: from the exit until the field runs in another zone; back in the same one a while after, the
        // exit came to nothing)
        if (C.leaving_at && (C.local.s.zone != C.leaving_zone || (C.local.at > C.leaving_at + 2000)))
            C.leaving_at = 0;
        bool leaving = C.leaving_at != 0;
        C.look_dirty = false;
        pthread_mutex_unlock(&C.mu);
        if (mode != mode_was || paused != paused_was) {
            LOG("[coop] %s%s\n", !mode ? "off" : mode == COOP_HOST ? "hosting" : "joining", paused ? " (paused: a second controller plays)" : "");
            online_coop_set(hash[0] ? hash : NULL);
            mode_was = mode, paused_was = paused;
        }
        if (active) {
            lan_start();
            if (t - t_hello >= 1000) {  // hello: to the partner (alive), else to everyone heard (the torrent's first)
                t_hello = t;
                if (partner) {
                    send_msg(partner, M_HELLO, &hi, sizeof hi);
                } else {
                    for (int i = 0; i < nfound; i++) send_msg(found[i], M_HELLO, &hi, sizeof hi);
                    uint64_t ids[16];
                    int n = lan_peer_ids(ids, 16);
                    for (int i = 0; i < n; i++) send_msg(ids[i], M_HELLO, &hi, sizeof hi);
                }
            }
            if (partner && t - t_state >= 1000 / COOP_STATE_HZ) {
                t_state = t;
                State s = local.s;
                // (the field pauses during its own events - the second player's arrival, a dialogue's camera: a
                // few seconds without its update still count as in the world)
                s.in_field = local.valid && t - local.at < 3000 ? local.s.in_field : 0;
                if (leaving) s.in_field = 0;  // (through a door: gone at once, not after the pause's 3 s)
                send_msg(partner, M_STATE, &s, sizeof s);
            }
            // the look: now and then (and at once to a new partner or when it changes)
            if (partner && look_ok && (partner != look_partner || look_dirty || t - t_look >= LOOK_EVERY_MS)) {
                t_look = t, look_partner = partner;
                send_msg(partner, M_LOOK, &look, sizeof look);
                if (follow_ok) send_msg(partner, M_FOLLOW, &follow, sizeof follow);
            }
        }
        struct timespec ts = {0, 10 * 1000000};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void coop_start(void) {
    pthread_mutex_lock(&C.mu);
    if (C.started) { pthread_mutex_unlock(&C.mu); return; }
    C.started = true;
    pthread_mutex_unlock(&C.mu);
    pthread_t th;
    pthread_create(&th, NULL, coop_thread, NULL);
    pthread_detach(th);
}

int coop_status(char *buf, int size) {
    coop_start();
    pthread_mutex_lock(&C.mu);
    int r;
    uint64_t t = now_ms();
    if (!C.mode) r = COOP_S_OFF, snprintf(buf, size, "off");
    else if (C.paused) r = COOP_S_PAUSED, snprintf(buf, size, "paused: a second controller plays");
    else if (C.partner && t - C.partner_seen < COOP_TIMEOUT_MS)
        r = COOP_S_CONNECTED, snprintf(buf, size, "connected to %s%s", C.partner_name, C.remote.valid && C.remote.s.in_field ? "" : " (the other player is in a menu)");
    else r = COOP_S_SEARCHING, snprintf(buf, size, "%s", C.mode == COOP_HOST ? "waiting for the other player" : "looking for the host");
    pthread_mutex_unlock(&C.mu);
    return r;
}

// ------------------------------------------------------------------ the game: the players
typedef struct { bool ok; uint64_t obj; float pos[3], rot[4]; bool active; } PlayerState;

static void release_ref(Cpu *c, uint64_t obj) {
    uint64_t rc = obj + 0x48;
    c->x[0] = rc;
    rt_call_original(c, R64(R64(rc, 0), 0x18));
}

// A reference-returning getter (x8 -> out): the object with that reference (the caller releases it)
static uint64_t get_ref(Cpu *c, uint64_t fn, uint64_t x0) {
    uint64_t sp = c->sp;
    c->sp -= 0x20;
    uint64_t out = c->sp;
    R64(out, 0) = 0;
    c->x[0] = x0;
    c->x[8] = out;
    rt_call_original(c, fn);
    uint64_t obj = R64(out, 0);
    c->sp = sp;
    return obj;
}

// ... the object, released again (it stays alive: the field holds it; only for reading)
static uint64_t get_obj(Cpu *c, uint64_t fn, uint64_t x0) {
    uint64_t sp = c->sp;
    c->sp -= 0x20;
    uint64_t out = c->sp;
    R64(out, 0) = 0;
    c->x[0] = x0;
    c->x[8] = out;
    rt_call_original(c, fn);
    uint64_t obj = R64(out, 0);
    if (obj) release_ref(c, obj);
    c->sp = sp;
    return obj;
}

static PlayerState read_player(Cpu *c, int index) {
    PlayerState s = {0};
    uint64_t obj = get_obj(c, GET_PLAYER, (uint64_t)index);
    if (!obj) return s;
    s.ok = true;
    s.obj = obj;
    for (int i = 0; i < 3; i++) s.pos[i] = RF(obj, 0x90 + 4 * i);
    for (int i = 0; i < 4; i++) s.rot[i] = RF(obj, 0xa0 + 4 * i);
    // taking part: placed in the world (before the second player first joins, its object waits at 0, 0, 0)
    s.active = s.pos[0] != 0 || s.pos[1] != 0 || s.pos[2] != 0;
    return s;
}

static uint64_t read_zone(Cpu *c) {
    uint64_t sp = c->sp;
    c->sp -= 0x20;
    uint64_t out = c->sp;
    R64(out, 0) = 0;
    c->x[0] = out;
    c->x[1] = 1;
    rt_call_original(c, GET_ZONE);
    uint64_t z = R64(out, 0);
    c->sp = sp;
    return z;
}

// ------------------------------------------------------------------ the looks
static uint64_t save_mgr(void) {
    uint64_t g = R64(GOT_FIELD, 0), root = g ? R64(g, 0) : 0;
    return root ? R64(root, SAVE_MGR_OFF) : 0;
}

static uint64_t my_status(void) {
    uint64_t m = save_mgr(), x = m ? R64(m, 0x58) : 0;
    return x ? R64(x, 0x78) : 0;
}

static void utf16_to_utf8(const uint16_t *in, int n, char *out, int size) {
    int o = 0;
    for (int i = 0; i < n && in[i] && o < size - 4; i++) {
        uint32_t ch = in[i];
        if (ch < 0x80) out[o++] = (char)ch;
        else if (ch < 0x800) out[o++] = (char)(0xc0 | ch >> 6), out[o++] = (char)(0x80 | (ch & 0x3f));
        else out[o++] = (char)(0xe0 | ch >> 12), out[o++] = (char)(0x80 | ((ch >> 6) & 0x3f)), out[o++] = (char)(0x80 | (ch & 0x3f));
    }
    out[o] = 0;
}

static void read_local_look(void) {  // (the game's thread)
    uint64_t ms = my_status();
    if (!ms) return;
    Look l;
    memset(&l, 0, sizeof l);
    l.partner = rt_build() == GAME_BUILD_PIKACHU_100 ? 1 : 2;
    l.sex = R8(ms, MYSTATUS_SEX);
    memcpy(l.name, (const void *)(uintptr_t)(ms + MYSTATUS_NAME), sizeof l.name);
    l.name[12] = 0;
    memcpy(l.dress, (const void *)(uintptr_t)(ms + MYSTATUS_DRESS), DRESS_LEN);
    memcpy(l.buddy_dress, (const void *)(uintptr_t)(ms + MYSTATUS_BUDDY_DRESS), DRESS_LEN);
    pthread_mutex_lock(&C.mu);
    if (C.local_look_ok && memcmp(&C.local_look, &l, sizeof l)) C.look_dirty = true;
    C.local_look = l;
    C.local_look_ok = true;
    utf16_to_utf8(l.name, 13, C.my_name, sizeof C.my_name);
    pthread_mutex_unlock(&C.mu);
}

// The second player's look (before it joins: its model is made then): the other player's dress-up; the game's own
// is kept and put back when the other player leaves.
static uint8_t g_p2_dress_orig[DRESS_LEN], g_p2_dress_now[DRESS_LEN];
static bool g_p2_dress_saved;
static volatile bool g_p2_model_look;  // (the field hook: a look to make it from)
static Look g_p2_model;


static void p2_look_apply(const Look *l) {
    uint64_t m = save_mgr();
    if (!m) return;
    if (!g_p2_dress_saved) memcpy(g_p2_dress_orig, (const void *)(uintptr_t)(m + P2_DRESS), DRESS_LEN), g_p2_dress_saved = true;
    memcpy((void *)(uintptr_t)(m + P2_DRESS), l->dress, DRESS_LEN);
    memcpy(g_p2_dress_now, l->dress, DRESS_LEN);
    g_p2_model = *l;
    g_p2_model_look = true;
}

static void p2_look_restore(void) {
    uint64_t m = save_mgr();
    if (!m || !g_p2_dress_saved) return;
    memcpy((void *)(uintptr_t)(m + P2_DRESS), g_p2_dress_orig, DRESS_LEN);
    g_p2_dress_saved = false;
    g_p2_model_look = false;
}

// The second player's model: as the first player's (with the partner Pokémon), from the other player's look - the
// player status holds it for that call.

static int p2_model_hook(Cpu *c, uint64_t addr) {
    uint64_t ms = my_status();
    if (!g_p2_model_look || !ms) return rt_call_original(c, addr), 1;
    uint8_t keep_dress[DRESS_LEN], keep_buddy[DRESS_LEN];
    memcpy(keep_dress, (const void *)(uintptr_t)(ms + MYSTATUS_DRESS), DRESS_LEN);
    memcpy(keep_buddy, (const void *)(uintptr_t)(ms + MYSTATUS_BUDDY_DRESS), DRESS_LEN);
    memcpy((void *)(uintptr_t)(ms + MYSTATUS_DRESS), g_p2_model.dress, DRESS_LEN);
    memcpy((void *)(uintptr_t)(ms + MYSTATUS_BUDDY_DRESS), g_p2_model.buddy_dress, DRESS_LEN);
    uint64_t sp = c->sp, slot = c->x[4];
    c->sp -= 0x40;
    for (int i = 0; i < 8; i++) R64(c->sp, 8 * i) = 0;  // (the stack words; the partner reaction object at +0x30: none)
    c->x[4] = c->sp + 0x30;
    c->x[5] = slot;
    c->x[6] = 1, c->x[7] = 1;
    rt_call_original(c, MODEL_P1);
    c->sp = sp;
    memcpy((void *)(uintptr_t)(ms + MYSTATUS_DRESS), keep_dress, DRESS_LEN);
    memcpy((void *)(uintptr_t)(ms + MYSTATUS_BUDDY_DRESS), keep_buddy, DRESS_LEN);
    static int n;
    if (n++ < 3) LOG("[coop] the second player's model: with the partner Pokémon\n");
    return 1;
}

// ------------------------------------------------------------------ the walking Pokémon
static uint64_t party_pp(Cpu *c, int slot) {  // (0: none) the party's [vtable + 0x50](party, w1 = slot)
    uint64_t m = save_mgr(), party = m ? R64(m, 0x60) : 0;
    if (!party || slot < 0 || slot >= 6 || slot >= R8(party, 0x88)) return 0;
    uint64_t save[32];
    memcpy(save, c->x, sizeof save);
    c->x[0] = party, c->x[1] = (uint64_t)slot;
    rt_call_original(c, R64(R64(party, 0), 0x50));
    uint64_t pp = c->x[0];
    memcpy(c->x, save, sizeof save);
    return pp;
}

static void read_local_follow(Cpu *c) {  // (the game's thread)
    uint64_t m = save_mgr(), party = m ? R64(m, 0x60) : 0;
    if (!party) return;
    Follow f;
    memset(&f, 0, sizeof f);
    uint64_t pp = party_pp(c, R8(party, 0x89)), core = pp ? R64(pp, 0x98) : 0;
    f.out = core && get_obj(c, GET_P_BUDDY, 0) != 0;
    if (f.out) {
        uint64_t raw = R64(core, 0x10), ext = R64(core, 8);
        if (!raw) f.out = 0;
        else {
            memcpy(f.core, (const void *)(uintptr_t)raw, PK_CORE);
            if (ext) memcpy(f.party, (const void *)(uintptr_t)ext, PK_PARTY), f.has_party = 1;
            f.enc[0] = R8(core, 0x18), f.enc[1] = R8(core, 0x19);
        }
    }
    static int last_slot = -2, last_out = -1;
    int slot = R8(party, 0x89);
    if (slot != last_slot || f.out != last_out) {
        uint64_t save[32];
        memcpy(save, c->x, sizeof save);
        c->x[0] = pp;
        if (pp) rt_call_original(c, PK_SPECIES);
        LOG("[coop] this player's walking Pokémon: slot %d of %d, %s, species %u\n", slot, R8(party, 0x88), f.out ? "out" : "in its ball",
            pp ? (unsigned)(uint16_t)c->x[0] : 0);
        memcpy(c->x, save, sizeof save);
        last_slot = slot, last_out = f.out;
    }
    pthread_mutex_lock(&C.mu);
    if (!C.local_follow_ok || f.out != C.local_follow.out || memcmp(f.core, C.local_follow.core, 4)) C.look_dirty = true;
    C.local_follow = f;
    C.local_follow_ok = true;
    pthread_mutex_unlock(&C.mu);
}

// The second player's walking Pokémon: only the one this hook makes (the game's own - the player's next Pokémon,
// made along with the player's - refused), from the other player's: its data in the party's first Pokémon for the
// making, the player's own back right after.
static volatile bool g_follow_coop;   // (the field hook: co-op runs, the second player is the other player)
static bool g_follow_making;
static volatile bool g_in_p2_tick;  // (f_7000303c50 runs for the second player)
static uint64_t g_tick_index;       // (meanwhile: the address of its player index)
static volatile int g_p2_ride_kind;  // (its Pokémon's kind there: not 0 = ridden)
static volatile bool g_follow_out;    // (the other player's walking Pokémon is out)
static Follow g_follow_want;

static int follow_create_hook(Cpu *c, uint64_t addr) {
    if ((uint32_t)c->x[0] != 1 || !g_follow_coop) return rt_call_original(c, addr), 1;
    c->x[0] = 0;  // (the game's own: refused)
    return 1;
}

// (made here: rt_call_original passes the hook by)
// The second player's walking Pokémon is the party's first (f_70002462e0 says so) - with the other player's data in it
// for the moments its model is made: made, and out of its ball (each looks it up again, f_7000245020, and the game
// only takes the party's own Pokémon: one of its own holding the data was dropped).
static void pk_swap(uint64_t core, Follow *f) {
    uint64_t raw = R64(core, 0x10), ext = R64(core, 8);
    uint8_t tmp[PK_CORE];
    memcpy(tmp, (const void *)(uintptr_t)raw, PK_CORE);
    memcpy((void *)(uintptr_t)raw, f->core, PK_CORE);
    memcpy(f->core, tmp, PK_CORE);
    if (ext && f->has_party) {
        memcpy(tmp, (const void *)(uintptr_t)ext, PK_PARTY);
        memcpy((void *)(uintptr_t)ext, f->party, PK_PARTY);
        memcpy(f->party, tmp, PK_PARTY);
    }
    for (int i = 0; i < 2; i++) {
        uint8_t b = R8(core, 0x18 + i);
        R8(core, 0x18 + i) = f->enc[i];
        f->enc[i] = b;
    }
}

static bool follow_with_data(Cpu *c, uint64_t fn) {  // (fn(w0 = 1) with the other player's Pokémon in the slot)
    uint64_t pp = party_pp(c, 0), core = pp ? R64(pp, 0x98) : 0;
    if (!core || !R64(core, 0x10)) return false;
    Follow f = g_follow_want;
    pk_swap(core, &f);
    uint64_t save[32];
    memcpy(save, c->x, sizeof save);
    c->x[0] = pp, rt_call_original(c, PK_SPECIES);
    unsigned species = (uint16_t)c->x[0];
    memcpy(c->x, save, sizeof save);
    bool ok = false;
    if (species) {
        g_follow_making = true;
        c->x[0] = 1;
        rt_call_original(c, fn);
        g_follow_making = false;
        ok = (uint32_t)c->x[0] & 1;
    }
    pk_swap(core, &f);
    static unsigned logged;
    if (species != logged) LOG("[coop] the walking Pokémon: species %u\n", species), logged = species;
    return ok;
}

// (each frame: the second player's walking Pokémon takes its look from the party's first - the other player's data in
// it meanwhile)
static bool g_follow_want_ok;

static int follow_tick_hook(Cpu *c, uint64_t addr) {
    if (!g_follow_coop || !g_follow_out || !g_follow_want_ok || R32(c->x[2], 0) != 1) return rt_call_original(c, addr), 1;
    uint64_t x0 = c->x[0], x1 = c->x[1], x2 = c->x[2];
    uint64_t pp = party_pp(c, 0), core = pp ? R64(pp, 0x98) : 0;
    c->x[0] = x0, c->x[1] = x1, c->x[2] = x2;
    if (!core || !R64(core, 0x10)) return rt_call_original(c, addr), 1;
    Follow f = g_follow_want;
    pk_swap(core, &f);
    g_in_p2_tick = true;
    g_tick_index = x2;
    rt_call_original(c, addr);
    R32(x2, 0) = 1;
    g_tick_index = 0;
    g_in_p2_tick = false;
    pk_swap(core, &f);
    return 1;
}

// The game's rule: the second player never rides. f_7000303c50 (x2 -> the player index, the caller's local) takes the
// Pokémon's kind (f_7000246170, from the place's table: 0 walks along, else ridden - Snorlax, say) and for the
// second player (the index read once more right after, + 0x9ac) drops a ridden one: an empty look, back into its
// ball. In co-op the second player rides what the other player rides: after that call (returning to + 0x998) the
// index reads 0 for the check, and 1 again once f_7000303c50 is done (no read of it in between).
#define POKE_KIND 0x7000246170ull
#define TICK_KIND_RET 0x998
static int poke_kind_hook(Cpu *c, uint64_t addr) {
    bool ours = g_in_p2_tick && g_tick_index && c->x[30] == rt_addr(PLAYER_FOLLOW_TICK) + TICK_KIND_RET;
    rt_call_original(c, addr);
    if (ours) R32(g_tick_index, 0) = 0, g_p2_ride_kind = (int)c->x[0];
    return 1;
}

// f_7000b27990(x0 = the player, ...): called only where the player's field control (f_70002facf0) takes an exit (a
// door, a zone's edge) - its zone change starts here
#define ZONE_EXIT 0x7000b27990ull
static int zone_exit_hook(Cpu *c, uint64_t addr) {
    uint64_t t = now_ms();
    pthread_mutex_lock(&C.mu);
    C.leaving_at = t, C.leaving_zone = C.local.s.zone;
    pthread_mutex_unlock(&C.mu);
    LOG("[coop] this player takes an exit\n");
    return rt_call_original(c, addr), 1;
}

static int follow_slot_hook(Cpu *c, uint64_t addr) {
    // (the second player: the party's first while the other player's is out - the game keeps the one made here as
    // long as there is one; none while it's in its ball - the game would make its own)
    if ((uint32_t)c->x[0] == 1 && g_follow_coop) {
        bool out = g_follow_making || g_follow_out;
        if (out) R32(c->x[1], 0) = 0;
        c->x[0] = out;
        return 1;
    }
    return rt_call_original(c, addr), 1;
}

static void follow_call(Cpu *c, uint64_t fn) {  // (w0 = the second player)
    c->x[0] = 1;
    rt_call_original(c, fn);
}

static bool g_log, g_free_p2;
static volatile bool g_join_now;  // field_update_hook -> field_requests_hook (the next frame's requests)

static int field_requests_hook(Cpu *c, uint64_t addr) {
    uint64_t req = c->x[1];
    rt_call_original(c, addr);
    if (g_free_p2) {  // (co-op: the second player is wherever the other player is)
        volatile uint8_t *f = (volatile uint8_t *)(uintptr_t)(req + 0x18);
        *f &= (uint8_t)~REQ_P2_RETURN;
        if (g_join_now) {  // the second player joins: the game's own request (f_70002fd4d0 starts its arrival)
            *f |= REQ_P2_JOIN;
            g_join_now = false;
        }
    }
    return 1;
}

// Moving the second player: placed directly (no controller), following the other player's reported position a
// little behind (smoothed), facing as the other player does. The game's motion (the walk cycle, +0xc58, and the
// moving flag +0xc48) follows the distance the object really covers, so the previous-frame copies keep the old place.
#define FOLLOW_RATE 12.0f     // per second: how fast the gap to the reported position closes
#define SNAP_DIST 1200.0f     // further off: put there at once (a warp, a door)
#define FULL_SPEED 340.0f     // units per second at full tilt (fi_move_speed 1)
#define ARRIVAL_MS 3000       // the game's arrival of the second player (the drop from the sky) lasts at most this
#define ARRIVAL_PAUSE_MS 300  // (it pauses the field: the first frame after such a gap ends it)
#define PARK_DEPTH -10000.0f  // away: this far below the player

static uint64_t g_join_at;    // when the second player was last asked in
static bool g_p2_wanted;

static const int POS_NOW[] = {0x90, 0xb0, 0x2d0, 0x300, 0x340, 0x350, 0xc60};  // the copies of the position
static const int POS_PREV[] = {0x330, 0xbe0};                                  // last frame's

static void p2_place(uint64_t obj, const float pos[3], bool jump) {
    for (size_t i = 0; i < sizeof POS_NOW / sizeof *POS_NOW; i++)
        for (int k = 0; k < 3; k++) RF(obj, POS_NOW[i] + 4 * k) = pos[k];
    if (jump)
        for (size_t i = 0; i < sizeof POS_PREV / sizeof *POS_PREV; i++)
            for (int k = 0; k < 3; k++) RF(obj, POS_PREV[i] + 4 * k) = pos[k];
}

// The second player leaves at once, its Pokémon too (as the script native Player2Eject with "now": [vtable+0x68]
// of each)
static void p2_eject(Cpu *c) {  // (each held while it's sent away, as the native does)
    uint64_t p2 = get_ref(c, GET_PLAYER, 1);
    if (!p2) return;
    uint64_t buddy = get_ref(c, GET_P_BUDDY, 1);
    if (buddy) {
        // (something held by the Pokémon - f_70001938c0(buddy + 0x1e0, x8 -> out), a reference: dropped, and the
        // second player let go of it first, f_700026cf40)
        uint64_t sp = c->sp;
        c->sp -= 0x20;
        uint64_t out = c->sp;
        R64(out, 0) = 0;
        c->x[0] = buddy + 0x1e0;
        c->x[8] = out;
        rt_call_original(c, BUDDY_HELD);
        uint64_t held = R64(out, 0);
        c->sp = sp;
        if (held) {
            release_ref(c, held);
            c->x[0] = p2;
            rt_call_original(c, P2_LET_GO);
        }
        c->x[0] = buddy;
        rt_call_original(c, R64(R64(buddy, 0), 0x68));
    }
    c->x[0] = p2;
    rt_call_original(c, R64(R64(p2, 0), 0x68));
    if (buddy) release_ref(c, buddy);
    release_ref(c, p2);
}

static uint64_t fnv1a64(const char *s) {
    uint64_t h = 0xcbf29ce484222645ull;
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 0x100000001b3ull;
    return h;
}

// The second player's control state sets its animation every frame (fi_move_speed 0: it has no stick): its
// animator's setter, for that one parameter, takes the other player's speed instead.
// (taken over: the walk speed of the second player [0] and of the Pokémon it rides [1])
static struct { uint64_t animator; uint32_t index; bool on; float v; } g_speed[2];

static int anim_set_hook(Cpu *c, uint64_t addr) {
    for (int k = 0; k < 2; k++)
        if (g_speed[k].on && c->x[0] == g_speed[k].animator && R32(c->x[1], 4) == g_speed[k].index) {
            c->v[0] = 0;
            memcpy(&c->v[0], &g_speed[k].v, sizeof(float));
        }
    return rt_call_original(c, addr), 1;
}

static void anim_set_float(Cpu *c, uint64_t player, const char *name, float v, int who) {
    uint64_t mc = R64(player, 0x3c8), m = mc ? R64(mc, 0x60) : 0;
    if (!m || !R64(m - 0x50, 0x2c0)) return;
    uint64_t owner = m - 0x50, sp = c->sp;
    c->sp -= 0x60;
    uint64_t key = c->sp, out = c->sp + 0x30, str = c->sp + 0x40;
    size_t n = strlen(name);
    memcpy((void *)(uintptr_t)str, name, n + 1);
    R64(key, 0) = fnv1a64(name), R64(key, 8) = str, R64(key, 0x10) = n, R64(key, 0x18) = 0;
    R64(out, 0) = 0;
    c->x[0] = owner, c->x[1] = key, c->x[8] = out;
    rt_call_original(c, ANIM_FLOAT_FIND);
    static int logged[2];
    if (!logged[who]++) LOG("[coop] animation parameter %s (%s): %s (index %u)\n", name, who ? "ridden Pokémon" : "second player", R8(out, 0) ? "found" : "not found", R32(out, 4));
    if (R8(out, 0)) {
        if (!strcmp(name, "fi_move_speed"))
            g_speed[who].animator = R64(owner, 0x2c0), g_speed[who].index = R32(out, 4), g_speed[who].on = true, g_speed[who].v = v;
        c->x[0] = owner, c->x[1] = out;
        c->v[0] = 0;
        memcpy(&c->v[0], &v, sizeof v);
        rt_call_original(c, ANIM_FLOAT_SET);
    }
    c->sp = sp;
}

static void p2_leave_animated(Cpu *c) {
    uint64_t f = R64(R64(R64(GOT_FIELD, 0), 0), 0x68), alloc = R64(R64(R64(GOT_ALLOC, 0), 0), 0x68);
    if (!f) return;
    c->x[0] = f + 0x48;
    rt_call_original(c, R64(R64(f + 0x48, 0), 0x10));  // (held meanwhile, as the native does)
    uint64_t sp = c->sp;
    c->sp -= 0x20;
    uint64_t out = c->sp;
    R64(out, 0) = 0;
    c->x[0] = f, c->x[1] = alloc, c->x[8] = out;
    rt_call_original(c, P2_LEAVE_PROCESS);
    uint64_t h = R64(out, 0);
    c->sp = sp;
    if (h) release_ref(c, h);
    release_ref(c, f);
}

static void drive_p2(Cpu *c, const PlayerState *p2, const State *rs, float age_s, float dt) {
    float target[3], np[3];
    float lead = age_s < 0.25f ? age_s : 0.25f;  // (where the other player is by now)
    for (int k = 0; k < 3; k++) target[k] = rs->pos[k] + rs->vel[k] * lead;
    float dx = target[0] - p2->pos[0], dy = target[1] - p2->pos[1], dz = target[2] - p2->pos[2];
    float dist = sqrtf(dx * dx + dz * dz);
    g_p2_lx = g_p2_ly = 0;
    if (dist > SNAP_DIST || fabsf(dy) > 400) {
        p2_place(p2->obj, rs->pos, true);
        LOG("[coop] second player put at (%.0f %.0f %.0f), %.0f away\n", rs->pos[0], rs->pos[1], rs->pos[2], dist);
    } else {
        float a = dt * FOLLOW_RATE;
        if (a > 1) a = 1;
        np[0] = p2->pos[0] + dx * a, np[1] = p2->pos[1] + dy * a, np[2] = p2->pos[2] + dz * a;
        p2_place(p2->obj, np, false);
    }
    for (int k = 0; k < 4; k++) RF(p2->obj, 0xa0 + 4 * k) = rs->rot[k], RF(p2->obj, 0xbf0 + 4 * k) = rs->rot[k];
    // the walk / run: the other player's speed (0 standing .. 1 full)
    float sp = sqrtf(rs->vel[0] * rs->vel[0] + rs->vel[2] * rs->vel[2]) / FULL_SPEED;
    sp = sp < 0.05f ? 0 : sp > 1 ? 1 : sp;
    // riding (its Pokémon's kind not 0): the Pokémon walks, the rider sits still
    uint64_t mount = g_follow_coop && g_follow_out && g_p2_ride_kind ? get_obj(c, GET_P_BUDDY, 1) : 0;
    static bool rode;
    if (!!mount != rode) LOG("[coop] the second player %s\n", mount ? "rides its Pokémon" : "walks"), rode = !!mount;
    anim_set_float(c, p2->obj, "fi_move_speed", mount ? 0 : sp, 0);
    if (mount) anim_set_float(c, mount, "fi_move_speed", sp, 1);
    else g_speed[1].on = false;
}

static int field_update_hook(Cpu *c, uint64_t addr) {
    rt_call_original(c, addr);
    uint64_t save[32], sp = c->sp;
    memcpy(save, c->x, sizeof save);
    uint64_t t = now_ms();
    static uint64_t t_frame;
    float dt_frame = t_frame && t - t_frame < 200 ? (float)(t - t_frame) / 1000.0f : 1.0f / 30;
    static uint64_t g_arrived_at;  // (the arrival's end: the field back after its pause)
    if (g_join_at && g_join_now == false && !g_arrived_at && t_frame && t_frame >= g_join_at && t - t_frame >= ARRIVAL_PAUSE_MS) g_arrived_at = t;
    if (!g_join_at) g_arrived_at = 0;
    t_frame = t;
    PlayerState p1 = read_player(c, 0), p2 = read_player(c, 1);
    uint64_t zone = read_zone(c);
    // this game's player, for the other game
    static float last_pos[3];
    static uint64_t last_t;
    pthread_mutex_lock(&C.mu);
    if (p1.ok) {
        State *s = &C.local.s;
        float dt = last_t ? (float)(t - last_t) / 1000.0f : 0;
        for (int k = 0; k < 3; k++) {
            float v = dt > 0.001f ? (p1.pos[k] - last_pos[k]) / dt : 0;
            s->vel[k] = fabsf(v) > 2000 ? 0 : s->vel[k] * 0.5f + v * 0.5f;  // (a jump - a warp - isn't a speed)
            s->pos[k] = p1.pos[k];
            last_pos[k] = p1.pos[k];
        }
        memcpy(s->rot, p1.rot, sizeof s->rot);
        s->zone = zone;
        s->in_field = 1;
        s->tick++;
        C.local.valid = true;
        C.local.at = t;
        last_t = t;
    }
    bool active = C.mode && !C.paused && C.partner && t - C.partner_seen < COOP_TIMEOUT_MS;
    bool near_now = active && C.remote.valid && C.remote.s.in_field && t - C.remote.at < 4000 && C.remote.s.zone == zone;
    State rs = C.remote.s;
    float age = (float)(t - C.remote.at) / 1000.0f;
    bool look_ok = C.remote_look_ok;
    Look rlook = C.remote_look;
    bool need_local_look = !C.local_look_ok;
    pthread_mutex_unlock(&C.mu);
    static uint64_t t_look_read;
    if (need_local_look || t - t_look_read > 500) t_look_read = t, read_local_look();
    read_local_follow(c);  // (each frame: its change goes out at once)
    pthread_mutex_lock(&C.mu);
    bool follow_ok = C.remote_follow_ok;
    uint32_t follow_event = C.follow_event;
    Follow rfollow = C.remote_follow;
    pthread_mutex_unlock(&C.mu);

    g_free_p2 = active || getenv("LARECOMP_COOP_FREE_P2");
    if (active && !g_p2_wanted) input_p2_connect(true), g_p2_wanted = true;
    // The second player joins once per connection (the game's arrival drops it from the sky: parked out of sight
    // meanwhile) and then stays: away (another zone, a menu) it waits parked below the world, back it's put straight
    // where the other player is. It leaves (Player2Eject) when the connection ends.
    static bool joined, parked;
    if (g_arrived_at && g_arrived_at < g_join_at) g_arrived_at = 0;  // (an older join's)
    bool arriving = g_join_at && !g_arrived_at && t - g_join_at < ARRIVAL_MS;
    {
        static uint64_t logged_join;
        if (g_join_at && !arriving && logged_join != g_join_at) logged_join = g_join_at, LOG("[coop] the second player has arrived (%llu ms)\n", (unsigned long long)(t - g_join_at));
    }
    // (the look: waited for a little, from when the second player could join; without one the game's default)
    static uint64_t join_wanted;
    bool can_join = active && !(p2.ok && p2.active) && !arriving && p1.ok;
    if (!can_join) join_wanted = 0;
    else if (!join_wanted) join_wanted = t;
    bool look_wait = can_join && !look_ok && t - join_wanted < 5000;
    if (can_join && !look_wait) {
        if (look_ok) p2_look_apply(&rlook);
        g_join_at = t, g_join_now = true, joined = true;
        LOG("[coop] the other player joins (second player%s)\n", look_ok ? ", in the other player's look" : "");
    }
    if (active && p2.ok && p2.active && p1.ok) {
        if (near_now && arriving && !parked) {  // (the first arrival: the drop, onto the other player's place)
            for (size_t i = 0; i < sizeof POS_NOW / sizeof *POS_NOW; i++)
                RF(p2.obj, POS_NOW[i]) = rs.pos[0], RF(p2.obj, POS_NOW[i] + 8) = rs.pos[2];
            for (int k = 0; k < 4; k++)  // (and facing the other player's way from the start)
                RF(p2.obj, 0xa0 + 4 * k) = rs.rot[k], RF(p2.obj, 0xbf0 + 4 * k) = rs.rot[k];
        } else if (near_now && !arriving) {
            if (parked) {
                p2_place(p2.obj, rs.pos, true);
                p2.pos[0] = rs.pos[0], p2.pos[1] = rs.pos[1], p2.pos[2] = rs.pos[2];
                parked = false;
            }
            drive_p2(c, &p2, &rs, age, dt_frame);
        } else {
            float park[3] = {p1.pos[0], p1.pos[1] + PARK_DEPTH, p1.pos[2]};
            p2_place(p2.obj, park, true);
            anim_set_float(c, p2.obj, "fi_move_speed", 0, 0);
            g_speed[1].on = false;
            if (!parked) LOG("[coop] the second player is away (parked)\n");
            parked = true;
            // (its walking Pokémon goes with it, at once - else it stays at the door it went through)
            g_follow_out = false;
            if (joined && get_obj(c, GET_P_BUDDY, 1)) {
                LOG("[coop] the second player's walking Pokémon goes (the second player is away)\n");
                follow_call(c, FOLLOW_DELETE);
            }
        }
    }
    // the second player's walking Pokémon: the other player's (out or in its ball, which one)
    g_follow_coop = active && joined;
    static bool was_here;  // (the second player was here, in this place, last frame)
    if (g_follow_coop && p2.ok && p2.active && !arriving && near_now && !parked) {
        static uint64_t t_follow;
        static uint8_t made_ec[8];
        static uint64_t appear_until;
        uint64_t have = get_obj(c, GET_P_BUDDY, 1);
        bool want = follow_ok && rfollow.out;
        g_follow_out = want;
        bool other = have && want && memcmp(made_ec, rfollow.core, 4);  // (another Pokémon: its encryption constant)
        // (at once on an event - the other player's change, the second player's arrival here; else not more often
        // than every 1.5 s, against a loop with the game)
        static uint32_t seen_event;
        bool now = follow_event != seen_event || !was_here || t - t_follow > 1500;
        was_here = true;
        if (have && (!want || other) && now) {
            seen_event = follow_event;
            LOG("[coop] the second player's walking Pokémon goes\n");
            follow_call(c, FOLLOW_DELETE);
            t_follow = t;
        } else if (!have && want && now) {
            seen_event = follow_event;
            t_follow = t;
            g_follow_want = rfollow;
            g_follow_want_ok = true;
            bool made = follow_with_data(c, FOLLOW_CREATE);
            if (made) appear_until = t + 5000;
            memcpy(made_ec, rfollow.core, 4);
            LOG("[coop] the second player's walking Pokémon: %s\n", made ? "made" : "not made (not here)");
        } else if (have && want && appear_until) {  // (out of its ball, once it's there)
            if (follow_with_data(c, FOLLOW_APPEAR)) LOG("[coop] the second player's walking Pokémon comes out of its ball\n"), appear_until = 0;
            else if (t > appear_until) LOG("[coop] the second player's walking Pokémon: no way out of its ball\n"), appear_until = 0;
        }
    } else
        was_here = false;
    if (!active && joined && p2.ok && p2.active) {  // (the connection ended: its leave, animated)
        LOG("[coop] the other player leaves (second player)\n");
        if (parked) p2_eject(c);
        else p2_leave_animated(c);
        joined = parked = false;
        g_join_at = 0;
    }
    if (!joined && g_p2_dress_saved) p2_look_restore();
    // a look that came late or changed (the other player changed clothes): the second player leaves and joins again
    // (g_p2_dress_saved: a look applied, g_p2_dress_now; else it joined as the game's default)
    if (active && joined && look_ok && !arriving && p2.ok && p2.active && (!g_p2_dress_saved || memcmp(rlook.dress, g_p2_dress_now, DRESS_LEN))) {
        LOG("[coop] the other player's look changed: the second player joins again\n");
        if (parked) p2_eject(c);
        else p2_leave_animated(c);
        joined = parked = false;
        g_join_at = t;  // (its leave plays meanwhile)
    }
    if (getenv("LARECOMP_COOP_BUDDYDUMP") && renderer_game_frame() % 150 == 0) {  // (research: the partner Pokémon)
        for (int i = 0; i < 2; i++) {
            uint64_t b = get_obj(c, GET_P_BUDDY, (uint64_t)i);
            LOG("[coop] buddy %d: %llx vt %llx pos (%.0f %.0f %.0f)\n", i, (unsigned long long)b, (unsigned long long)(b ? R64(b, 0) : 0),
                b ? RF(b, 0x90) : 0, b ? RF(b, 0x94) : 0, b ? RF(b, 0x98) : 0);
        }
    }
    if (getenv("LARECOMP_COOP_ANIMDUMP") && p1.ok && p2.ok && renderer_game_frame() % 300 == 0) {
        for (int w = 0; w < 2; w++) {
            uint64_t o = w ? p2.obj : p1.obj, m = R64(o, 0x388);
            LOG("[coop] animdump %s obj %llx m %llx:", w ? "p2" : "p1", (unsigned long long)o, (unsigned long long)m);
            if (m) for (int k = -0x50; k < 0x300; k += 8) { uint64_t v = R64(m, k); if (v >> 32 == 0x72 || v >> 32 == 0x70) LOG(" %x=%llx", k, (unsigned long long)v); }
            LOG("\n");
        }
    }
    if (getenv("LARECOMP_COOP_DUMP") && p1.ok && renderer_game_frame() % 3 == 0) {  // (research: the player's motion fields)
        static float last[0x400];
        float *now = (float *)(uintptr_t)p1.obj;
        char line[3000];
        int n = 0;
        for (int i = 0x30; i < 0x400 && n < 2900; i++) {
            if (i >= 0x24 && i < 0x2c) continue;
            float d = now[i] - last[i];
            if (d == d && d != 0 && now[i] < 1e5f && now[i] > -1e5f && (i < 0x24 || i > 0x30))
                n += snprintf(line + n, sizeof line - n, " %x:%g", i * 4, now[i]);
        }
        memcpy(last, now, sizeof last);
        if (n) LOG("[coop] p1 f%llu:%s\n", (unsigned long long)renderer_game_frame(), line);
    }
    if (g_log && renderer_game_frame() % 30 == 0)
        LOG("[coop] zone %llx p1 (%.0f %.0f %.0f) p2 %d%d (%.0f %.0f %.0f) remote %d zone %llx (%.0f %.0f %.0f) stick %d %d\n",
            (unsigned long long)zone, p1.pos[0], p1.pos[1], p1.pos[2], p2.ok, p2.active, p2.pos[0], p2.pos[1], p2.pos[2], near_now,
            (unsigned long long)rs.zone, rs.pos[0], rs.pos[1], rs.pos[2], g_p2_lx, g_p2_ly);
    memcpy(c->x, save, sizeof save);
    c->sp = sp;
    return 1;
}

void coop_configure(void) {
    static bool hooked;
    g_log = getenv("LARECOMP_COOP_LOG") != NULL;
    if (g_settings.coop_mode == COOP_HOST && !g_settings.coop_code[0]) coop_new_code(), settings_save();
    coop_start();
    if (hooked || !rt_addr(FIELD_UPDATE)) return;  // (a build runtime/fnhook.c doesn't know)
    hooked = true;
    rt_register_fnhook(FIELD_UPDATE, field_update_hook);
    rt_register_fnhook(FIELD_REQUESTS, field_requests_hook);
    rt_register_fnhook(ANIM_FLOAT_SET_IN, anim_set_hook);
    rt_register_fnhook(MODEL_P2, p2_model_hook);
    rt_register_fnhook(FOLLOW_CREATE, follow_create_hook);
    rt_register_fnhook(FOLLOW_SLOT, follow_slot_hook);
    rt_register_fnhook(PLAYER_FOLLOW_TICK, follow_tick_hook);
    rt_register_fnhook(POKE_KIND, poke_kind_hook);
    rt_register_fnhook(ZONE_EXIT, zone_exit_hook);
}
