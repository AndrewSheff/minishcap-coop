#ifndef PORT_PLAYER_CTX_H
#define PORT_PLAYER_CTX_H

/* PC current-player aliases. Keep these untyped so global.h can
 * include them before entity.h, player.h and structures.h. An existing
 * extern T gName declaration expands into the matching pointer declaration.
 * port_player_storage.h selects all six bindings together. */
#ifdef PC_PORT

#define PORT_MAX_PLAYERS 2

#define gPlayerEntity (*gPortCurPlayerEntity)
#define gPlayerState (*gPortCurPlayerState)
#define gActiveItems (*gPortCurActiveItems)
#define gPlayerClones (*gPortCurPlayerClones)
#define gPossibleInteraction (*gPortCurPossibleInteraction)
#define gCarriedEntity (*gPortCurCarriedEntity)

/* Player items (sword, shield, bow...) load their tiles into the fixed VRAM
 * slot 3. Player 2's items take a free slot of their own instead, so the
 * two Links' items don't overwrite each other's tiles (port_coop.c). */
#ifdef __cplusplus
extern "C" {
#endif
unsigned int Port_Coop_PlayerItemGfxSlot(void);
#ifdef __cplusplus
}
#endif
#define PLAYER_ITEM_GFX_SLOT Port_Coop_PlayerItemGfxSlot()

#else
#define PLAYER_ITEM_GFX_SLOT 3
#endif /* PC_PORT */
#endif /* PORT_PLAYER_CTX_H */
