/* Player state shared with the save and equipment code. */
#include "port_player_storage.h"
#include "port_coop.h"
#include "port_runtime_config.h"
#include "save.h"

PortCoopState gPortCoopState = { .lastArea = 0xff, .lastRoom = 0xff };
#define sP2Active gPortCoopState.p2Active             /* player 2 has joined */
#define sCurrent Port_PlayerContextIndex()
static int sP2KnockOut;

static int SeparateHearts(void) {
    return sP2Active && !Port_Config_CoopSharedHearts();
}

int Port_Coop_CurrentPlayer(void) {
    return sCurrent;
}

int Port_Coop_IsP2Active(void) {
    return sP2Active;
}

/* HUD (src/ui.c): player 2's own health, when hearts are separate. */
int Port_Coop_P2Health(int* health) {
    if (!SeparateHearts() || !gPortCoopState.healthInit)
        return 0;
    *health = sCurrent == 1 ? gSave.stats.health : gPortCoopState.health[1];
    return 1;
}

static u8 P2RespawnHealth(void) {
    int hp = (gSave.stats.maxHealth / 2) & ~7;
    return (u8)(hp < 8 ? 8 : hp);
}

/* An ordinary slot resumes after the KO, without its countdown. Zero
 * means "no separate HP recorded" in .coop and would refill every heart.
 * Keep the running game and quicksaves at zero until the timer expires. */
unsigned char Port_Coop_P2SavedHealth(void) {
    int hp;
    if (!Port_Coop_P2Health(&hp))
        return 0;
    if (!hp && (sP2KnockOut || gPortCoopState.koTimer > 0))
        return P2RespawnHealth();
    return (u8)hp;
}
