#ifndef PORT_COOP_H
#define PORT_COOP_H

/* Local co-op: a second Link driven by its own input.
 *
 * Player 2 is a real PLAYER entity (gPortPlayerEntities[1]) in the player
 * list. While it — or anything it spawned (sword, items, effects) — updates,
 * the "current player" macros (include/port_player_ctx.h) point at player 2's
 * storage, so the unchanged player code runs for it. Everything else in the
 * world still sees player 1. */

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

/* Port_UpdateInput: player 2's held GBA keys (active-high mask). */
void Port_Coop_SetP2Keys(unsigned short heldKeys);

/* Once per frame, between game frames: joining, re-spawning after an area
 * load, following player 1 into a new room. */
void Port_Coop_FrameTick(void);

struct Entity_;
int Port_Coop_CheckPauseMenuP2(void);
int Port_Coop_ItemIsMine(const struct Entity_* entity);
int Port_Coop_HudVisible(void);
int Port_Coop_HudTileBase(void);
unsigned int Port_Coop_PlayerGfxSlot(struct Entity_* player);
unsigned int Port_Coop_PlayerGfxCount(struct Entity_* player);
void Port_Coop_OnFuse(void);
void Port_Coop_OnInteract(struct Entity_* entity);
void Port_Coop_OnMenuFadeIn(unsigned int menu);
void Port_Coop_LightCircle(int* x, int* y, int* radius);
void Port_Coop_CameraFocus(const struct Entity_* target, int* x, int* y);
struct Entity_* Port_Coop_PickEnemyTarget(struct Entity_* (*filter)(void));
int Port_Coop_IsP2Active(void);
int Port_Coop_BottleInUse(unsigned int item);
int Port_Coop_ObjectInUse(const void* entity);
int Port_Coop_BlockPending(unsigned int position, unsigned int layer);
void Port_Coop_CollideOtherPlayer(void* obstacle);

/* ram_UpdateEntities: switch to the entity's owner before its update and
 * collision, back to player 1 after. Returns the token for End;
 * PORT_COOP_SKIP_UPDATE = don't update (or draw) this entity this frame. */
#define PORT_COOP_SKIP_UPDATE 3
#define PORT_COOP_FOCUS 4 /* an enemy updating as "focused on" a player */
int Port_Coop_BeginEntityUpdate(void* entity);
void Port_Coop_EndEntityUpdate(int token);

/* AppendEntityToList hook: entities created while player 2 is current
 * belong to player 2. */
void Port_Coop_OnEntityAppended(void* entity);
void Port_Coop_BeforeRoomRecycle(void);

/* 0 = player 1, 1 = player 2. */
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
int Port_Coop_UsesSharedHearts(void);
void Port_Coop_OnFairyRevive(void);
int Port_Coop_P2Health(int* health);
unsigned char Port_Coop_P2SavedHealth(void);
void Port_CoopItems_Leave(void);
unsigned char Port_CoopItems_Equipped(int slot);

/* Player selection, collision and rendering. */
int Port_Coop_IsPlayer2Entity(const void* entity);
/* An invalid index returns -1 without changing the current selection. */
int Port_Coop_PushPlayer(int idx);
void Port_Coop_PopPlayer(int prev);
int Port_Coop_PushOtherPlayer(void);
int Port_Coop_RescueWallMasterVictim(void);
int Port_Coop_TextBoxShared(void);
int Port_Coop_MenuOwnedByP2(void);
void Port_Coop_FinishP2Fusion(const void* fuser);
void Port_Coop_CarryOtherPlayer(int dx, int dy);
int Port_Coop_BeginCollision(const void* a, const void* b);
void Port_Coop_EndCollision(int token);
unsigned int Port_Coop_PlayerPalette(unsigned int paletteId);
int Port_Coop_IsP2Palette(unsigned int paletteId);
unsigned int Port_Coop_P2PaletteBase(unsigned int paletteId);
void Port_Coop_TintP2Palette(unsigned short* colors);

#ifdef __cplusplus
}
#endif

#endif /* PORT_COOP_H */
