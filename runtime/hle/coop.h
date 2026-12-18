// Online co-op (runtime/hle/coop.c, docs/COOP.md): for the F12 Multiplayer tab and the start screen.
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { COOP_OFF, COOP_HOST, COOP_GUEST };  // g_settings.coop_mode
#define COOP_CODE_LEN 8
#define COOP_TIMEOUT_MS 10000  // the other game not heard this long: disconnected (and looked for again)
#define COOP_STATE_HZ 20

enum { COOP_S_OFF, COOP_S_SEARCHING, COOP_S_CONNECTED, COOP_S_PAUSED };
int coop_status(char *buf, int size);  // COOP_S_*, and a line about it
// A typed code -> upper case, spaces / dashes dropped; false: not 8 letters / digits
bool coop_code_normalize(const char *in, char out[COOP_CODE_LEN + 1]);
void coop_new_code(void);  // a fresh g_settings.coop_code (the caller saves)
void coop_configure(void);

#ifdef __cplusplus
}
#endif
