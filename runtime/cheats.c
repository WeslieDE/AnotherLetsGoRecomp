// Cheats (F12 > Cheats): the Atmosphere cheats for Let's Go Pikachu / Eevee, each one switched on and off on its own.
//
// Two kinds. Code cheats change an instruction of the game; here the generator compiled those instructions as a
// choice (runtime/cheat_sites.h) and rt_cheat_word below makes it, per call, from the cheats switched on. Data cheats
// write the game's memory (money, the bag, the catch combo...) a few times a second, as Atmosphere's cheat VM does;
// their places are found in the game's own data each time (cheats_frame), not taken from the Switch's heap layout.
//
// Switched-on cheats are saved in larecomp.ini (cheats = <key>,<key>...).
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "cheat_sites.h"
#include "cheats.h"
#include "hle.h"
#include "lan.h"
#include "rt.h"
#include "settings.h"

uint64_t input_held_buttons(void);  // hle/input.c
enum { BTN_A = 0, BTN_B = 1 };

// ---- the cheats

const CheatInfo g_cheats[CHEAT_COUNT] = {
    [CHEAT_SHINY] = {"shiny", CHEAT_GROUP_POKEMON},
    [CHEAT_SHINY_HOLD_B] = {"shiny_hold_b", CHEAT_GROUP_POKEMON},
    [CHEAT_SHINY_PAUSE] = {"shiny_pause", CHEAT_GROUP_POKEMON},
    [CHEAT_IV6] = {"iv6", CHEAT_GROUP_POKEMON},
    [CHEAT_INF_HP] = {"inf_hp", CHEAT_GROUP_BATTLE},
    [CHEAT_INF_PP] = {"inf_pp", CHEAT_GROUP_BATTLE},
    [CHEAT_MONEY] = {"max_money", CHEAT_GROUP_ITEMS},
    [CHEAT_MEDICINE] = {"medicine", CHEAT_GROUP_ITEMS},
    [CHEAT_TMS] = {"tms", CHEAT_GROUP_ITEMS},
    [CHEAT_POWERUPS] = {"powerups", CHEAT_GROUP_ITEMS},
    [CHEAT_CANDIES] = {"candies", CHEAT_GROUP_ITEMS},
    [CHEAT_CATCH_ITEMS] = {"catch_items", CHEAT_GROUP_ITEMS},
    [CHEAT_BATTLE_ITEMS] = {"battle_items", CHEAT_GROUP_ITEMS},
    [CHEAT_COMBO] = {"combo", CHEAT_GROUP_WORLD},
    [CHEAT_PLAY_AS] = {"play_as", CHEAT_GROUP_WORLD},
};

static _Atomic bool g_on[CHEAT_COUNT];
int g_cheat_combo = 2;    // 0: 100, 1: 200, 2: 999
int g_cheat_play_as = 0;  // 0: Pikachu, 1: Eevee

bool cheat_on(int id) { return id >= 0 && id < CHEAT_COUNT && atomic_load_explicit(&g_on[id], memory_order_relaxed); }

static void save_list(void) {
    char s[sizeof g_settings.cheats] = "";
    size_t n = 0;
    for (int i = 0; i < CHEAT_COUNT; i++) {
        if (!cheat_on(i)) continue;
        const char *k = g_cheats[i].key;
        char opt[16] = "";
        if (i == CHEAT_COMBO) snprintf(opt, sizeof opt, ":%d", g_cheat_combo);
        if (i == CHEAT_PLAY_AS) snprintf(opt, sizeof opt, ":%d", g_cheat_play_as);
        n += (size_t)snprintf(s + n, n < sizeof s ? sizeof s - n : 0, "%s%s%s", n ? "," : "", k, opt);
    }
    snprintf(g_settings.cheats, sizeof g_settings.cheats, "%s", s);
}

void cheat_set(int id, bool on) {
    if (id < 0 || id >= CHEAT_COUNT) return;
    // the shiny cheats exclude each other (one site: always / while B is held)
    if (on && id == CHEAT_SHINY) atomic_store(&g_on[CHEAT_SHINY_HOLD_B], false);
    if (on && id == CHEAT_SHINY_HOLD_B) atomic_store(&g_on[CHEAT_SHINY], false);
    atomic_store(&g_on[id], on);
    LOG("[cheats] %s %s\n", g_cheats[id].key, on ? "on" : "off");
    save_list();
    if (on) cheats_block_online();
}

bool cheats_any_on(void) {
    for (int i = 0; i < CHEAT_COUNT; i++)
        if (cheat_on(i)) return true;
    return false;
}

// Fair play: no online multiplayer with cheats on. Online is switched off, and stays off (its switch greyed out,
// ui_page_multiplayer) until every cheat is off again.
void cheats_block_online(void) {
    if (!cheats_any_on() || !g_settings.online) return;
    g_settings.online = false;
    LOG("[cheats] online play switched off while cheats are on\n");
    online_settings_changed();
}

void cheat_options_changed(void) { save_list(); }

void cheats_load_settings(void) {
    char s[sizeof g_settings.cheats];
    snprintf(s, sizeof s, "%s", g_settings.cheats);
    for (char *tok = strtok(s, ","); tok; tok = strtok(NULL, ",")) {
        while (*tok == ' ') tok++;
        char *opt = strchr(tok, ':');
        if (opt) *opt++ = 0;
        for (int i = 0; i < CHEAT_COUNT; i++) {
            if (strcmp(tok, g_cheats[i].key)) continue;
            atomic_store(&g_on[i], true);
            if (opt && i == CHEAT_COMBO) g_cheat_combo = atoi(opt) % 3;
            if (opt && i == CHEAT_PLAY_AS) g_cheat_play_as = atoi(opt) & 1;
        }
    }
    if (cheats_any_on() && g_settings.online) {  // (online.c isn't up yet: only the setting)
        g_settings.online = false;
        LOG("[cheats] cheats on: online play off\n");
    }
}

// ---- code cheats: the sites (runtime/cheat_sites.h), found in the loaded main as the generator found them

static const struct { const char *pat; int idx; } k_sites[CS_COUNT] = {
#define CHEAT_SITE_ROW(name, pat, idx, ...) [name] = {pat, idx},
    CHEAT_SITES(CHEAT_SITE_ROW)
#undef CHEAT_SITE_ROW
};
static uint64_t g_site_addr[CS_COUNT];
static bool g_sites_scanned;

static int nib(char ch) { return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1; }

// pattern -> words and nibble masks
static int parse_pat(const char *p, uint32_t *w, uint32_t *m, int max) {
    int n = 0;
    while (*p && n < max) {
        while (*p == ' ') p++;
        if (!*p) break;
        uint32_t v = 0, mk = 0;
        for (int i = 0; i < 8 && *p && *p != ' '; i++, p++) {
            int d = nib(*p);
            v <<= 4, mk <<= 4;
            if (d >= 0) v |= (uint32_t)d, mk |= 0xf;
        }
        w[n] = v, m[n] = mk, n++;
    }
    return n;
}

static void scan_sites(void) {
    if (g_sites_scanned || g_nmodules < 1) return;
    g_sites_scanned = true;
    const Module *mm = &g_modules[0];
    const uint32_t *t = (const uint32_t *)(uintptr_t)(mm->base + mm->text_off);
    size_t nw = mm->text_size / 4;
    for (int s = 0; s < CS_COUNT; s++) {
        uint32_t w[32], m[32];
        int n = parse_pat(k_sites[s].pat, w, m, 32), hits = 0;
        uint64_t at = 0;
        for (size_t i = 0; i + (size_t)n <= nw && hits < 2; i++) {
            if ((t[i] & m[0]) != w[0]) continue;
            int k = 1;
            while (k < n && (t[i + k] & m[k]) == w[k]) k++;
            if (k == n) hits++, at = mm->base + mm->text_off + (i + (size_t)k_sites[s].idx) * 4;
        }
        g_site_addr[s] = hits == 1 ? at : 0;
        LOG("[cheats] site %d: %s\n", s, hits == 1 ? "found" : hits ? "ambiguous" : "not in this build");
    }
}

// The sites each code cheat needs
static bool sites_ok(int id) {
    scan_sites();
    switch (id) {
    case CHEAT_SHINY: case CHEAT_SHINY_HOLD_B: return g_site_addr[CS_SHINY];
    case CHEAT_SHINY_PAUSE: return g_site_addr[CS_SHINY_FOUND];
    case CHEAT_IV6: return g_site_addr[CS_IV_NONE] && g_site_addr[CS_IV_COUNT];
    case CHEAT_INF_HP: return g_site_addr[CS_HP_MINUS] && g_site_addr[CS_HP_ZERO];
    case CHEAT_INF_PP: return g_site_addr[CS_PP_MINUS] && g_site_addr[CS_PP_MINUS_ORG];
    default: return true;
    }
}

static _Atomic int g_pausing;  // waiting for A at a shiny (pause when shiny)
bool cheats_paused_on_shiny(void) { return g_pausing; }

static bool player_bpp(uint64_t bpp) { return bpp && *(const uint8_t *)(uintptr_t)(bpp + 0x87) < 6; }

// Pause when shiny: hold the game here (as the cheat's endless loop does) until A is pressed (after being let go), or
// the cheat is switched off
static void shiny_pause(void) {
    if (!cheat_on(CHEAT_SHINY_PAUSE)) return;
    LOG("[cheats] shiny! paused until A\n");
    atomic_store(&g_pausing, 1);
    bool released = !(input_held_buttons() >> BTN_A & 1);
    while (cheat_on(CHEAT_SHINY_PAUSE) && !g_rt_unwind) {
        bool a = input_held_buttons() >> BTN_A & 1;
        if (!a) released = true;
        else if (released) break;
        SDL_Delay(10);
    }
    atomic_store(&g_pausing, 0);
}

// Called by the game code at every cheat site (tools/gen.py): the word to run there, 0 = the game's own
uint32_t rt_cheat_word(uint32_t site, Cpu *c) {
    switch (site) {
    case CS_SHINY:
        // (a forced shiny skips the roll below, so it never pauses: with every Pokémon shiny the pause would only
        // get in the way, even on the title screen)
        return cheat_on(CHEAT_SHINY) || (cheat_on(CHEAT_SHINY_HOLD_B) && (input_held_buttons() >> BTN_B & 1)) ? 0x14000027 : 0;
    case CS_SHINY_FOUND:  // w0 bit 0: this roll came out shiny
        if (c->x[0] & 1) shiny_pause();
        return 0;
    // battle: x0 the battle Pokémon, its id at +0x87 (0-5: the player's party; the opponents' and a partner's are higher)
    case CS_HP_MINUS:  // the amount (w1) 0
        if (cheat_on(CHEAT_INF_HP) && player_bpp(c->x[0])) c->x[1] = 0;
        return 0;
    case CS_HP_ZERO: return cheat_on(CHEAT_INF_HP) && player_bpp(c->x[0]) ? 0xd65f03c0 : 0;  // (ret)
    case CS_PP_MINUS: case CS_PP_MINUS_ORG:  // the amount (w2) 0
        if (cheat_on(CHEAT_INF_PP) && player_bpp(c->x[0])) c->x[2] = 0;
        return 0;
    case CS_IV_NONE: return cheat_on(CHEAT_IV6) ? 0xd503201f : 0;
    case CS_IV_COUNT: return cheat_on(CHEAT_IV6) ? 0x7100191f : 0;
    default: return 0;
    }
}

// ---- data cheats

// The bag's pouches (the save's MyItem block; PKHeX MyItem7b): u32 entries, item id in bits 0-14, count in 15-24,
// bit 30 "new". The cheats' item lists, in their order.
static const uint16_t k_medicine[] = {0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b,
                                      0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x26, 0x27, 0x28, 0x29, 0x2c5, 0x387};
static const uint16_t k_powerups[] = {0x33, 0x35, 0x51, 0x52, 0x53, 0x54, 0x55, 0x351};
static const uint16_t k_catch[] = {0x1, 0x2, 0x3, 0x4, 0xc, 0xa4, 0xa6, 0xa8, 0x35d, 0x35e, 0x35f, 0x360, 0x361, 0x362};
static const uint16_t k_battle[] = {0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x290, 0x293, 0x294, 0x295,
                                    0x296, 0x297, 0x29f, 0x2a0, 0x2a3, 0x2a4, 0x2a6, 0x2a7, 0x2f8, 0x2fa, 0x302};
enum { POUCH_MEDICINE = 0x000, POUCH_TM = 0x0f0, POUCH_CANDY = 0x2a0, POUCH_POWERUP = 0x5c0, POUCH_CATCH = 0x818,
       POUCH_BATTLE = 0x8e0 };

static void fill_pouch(uint64_t bag, uint32_t off, const uint16_t *ids, int n, uint32_t count) {
    uint32_t *p = (uint32_t *)(uintptr_t)(bag + off);
    for (int i = 0; i < n; i++) p[i] = 0x40000000u | count << 15 | ids[i];
}
static void fill_range(uint64_t bag, uint32_t off, uint32_t first, int n, uint32_t count, const uint16_t *extra, int ne) {
    uint32_t *p = (uint32_t *)(uintptr_t)(bag + off);
    for (int i = 0; i < ne; i++) p[i] = 0x40000000u | count << 15 | extra[i];
    for (int i = 0; i < n; i++) p[ne + i] = 0x40000000u | count << 15 | (first + (uint32_t)i);
}

typedef struct { uint64_t money, bag, combo, partner; } CheatPlaces;
uint64_t kernel_heap_size(void);

// Where the data cheats write. This port's heap is laid out as the Switch's (the game's own allocator, the same
// sizes), so the places are the Atmosphere cheats' heap offsets - checked before every use: the bag's entries must
// all be items (or empty), the partner byte Pikachu or Eevee, the combo a small count. A save not loaded yet (title
// screen), another layout (an update that moved things): nothing is written.
//   bag      heap + 0x53324ab4: the save's MyItem block (PKHeX MyItem7b), pouches at fixed offsets
//   money    0x9ac before it (the Misc block's money, its +4; the EdiZon cheat's pointer is Eevee 1.0.0's main only)
//   partner  0x2d0c before it (1 Pikachu, 2 Eevee)
//   combo    heap + 0x5e1cf500
enum { HEAP_BAG = 0x53324ab4, BAG_MONEY = 0x9ac, BAG_PARTNER = 0x2d0c, HEAP_COMBO = 0x5e1cf500, BAG_SIZE = 0xc00 };

static bool item_word_ok(uint32_t w) {
    if (!w) return true;
    uint32_t id = w & 0x7fff, n = w >> 15 & 0x3ff;
    return !(w & 0xbe000000u) && id && id < 0x800 && n <= 999;  // (count 0: key items, clothes)
}

static bool cheats_locate(CheatPlaces *pl) {
    memset(pl, 0, sizeof *pl);
    uint64_t hs = kernel_heap_size();
    if (hs < HEAP_COMBO + 4) return false;
    uint64_t bag = HEAP_BASE + HEAP_BAG;
    const uint32_t *w = (const uint32_t *)(uintptr_t)bag;
    int items = 0;
    for (int i = 0; i < BAG_SIZE / 4; i++) {
        if (!item_word_ok(w[i])) return false;
        items += w[i] != 0;
    }
    if (!items) return false;  // (an empty bag: no save loaded yet)
    pl->bag = bag;
    uint32_t money = *(const uint32_t *)(uintptr_t)(bag - BAG_MONEY);
    if (money <= 9999999) pl->money = bag - BAG_MONEY;
    uint8_t partner = *(const uint8_t *)(uintptr_t)(bag - BAG_PARTNER);
    if (partner == 1 || partner == 2) pl->partner = bag - BAG_PARTNER;
    uint32_t combo = *(const uint32_t *)(uintptr_t)(HEAP_BASE + HEAP_COMBO);
    if (combo <= 9999) pl->combo = HEAP_BASE + HEAP_COMBO;
    return true;
}
static void cheats_locate_reset(void) {}

static uint64_t g_frames;

void cheats_frame(uint64_t frame) {
    (void)frame;
    if (++g_frames % 6) return;  // (5 times a second at 30 fps: Atmosphere's VM runs at about 12)
    bool any = false;
    for (int i = CHEAT_MONEY; i < CHEAT_COUNT; i++) any |= cheat_on(i);
    if (!any) return;
    CheatPlaces pl;
    if (!cheats_locate(&pl)) return;
    if (cheat_on(CHEAT_MONEY) && pl.money) *(uint32_t *)(uintptr_t)pl.money = 9999999;
    if (pl.bag) {
        if (cheat_on(CHEAT_MEDICINE)) fill_pouch(pl.bag, POUCH_MEDICINE, k_medicine, 22, 999);
        if (cheat_on(CHEAT_TMS)) fill_range(pl.bag, POUCH_TM, 0x148, 60, 1, NULL, 0);  // (TM 1-60, one each)
        if (cheat_on(CHEAT_POWERUPS)) fill_pouch(pl.bag, POUCH_POWERUP, k_powerups, 8, 999);
        if (cheat_on(CHEAT_CANDIES)) {
            static const uint16_t first[] = {0x32};
            fill_range(pl.bag, POUCH_CANDY, 0x3c0, 98, 999, first, 1);
        }
        if (cheat_on(CHEAT_CATCH_ITEMS)) fill_pouch(pl.bag, POUCH_CATCH, k_catch, 14, 999);
        if (cheat_on(CHEAT_BATTLE_ITEMS)) fill_pouch(pl.bag, POUCH_BATTLE, k_battle, 23, 999);
    }
    if (cheat_on(CHEAT_COMBO) && pl.combo) {
        static const uint32_t v[] = {100, 200, 999};
        *(uint32_t *)(uintptr_t)pl.combo = v[g_cheat_combo % 3];
    }
    if (cheat_on(CHEAT_PLAY_AS) && pl.partner) *(uint8_t *)(uintptr_t)pl.partner = g_cheat_play_as ? 2 : 1;
}

// Whether a cheat can work in this game: its code sites are in this build, its data found (right now)
int cheat_status(int id) {
    if (!sites_ok(id)) return CHEAT_MISSING;
    if (id < CHEAT_MONEY) return CHEAT_READY;
    CheatPlaces pl;
    if (!cheats_locate(&pl)) return CHEAT_WAITING;
    switch (id) {
    case CHEAT_MONEY: return pl.money ? CHEAT_READY : CHEAT_WAITING;
    case CHEAT_COMBO: return pl.combo ? CHEAT_READY : CHEAT_WAITING;
    case CHEAT_PLAY_AS: return pl.partner ? CHEAT_READY : CHEAT_WAITING;
    default: return pl.bag ? CHEAT_READY : CHEAT_WAITING;
    }
}

RT_ON_RESET(cheats_reset) {
    g_sites_scanned = false;
    memset(g_site_addr, 0, sizeof g_site_addr);
    cheats_locate_reset();
}
