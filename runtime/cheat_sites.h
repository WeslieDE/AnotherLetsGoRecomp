// Cheat sites: instructions of the game's main the F12 Cheats tab (runtime/cheats.c) can switch at runtime.
//
// A static recompilation has no code in memory to patch the way Atmosphere's cheats do: the game's ARM64 code is C
// already. So the generator (tools/gen.py, which reads this file) compiles each site as a choice: before the
// instruction it calls rt_cheat_word(site, c) and runs the alternative word that returns (lifted at the site's
// address), or the original one for any other value. The runtime decides from the cheats switched on (and can look at
// the registers, or wait, there).
//
// A site is found by a pattern of the instructions around it, not by address, so one entry serves Let's Go Pikachu and
// Eevee and their updates (the same function moves between builds, its code stays): hex words, '?' any nibble (calls
// and adrp, whose offsets change), the site the index-th word. The runtime (cheats.c) searches the same patterns in the
// loaded main to tell which cheats the game has. Changing this file rebuilds the game code (Makefile GAMELIB_SRCS).
//
// X(name, pattern, index, alternative words...)   (the addresses: Pikachu 1.0.0 / Eevee 1.0.0)
#pragma once

#define CHEAT_SITES(X)                                                                                                    \
    /* pokemon generation (0x739994 / 0x7399f4): the shiny roll's "never shiny" test. b to the always-shiny path */      \
    X(CS_SHINY, "f9400268 b100051f 54000280 f9400a74 b100069f 540002e0 f9400668 b24087e9 eb09011f 540002e0 92dfffa9 f2e00009", \
      9, 0x14000027)                                                                                                      \
    /* the reroll loop's exit when a roll is shiny (0x739a18): the runtime waits there for A (pause when shiny) */     \
    X(CS_SHINY_FOUND, "39409668 340002a8 2a1f03f4 9??????? 2a0003e8 b9401260 2a0803e9 2a0803e1 f9000669 9??????? 37000180 39409668", \
      10, 0)                                                                                                              \
    /* the number of perfect IVs (0x739a60: cbz when none; 0x739af0: the loop's count): 6 */                           \
    X(CS_IV_NONE, "2a0003e8 f9000668 79403e68 7101951f 54000063 52800c88 79003e68 3940e268 340001a8 7100191f 54000203 92800008", \
      8, 0xd503201f)                                                                                                      \
    X(CS_IV_COUNT, "79000116 3940e269 110006b5 12001ea8 6b09011f 54fffe83 79c00288 3100051f", 4, 0x7100191f)         \
    /* the battle Pokémon (BTL_POKEPARAM, x0; its id at +0x87, 0-5 the player's): HpMinus(bpp, amount w1) at 0x9e5ca0 */ \
    X(CS_HP_MINUS, "7940fc08 6b21211f 54000089 4b010108 7900fc08 d65f03c0 7900fc1f f9403000 1???????", 0, 0)              \
    /* HpZero(bpp) at 0x9e5cd0 (a fainting move, OHKO): ret */                                                         \
    X(CS_HP_ZERO, "7900fc1f f9403000 1??????? 00000000 7940fc08 7940f80a", 0, 0xd65f03c0)                                \
    /* PpMinus(bpp, move w1, amount w2) at 0x9e4bb0, and the one of the moves shown (+0x290) at 0x9e4bf0 */            \
    X(CS_PP_MINUS, "12001c28 52800289 9ba90109 394a612a 4b02014b 6b22015f 1a8b33e2 390a6122 394a7129 340000c9", 0, 0)    \
    X(CS_PP_MINUS_ORG, "12001c28 52800289 9ba90109 394a7129 34000049 d65f03c0 52800289 9b090108 394a4109 4b220129", 0, 0)

enum {
#define CHEAT_SITE_ENUM(name, pat, idx, ...) name,
    CHEAT_SITES(CHEAT_SITE_ENUM)
#undef CHEAT_SITE_ENUM
    CS_COUNT
};
