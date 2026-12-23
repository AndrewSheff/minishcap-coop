#ifndef PORT_COOP_H
#define PORT_COOP_H

/* Local co-op state and equipment for the native port. */

#ifdef __cplusplus
extern "C" {
#endif

#ifdef MAX_ENTITIES
/* Coop state that belongs to the game state: captured by quicksaves. */
typedef struct PortCoopState {
    int p2Active;
    int hidden;
    int spawnSettle;
    int sessionChecked;
    unsigned char hiddenDraw;
    unsigned char lastArea;
    unsigned char lastRoom;
    unsigned char p2RAction; /* P2 reads its own previous interaction on R */
    unsigned char ownerEntities[MAX_ENTITIES];
    unsigned char ownerAux[MAX_AUX_PLAYER_ENTITIES];
    unsigned char focus[MAX_ENTITIES];
    /* Separate hearts (config coop_shared_hearts = false): each player's
     * health; the one not "current" is kept here, the current one is in
     * gSave.stats.health. */
    unsigned char health[2];
    unsigned char healthInit;
    unsigned char pad2;
    int koTimer; /* player 2 knocked out: frames until it is back */
    int passenger; /* player 1 rides (minecart, whirlwind glide): player 2 rides along */
} PortCoopState;
extern PortCoopState gPortCoopState;
#endif

int Port_Coop_IsP2Active(void);
int Port_Coop_CurrentPlayer(void);

/* Player 2's own A/B items (port_coop_items.c). */
void Port_CoopItems_Enter(void);
/* Update matching equipment for both players. Returns 1 if the pair
 * currently in gSave already had a button for this upgrade. */
int Port_CoopItems_ApplyUpgrade(unsigned int item);
int Port_CoopItems_ResetStoredLantern(void);
void Port_CoopItems_OnPauseMenuOpen(void);
int Port_CoopItems_MenuIsP2(void);
void Port_CoopItems_FrameTick(void);
int Port_CoopItems_SlotJoined(void);
int Port_CoopItems_SlotHealth(void);
int Port_Coop_P2Health(int* health);
unsigned char Port_Coop_P2SavedHealth(void);
void Port_CoopItems_Leave(void);
unsigned char Port_CoopItems_Equipped(int slot);

#ifdef __cplusplus
}
#endif

#endif /* PORT_COOP_H */
