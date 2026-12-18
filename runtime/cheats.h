// Cheats (runtime/cheats.c): the F12 Cheats tab's switches, and the game code's calls at the cheat sites.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    CHEAT_SHINY,          // every Pokémon made is shiny
    CHEAT_SHINY_HOLD_B,   // ... while B is held
    CHEAT_SHINY_PAUSE,    // the game stops when a shiny is made, until A
    CHEAT_IV6,            // six perfect IVs
    CHEAT_INF_HP,         // the party's Pokémon lose no HP in battle
    CHEAT_INF_PP,         // moves use no PP
    CHEAT_MONEY,          // (from here: data cheats) 9,999,999 money
    CHEAT_MEDICINE,       // all medicine x999
    CHEAT_TMS,            // all 60 TMs
    CHEAT_POWERUPS,       // all power-ups x999
    CHEAT_CANDIES,        // all candies x999
    CHEAT_CATCH_ITEMS,    // all catching items (Poké Balls, berries) x999
    CHEAT_BATTLE_ITEMS,   // all battle items x999
    CHEAT_COMBO,          // the catch combo held at 100 / 200 / 999
    CHEAT_PLAY_AS,        // the partner Pokémon: Pikachu or Eevee
    CHEAT_COUNT
};
enum { CHEAT_GROUP_POKEMON, CHEAT_GROUP_BATTLE, CHEAT_GROUP_ITEMS, CHEAT_GROUP_WORLD };
enum { CHEAT_READY, CHEAT_WAITING, CHEAT_MISSING };  // cheat_status: works / its data not loaded yet (no save) / not in this build

typedef struct {
    const char *key;  // its name in larecomp.ini
    int group;
} CheatInfo;
extern const CheatInfo g_cheats[CHEAT_COUNT];
extern int g_cheat_combo;    // 0: 100, 1: 200, 2: 999
extern int g_cheat_play_as;  // 0: Pikachu, 1: Eevee

bool cheat_on(int id);
void cheat_set(int id, bool on);   // (updates g_settings.cheats; the caller saves)
void cheat_options_changed(void);  // after g_cheat_combo / g_cheat_play_as changed
int cheat_status(int id);
bool cheats_paused_on_shiny(void);
bool cheats_any_on(void);        // online play is off (and can't be switched on) while this is true
void cheats_block_online(void);  // switches online play off when a cheat is on
void cheats_load_settings(void);  // g_settings.cheats -> the switches (after settings_load)
void cheats_frame(uint64_t frame);  // once per presented frame (hle/input.c)

#ifdef __cplusplus
}
#endif
