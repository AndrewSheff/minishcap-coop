/*
 * port/port_coop.c — local two-player co-op.
 *
 * Player 2 is gPortPlayerEntities[1], a real PLAYER entity in gEntityLists[1].
 * ram_UpdateEntities dispatches it to the ordinary PlayerUpdate like player 1;
 * around that call (and around every entity player 2 spawned) the
 * "current player" pointers behind gPlayerEntity / gPlayerState /
 * gActiveItems / gPlayerClones / gPossibleInteraction / gCarriedEntity
 * (include/port_player_ctx.h) point at player 2's storage, and gInput holds
 * player 2's buttons. World updates default to player 1. Collision, enemy
 * targeting and interactions can select either player. The camera follows P1.
 *
 * Shared state player code writes but that belongs to player 1 is restored
 * after each player-2 update: the camera target, the R-button HUD hint.
 *
 * Lifecycle (Port_Coop_FrameTick, between frames):
 *   - join: any player-2 button (config coop_p2_join)
 *     spawns player 2 on player 1 through the game's own InitializePlayer;
 *   - before a room scroll recycles entities, release player 2's old items;
 *   - player 1 enters another room: player 2 is moved next to player 1;
 *   - an area load erases the entity lists: player 2 is spawned again.
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "main.h"
#include "game.h"
#include "subtask.h"
#include "common.h"
#include "entity.h"
#include "player.h"
#include "item_ids.h"
#include "room.h"
#include "area.h"
#include "asm.h"
#include "structures.h"
#include "save.h"
#include "message.h"
#include "enemy.h"
#include "projectile.h"
#include "collision.h"
#include "enemy/octorokBoss.h"
#include "manager.h"
#include "object.h"
#include "npc.h"
#include "kinstone.h"
#include "port_coop.h"
#include "port_player_storage.h"
#include "port_runtime_config.h"

#include "functions.h"
#include "physics.h"

#define P2 (&gPortPlayerEntities[1].base)

/* State that lives with the game state (quicksave captures it: port_quicksave.c). */
PortCoopState gPortCoopState = { .lastArea = 0xff, .lastRoom = 0xff };
#define sP2Active gPortCoopState.p2Active             /* player 2 has joined */
#define sSessionChecked gPortCoopState.sessionChecked /* the loaded file's "player 2 along" flag was read */
#define sLastArea gPortCoopState.lastArea
#define sLastRoom gPortCoopState.lastRoom
#define sHidden gPortCoopState.hidden                 /* player 1 is busy: player 2 is put away */
#define sHiddenDraw gPortCoopState.hiddenDraw         /* player 2's draw mode when put away */
#define sSpawnSettle gPortCoopState.spawnSettle       /* frames until a fresh spawn has taken its form */
#define sOwnerEntities gPortCoopState.ownerEntities   /* 1 = spawned while player 2 was current */
#define sOwnerAux gPortCoopState.ownerAux
#define sFocus gPortCoopState.focus                   /* enemies: the player each one is busy with */
#define sPassenger gPortCoopState.passenger           /* player 2 rides along with player 1 */

#define sCurrent Port_PlayerContextIndex()
static bool sJoinAfterTransition;
static unsigned short sP2Held, sP2PrevHeld;
static s16 sP2PrevX, sP2PrevY;       /* player 2's position before its update (leash) */

/* The leash: how far apart the two Links may be — a native 240x160 screen
 * minus a margin. Game logic, not the camera: the same on any view size. */
#define LEASH_X (240 - 48)
#define LEASH_Y (160 - 48)
/* Player 1 walked further than this away: player 2 is brought along. */
#define LEASH_PULL_X (LEASH_X + 24)
#define LEASH_PULL_Y (LEASH_Y + 24)

/* Owner of each pooled entity: 1 = spawned while player 2 was current. */
/* Enemies: the player each one is busy with (0 / 1, 0xff = not chosen yet). */
static int sFocusContext; /* an enemy / enemy projectile is updating */
static u8 sFocusTransitioning;            /* room-exit state before a focus switch to player 2 */
static PlayerRoomStatus sFocusStatus;

static unsigned char* OwnerSlot(const void* entity) {
    const GenericEntity* g = (const GenericEntity*)entity;
    if (g >= &gEntities[0] && g < &gEntities[MAX_ENTITIES])
        return &sOwnerEntities[g - gEntities];
    if (g >= &gAuxPlayerEntities[0] && g < &gAuxPlayerEntities[MAX_AUX_PLAYER_ENTITIES])
        return &sOwnerAux[g - gAuxPlayerEntities];
    return NULL;
}

static int SeparateHearts(void) {
    return sP2Active && !Port_Config_CoopSharedHearts();
}

int Port_Coop_UsesSharedHearts(void) {
    return sP2Active && Port_Config_CoopSharedHearts();
}

static int SetCurrent(int idx) {
    const int prev = Port_SelectPlayerContext(idx);
    /* Separate hearts: gSave.stats.health follows the selected player. */
    if (prev >= 0 && idx != prev && SeparateHearts() && gPortCoopState.healthInit) {
        gPortCoopState.health[prev] = gSave.stats.health;
        gSave.stats.health = gPortCoopState.health[idx];
    }
    return prev;
}

static int P2Linked(void);

u32 Port_Coop_PlayerGfxSlot(Entity* player) {
    return player == P2 ? 0 /* any free slot */ : 2;
}

/* Player 2 takes two slots: its animation tiles in the first (as player 1's
 * one slot), its HUD item icons in the second (src/ui.c). Compaction moves
 * both together and updates spriteVramOffset, so the HUD follows. */
u32 Port_Coop_PlayerGfxCount(Entity* player) {
    return player == P2 ? 2 : 1;
}

int Port_Coop_HudTileBase(void) {
    const Entity* p2 = P2;
    /* Not linked = an area load reset the slots and player 2 is about to
     * be spawned again: its old slot index is stale. */
    if (!sP2Active || p2->spriteAnimation[0] == 0 || !P2Linked())
        return -1;
    return p2->spriteVramOffset + 0x10;
}

int Port_Coop_HudVisible(void) {
    return sP2Active && !sHidden && gMain.task == TASK_GAME;
}

unsigned int Port_Coop_PlayerItemGfxSlot(void) {
    /* An enemy focused on player 2 isn't spawning player items; only player
     * 2's own update context is. */
    return (sCurrent == 1 && !sFocusContext) ? 0 /* any free slot */ : 3;
}

int Port_Coop_CurrentPlayer(void) {
    return sCurrent;
}

int Port_Coop_IsP2Active(void) {
    return sP2Active;
}

/* Bottle contents are shared, but the drink/pour animation consumes
 * them several frames after it starts. Reserve only the active bottle,
 * including when both buttons were pressed in the same frame. */
int Port_Coop_BottleInUse(unsigned int item) {
    const ItemBehavior* other = &gPortActiveItems[1 - sCurrent][ACTIVE_ITEM_0];
    return sP2Active && other->priority && other->behaviorId == item && P2Linked();
}

/* The two carry lists can still name the same entity during one frame.
 * A grab references it directly. After lifting, the held item wraps it. */
int Port_Coop_ObjectInUse(const void* entity) {
    const int partner = 1 - sCurrent;
    if (!sP2Active || !entity || !gPortPlayerStates[partner].heldObject || !P2Linked())
        return 0;
    const Entity* carried = gPortPlayerEntities[partner].carriedEntity;
    if (carried && carried->child == entity)
        return 1;
    for (int i = 0; i < MAX_ACTIVE_ITEMS; ++i) {
        const ItemBehavior* item = &gPortActiveItems[partner][i];
        if (item->priority && item->behaviorId == ITEM_TRY_PICKUP_OBJECT && item->field_0x18 == entity)
            return 1;
    }
    return 0;
}

/* The source tile stays pushable until BlockPushed_Init runs. The first
 * player's new object already holds the tile during that one-frame gap. */
int Port_Coop_BlockPending(unsigned int position, unsigned int layer) {
    if (!sP2Active)
        return 0;
    for (int i = 0; i < MAX_ENTITIES; ++i) {
        const Entity* e = &gEntities[i].base;
        if (e->next && e->kind == OBJECT && e->id == PUSHED_BLOCK && e->action == 0 &&
            e->collisionLayer == layer && COORD_TO_TILE(e) == position)
            return 1;
    }
    return 0;
}

void Port_Coop_SetP2Keys(unsigned short heldKeys) {
    sP2PrevHeld = sP2Held;
    sP2Held = heldKeys;
}

void Port_Coop_OnEntityAppended(void* entity) {
    unsigned char* owner = OwnerSlot(entity);
    const GenericEntity* g = (const GenericEntity*)entity;
    /* Spawned by player 2 (sword, arrows...) -> player 2's. Not when an enemy
     * merely focused on player 2 spawned it: its shots stay the world's. */
    if (owner)
        *owner = (unsigned char)(sFocusContext ? 0 : sCurrent);
    if (g >= &gEntities[0] && g < &gEntities[MAX_ENTITIES])
        sFocus[g - gEntities] = 0xff;
}

/* ---- player-2 context ------------------------------------------------- */

typedef struct {
    Input input;
    Entity* cameraTarget;
    u8 rActionInteractTile, rActionGrabbing, rActionPlayerState, rActionInteractObject;
    /* World freeze: player code raises the event priority for its own
     * events (item get, death, captured). Player 2's must not stop the
     * world for player 1; a freeze player 1 raised still stops player 2. */
    u8 eventPriority, entPriority;
    /* The area's minish-portal state (gArea.portal_*) is computed by the
     * portal manager from player 1. Read by player 2's code it made player 2
     * jump onto the stump and keep the portal pose: player 2 sees no portal. */
    u8 portalMode;
    /* Room exits are player 1's: one requested while player 2 is "the
     * player" (its stairs, an exit hole, a Wallmaster holding it) is
     * cancelled and player 2 is brought back to player 1 instead. */
    u8 transitioningOut;
    PlayerRoomStatus playerStatus;
    /* Separate hearts: player 2's death sequence ends in the game over
     * request (no fairy in a bottle, player.c sub_08071D04); cancelled
     * here and turned into a knock-out (Port_Coop_FrameTick). */
    u8 gameOver;
} SavedP1;

static SavedP1 sSaved;
static int sP2Rescue; /* bring player 2 back to player 1 at the next FrameTick */
static int sLeaveIsPlayer; /* the update ending is player 2's own (not an object it owns) */
static int sP2KnockOut;    /* player 2's death sequence ended without a fairy */

static void CancelP2Exit(u8 wasTransitioning, const PlayerRoomStatus* status);

/* Wall Masters raise the global event priority before requesting an exit.
 * Intercept P2's abduction before either change can freeze P1's room. */
int Port_Coop_RescueWallMasterVictim(void) {
    if (!sP2Active || sCurrent != 1)
        return 0;
    sP2Rescue = 1;
    return 1;
}

/* A world entity updates with player 2 as "the player" (focus contexts). */
static void FocusOnP2(void) {
    sFocusTransitioning = gRoomTransition.transitioningOut;
    sFocusStatus = gRoomTransition.player_status;
    Port_Coop_PushPlayer(1);
}

static void CancelP2Exit(u8 wasTransitioning, const PlayerRoomStatus* status) {
    if (!wasTransitioning && gRoomTransition.transitioningOut) {
        gRoomTransition.transitioningOut = 0;
        gRoomTransition.player_status = *status;
        sP2Rescue = 1;
        fprintf(stderr, "[coop] room exit requested by player 2 cancelled; player 2 returns to player 1\n");
    }
}
static Input sP2Input;

static void EnterP2(void) {
    sSaved.input = gInput;
    sSaved.cameraTarget = gRoomControls.camera_target;
    sSaved.rActionInteractTile = gHUD.rActionInteractTile;
    sSaved.rActionGrabbing = gHUD.rActionGrabbing;
    sSaved.rActionPlayerState = gHUD.rActionPlayerState;
    sSaved.rActionInteractObject = gHUD.rActionInteractObject;
    gHUD.rActionInteractObject = gPortCoopState.p2RAction;
    sSaved.eventPriority = gPriorityHandler.event_priority;
    sSaved.entPriority = gPriorityHandler.ent_priority;
    sSaved.portalMode = gArea.portal_mode;
    sSaved.transitioningOut = gRoomTransition.transitioningOut;
    sSaved.gameOver = gRoomTransition.field_0x4[1];
    sSaved.playerStatus = gRoomTransition.player_status;
    gArea.portal_mode = 0;
    gInput = sP2Input;
    SetCurrent(1);
    Port_CoopItems_Enter(); /* player 2's A/B choice in gSave.stats.equipped */
}

static void LeaveP2(void) {
    Port_CoopItems_Leave();
    SetCurrent(0);
    gInput = sSaved.input;
    /* Player code points the camera at "the player" (InitializePlayer, room
     * exits, ...): during player 2's turn that means player 2. Stage 1: the
     * camera stays on player 1. */
    if (gRoomControls.camera_target == P2)
        gRoomControls.camera_target = sSaved.cameraTarget;
    gHUD.rActionInteractTile = sSaved.rActionInteractTile;
    gHUD.rActionGrabbing = sSaved.rActionGrabbing;
    gHUD.rActionPlayerState = sSaved.rActionPlayerState;
    gPortCoopState.p2RAction = gHUD.rActionInteractObject;
    gHUD.rActionInteractObject = sSaved.rActionInteractObject;
    /* Undo freezes player 2 raised; a freeze it ends (an event it takes
     * part in finishing) stays ended. */
    if (gPriorityHandler.event_priority > sSaved.eventPriority &&
        gPortPlayerEntities[1].base.updatePriority < gPriorityHandler.event_priority)
        gPriorityHandler.event_priority = sSaved.eventPriority; /* kept when player 2 takes part (item get) */
    if (gPriorityHandler.ent_priority > sSaved.entPriority)
        gPriorityHandler.ent_priority = sSaved.entPriority;
    gArea.portal_mode = sSaved.portalMode;
    if (!sSaved.gameOver && gRoomTransition.field_0x4[1] && SeparateHearts()) {
        gRoomTransition.field_0x4[1] = 0;
        sP2KnockOut = 1;
    }
    if (sLeaveIsPlayer)
        CancelP2Exit(sSaved.transitioningOut, &sSaved.playerStatus);
}

static void Ride(void);
static int ChooseFocus(const Entity* e, unsigned char* focus);
static int GrabFocus(const Entity* e, int focus);
static int FocusManaged(const Entity* e);
static const Entity* FocusRoot(const Entity* e);

int Port_Coop_BeginEntityUpdate(void* entity) {
    if (!sP2Active || sCurrent != 0)
        return 0;
    if (((const Entity*)entity)->kind == MANAGER && ((const Entity*)entity)->id == LIGHT_MANAGER && !sHidden &&
        P2Linked() && !(gPortPlayerStates[0].flags & PL_USE_LANTERN) &&
        (gPortPlayerStates[1].flags & PL_USE_LANTERN)) {
        /* Dark rooms have one light circle (WIN0), drawn around "the
         * player" with a lit lantern: player 2's when only its lantern is
         * lit. */
        sFocusContext = 1;
        FocusOnP2();
        return PORT_COOP_FOCUS;
    }
    if (entity == (void*)P2) {
        if (sHidden)
            return PORT_COOP_SKIP_UPDATE; /* put away while player 1 is busy */
        /* The barrel and Gyorg transitions recreate the rider. Give a
         * fresh P2 one input-free update to load its sprite and palette. */
        const int initRider = P2->action == PLAYER_INIT &&
                              (gMain.substate == GAMEMAIN_BARRELUPDATE ||
                               (gPortPlayerStates[0].flags & PL_GYORG_FIGHT));
        if (sPassenger && !initRider) {
            Ride();
            return PORT_COOP_SKIP_UPDATE;
        }
        sP2PrevX = P2->x.HALF.HI;
        sP2PrevY = P2->y.HALF.HI;
        EnterP2();
        if (sPassenger) {
            gInput = (Input){ 0 };
            /* PlayerInit checks the floor before the scripted jump has
             * reached Gyorg. A rider has support even above the pit. */
            if (gPortPlayerStates[0].flags & PL_GYORG_FIGHT)
                gPlayerState.field_0x14 = 1;
        }
        /* Player 1's UpdatePlayerInput ran at the top of UpdateEntities;
         * player 2's runs here, against player 2's gInput / gPlayerState. */
        UpdatePlayerInput();
        return 2;
    }
    {
        unsigned char* owner = OwnerSlot(entity);
        const GenericEntity* g = (const GenericEntity*)entity;
        if ((!owner || *owner == 0) && g >= &gEntities[0] && g < &gEntities[MAX_ENTITIES] &&
            FocusManaged(&g->base)) {
            /* An enemy: while it updates, "the player" is the Link it is
             * busy with — the one it chases, hits, grabs or swallows. */
            const GenericEntity* root = (const GenericEntity*)FocusRoot(&g->base);
            if (sHidden || sPassenger || !P2Linked()) {
                /* Never run P2's capture or release against P1. */
                return GrabFocus(&root->base, sFocus[root - gEntities]) == 1 ? PORT_COOP_SKIP_UPDATE : 0;
            }
            sFocusContext = 1;
            if (ChooseFocus(&root->base, &sFocus[root - gEntities]) == 1)
                FocusOnP2();
            return PORT_COOP_FOCUS;
        }
        /* The large lily pad reads the puller's jar separately. P1 must
         * remain its driver for boarding and room transitions. */
        if ((!owner || *owner == 0) && !sHidden && g->base.kind == OBJECT && g->base.id != LILYPAD_LARGE &&
            (g->base.contactFlags & CONTACT_NOW) && Port_Coop_IsPlayer2Entity(g->base.contactedEntity)) {
            /* A world object player 2's gear touched this frame (gust jar
             * suction, cane, sword): its "what is the player doing" checks
             * (gustJarState...) read player 2's state for this update. A
             * pickup touched by player 2 is player 2's to collect: what it
             * spawns (the item-get scene) is player 2's too. */
            sFocusContext = g->base.id != GROUND_ITEM;
            FocusOnP2();
            return PORT_COOP_FOCUS;
        }
        if (owner && *owner == 1) {
            /* ...unless player 1 is the one holding it now. */
            int i;
            if (gPortPlayerStates[0].heldObject != 0)
                for (i = 0; i < MAX_ACTIVE_ITEMS; i++)
                    if (gPortActiveItems[0][i].field_0x18 == (Entity*)entity) {
                        *owner = 0;
                        return 0;
                    }
            EnterP2();
            return 1;
        }
    }
    return 0;
}

static const Entity* PreviousLilyPad(void) {
    const PlayerState* p1 = &gPortPlayerStates[0];
    const Entity* pad = p1->lilypad;
    if (sPassenger && (p1->flags & PL_FLAGS10000) && pad && OwnerSlot(pad) && pad->next &&
        pad->kind == OBJECT && pad->id == LILYPAD_LARGE)
        return pad;
    return NULL;
}

/* Draw the passenger behind P1, or on the pad while P1 is in the water. */
static void Ride(void) {
    static const s8 kBehind[4][2] = { { 0, 10 }, { -10, 0 }, { 0, -10 }, { 10, 0 } };
    Entity* p2 = P2;
    const Entity* p1 = &gPortPlayerEntities[0].base;
    const s8* off = kBehind[(p1->animationState >> 1) & 3];
    const Entity* pad = p1->action == PLAYER_DROWN ? PreviousLilyPad() : NULL;
    p2->x.HALF.HI = pad ? pad->x.HALF.HI : p1->x.HALF.HI + off[0];
    p2->y.HALF.HI = pad ? pad->y.HALF.HI : p1->y.HALF.HI + off[1];
    p2->z.WORD = p1->z.WORD;
    p2->collisionLayer = p1->collisionLayer;
    p2->spriteRendering.b3 = p1->spriteRendering.b3;
    p2->spritePriority.b0 = p1->spritePriority.b0 + 1;
    COLLISION_OFF(p2);
    DrawEntity(p2);
}

static int Apart(s32 x, s32 y, s32 limX, s32 limY) {
    const Entity* p1 = &gPortPlayerEntities[0].base;
    s32 dx = x - p1->x.HALF.HI, dy = y - p1->y.HALF.HI;
    return dx > limX || dx < -limX || dy > limY || dy < -limY;
}

/* The mushroom measures the pull and launch distance from its fixed base.
 * Moving P2 in between those steps can launch the player from the other
 * bank, even outside the room. Resume normal distance checks on landing. */
static int P2UsingMushroom(void) {
    const PlayerState* ps = &gPortPlayerStates[1];
    if (P2->action == PLAYER_08072C9C || ps->queued_action == PLAYER_08072C9C)
        return 1;
    if (ps->heldObject) {
        int i;
        for (i = 0; i < MAX_ACTIVE_ITEMS; i++) {
            const Entity* e = gPortActiveItems[1][i].field_0x18;
            if (e && OwnerSlot(e) && e->next && e->kind == OBJECT && e->id == PULLABLE_MUSHROOM && e->action == 2)
                return 1;
        }
    }
    return 0;
}

void Port_Coop_EndEntityUpdate(int token) {
    if (token == PORT_COOP_FOCUS) {
        sFocusContext = 0;
        if (sCurrent != 0) {
            CancelP2Exit(sFocusTransitioning, &sFocusStatus);
            Port_Coop_PopPlayer(0);
        }
        /* Enemy code may point the camera at "the player": keep it on 1. */
        if (gRoomControls.camera_target == P2)
            gRoomControls.camera_target = &gPortPlayerEntities[0].base;
        return;
    }
    if (token == 2) {
        /* Leash: player 2's own step may not take it further than a screen
         * from player 1 (it stops at the edge, like a wall). */
        Entity* p2 = P2;
        if (sPassenger)
            COLLISION_OFF(p2);
        /* Restoring the previous position can put P2 back in a pit or
         * pin them in Gleerok's rising lava. Keep the normal boundary in
         * other arenas so a rebound cannot pull P2 out of a boss attack. */
        int lavaRecoil = gRoomControls.area == AREA_CAVE_OF_FLAMES_BOSS && p2->knockbackDuration;
        if (p2->action != PLAYER_080728AC && !lavaRecoil &&
            Apart(p2->x.HALF.HI, p2->y.HALF.HI, LEASH_X, LEASH_Y) &&
            !Apart(sP2PrevX, sP2PrevY, LEASH_X, LEASH_Y) && !P2UsingMushroom()) {
            p2->x.HALF.HI = sP2PrevX;
            p2->y.HALF.HI = sP2PrevY;
        }
    }
    if (token == 2 && gPortPlayerStates[1].heldObject != 0) {
        /* Player 2 lifted or grabbed something (pot, statue...): from now on
         * that object updates as player 2's, so its "am I still held" checks
         * read player 2's state. Done here, before the object's own update
         * this frame. */
        int i;
        for (i = 0; i < MAX_ACTIVE_ITEMS; i++) {
            unsigned char* owner = OwnerSlot(gPortActiveItems[1][i].field_0x18);
            if (owner)
                *owner = 1;
        }
    }
    if (token) {
        sLeaveIsPlayer = token == 2;
        LeaveP2();
    }
}

/* GameMain_Update calls CheckInitPauseMenu() once a frame from the game
 * loop, i.e. for player 1 with player 1's input. Player 2's Start gets the
 * same check here, in player 2's context (its gInput, state and A/B). */
int Port_Coop_CheckPauseMenuP2(void) {
    int opened;
    if (!sP2Active || sHidden || sPassenger || sCurrent != 0 || !P2Linked() || !(sP2Input.newKeys & START_BUTTON))
        return 0;
    EnterP2();
    opened = CheckInitPauseMenu(); /* opens in player 2 mode (port_coop_items.c) */
    sLeaveIsPlayer = 1;
    LeaveP2();
    return opened;
}

/* Item ownership and shared interactions. */

/* FindEntityByID / FindNextDuplicateID for player items: only the current
 * player's own (player 2's while player 2's code runs, the rest otherwise). */
int Port_Coop_ItemIsMine(const Entity* entity) {
    const int mine = sCurrent == 1 && !sFocusContext;
    if (!sP2Active)
        return 1;
    return Port_Coop_IsPlayer2Entity(entity) == mine;
}

/* Player 2 itself, or an entity it spawned (sword, arrows, effects). */
int Port_Coop_IsPlayer2Entity(const void* entity) {
    if (!sP2Active || entity == NULL)
        return 0;
    if (entity == (const void*)P2)
        return 1;
    {
        unsigned char* owner = OwnerSlot(entity);
        return owner != NULL && *owner == 1;
    }
}

/* Select player storage and HP. Keep input, HUD and camera unchanged.
 * Pass the previous index to Port_Coop_PopPlayer, including on early exits. */
int Port_Coop_PushPlayer(int idx) {
    return SetCurrent(idx);
}

void Port_Coop_PopPlayer(int prev) {
    if (prev >= 0)
        SetCurrent(prev);
}

/* World objects that look for "the player" (floor buttons, pressure
 * plates) check the other player too: -1 when there is none, otherwise the
 * index to pass back to Port_Coop_PopPlayer. */
int Port_Coop_PushOtherPlayer(void) {
    if (!sP2Active || sHidden || sPassenger || !P2Linked())
        return -1;
    return Port_Coop_PushPlayer(1 - sCurrent);
}

/* The source tile has been cleared but the destination is not solid
 * yet. Resolve the moving obstacle against the partner as well. */
void Port_Coop_CollideOtherPlayer(void* obstacle) {
    Entity* object = obstacle;
    int prev = Port_Coop_PushOtherPlayer();
    if (prev >= 0) {
        if (object->collisionLayer & gPlayerEntity.base.collisionLayer)
            sub_0800445C(object);
        Port_Coop_PopPlayer(prev);
    }
}

/* Kinstone fusion started by player 2 (its L at a fusable NPC): the NPC
 * runs the fusion with player 1 as "the player", but the kinstone menu it
 * opens (subtask 4, src/common.c Fuse_Action1) is driven by player 2's
 * buttons until it closes. */
static int sFuseByP2;
static int sMenuP2;     /* 1 = opening, 2 = running */
static int sMenuP2Wait;

void Port_Coop_OnFuse(void) {
    sFuseByP2 = sCurrent == 1 && !sFocusContext;
    /* InitializeFuseInfo runs in the NPC's world context. Without the
     * selected offer it matches the piece against P1's last offer or 0. */
    if (sFuseByP2)
        gPortPossibleInteractions[0].kinstoneId = gPossibleInteraction.kinstoneId;
}

/* P1 may be standing at a different NPC. Remove only the completed offer
 * from the shared list and the initiating player's copy. */
void Port_Coop_FinishP2Fusion(const void* fuser) {
    for (int player = 0; player < 2; player++) {
        PossibleInteraction* state = &gPortPossibleInteractions[player];
        state->kinstoneId = KINSTONE_NONE;
        for (unsigned i = 0; i < ARRAY_COUNT(state->candidates); i++) {
            if (fuser && state->candidates[i].entity == fuser)
                state->candidates[i].kinstoneId = KINSTONE_NONE;
        }
    }
}

void Port_Coop_OnMenuFadeIn(unsigned int menu) {
    if (menu == 4 && sFuseByP2) {
        sMenuP2 = 1;
        sMenuP2Wait = 60;
    }
    sFuseByP2 = 0;
}

int Port_Coop_MenuOwnedByP2(void) {
    return sMenuP2 != 0;
}

static void MenuP2Tick(void) {
    const int inGame = gMain.task == TASK_GAME && gMain.state == GAMETASK_MAIN && gMain.substate == GAMEMAIN_UPDATE;
    if (sMenuP2 == 1) {
        if (!inGame || --sMenuP2Wait <= 0)
            sMenuP2 = 2;
    } else if (sMenuP2 == 2 && (inGame || gMain.task != TASK_GAME)) {
        sMenuP2 = 0;
    }
}

/* playerUtils.c: a player started an interaction (talk, open, use key).
 * Objects (chests, big-key doors...) then update as that player's, so an
 * item-get scene plays on the Link who opened them. NPCs keep running with
 * player 1 as "the player": their scripts may move it or start story
 * cutscenes, which stay player 1's; player 2 only starts the talk. */
void Port_Coop_OnInteract(Entity* entity) {
    unsigned char* owner = OwnerSlot(entity);
    if (owner == NULL || sFocusContext)
        return;
    *owner = (unsigned char)(entity->kind == NPC ? 0 : sCurrent);
}

/* Interaction candidates live in one world list (player 1's storage,
 * playerUtils.c WORLD_INTERACTIONS); player 2 reads its own copy, refreshed
 * every frame. Shop items stay player 1's (the shopkeeper's script checks
 * "the player" for the carried item). */
static void MirrorInteractions(void) {
    PossibleInteraction* p2 = &gPortPossibleInteractions[1];
    int i;
    memcpy(p2->candidates, gPortPossibleInteractions[0].candidates, sizeof(p2->candidates));
    for (i = 0; i < (int)(sizeof(p2->candidates) / sizeof(p2->candidates[0])); i++) {
        if (p2->candidates[i].type == INTERACTION_LIFT_SHOP_ITEM)
            p2->candidates[i].type = INTERACTION_NONE;
    }
}

/* Dark rooms (lightManager.c): one light circle. With both lanterns lit it
 * is centred between the Links and widened by half their distance. */
void Port_Coop_LightCircle(s32* x, s32* y, s32* radius) {
    /* The circle's row profile (sub_0801E24C) is built for one radius; a
     * widened circle rebuilds it, and so does the first normal frame after. */
    static int sWidened;
    const Entity* other;
    s32 ox, oy, dx, dy, adx, ady;
    if (!sP2Active || sHidden || !P2Linked() || !(gPortPlayerStates[0].flags & PL_USE_LANTERN) ||
        !(gPortPlayerStates[1].flags & PL_USE_LANTERN)) {
        if (sWidened) {
            sWidened = 0;
            sub_0801E24C(*radius, 0);
        }
        return;
    }
    other = &gPortPlayerEntities[1 - sCurrent].base;
    ox = other->x.HALF.HI - gRoomControls.scroll_x;
    oy = other->y.HALF.HI - gRoomControls.scroll_y - 9 + other->z.HALF.HI;
    dx = ox - *x;
    dy = oy - *y;
    adx = dx < 0 ? -dx : dx;
    ady = dy < 0 ? -dy : dy;
    *x += dx / 2;
    *y += dy / 2;
    *radius += (adx > ady ? adx + ady / 2 : ady + adx / 2) / 2; /* ~half the distance */
    if (*radius > 0xa0)
        *radius = 0xa0;
    sub_0801E24C(*radius, 0);
    sWidened = 1;
}

/* Shared damage can zero both entity HP fields in one frame. A fairy
 * heals the shared bar but ModHealth only updates the active entity.
 * The other one would start a second death as soon as the world unfreezes. */
void Port_Coop_OnFairyRevive(void) {
    if (Port_Coop_UsesSharedHearts() && P2Linked())
        gPortPlayerEntities[1 - sCurrent].base.health = gSave.stats.health;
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

/* A text box is open while player 2 plays: either player's buttons advance
 * it (port_bios.c), whoever started the talk. */
int Port_Coop_TextBoxShared(void) {
    return sP2Active && (gMessage.state & MESSAGE_ACTIVE) != 0;
}

/* Moving platforms (floating platforms, small lilypads) carry "the player"
 * standing on them. They check the other player with Port_Coop_PushOtherPlayer
 * and move it by the platform's own step here. */
void Port_Coop_CarryOtherPlayer(int dx, int dy) {
    Entity* other;
    if (!sP2Active || sHidden || !P2Linked() || (dx == 0 && dy == 0))
        return;
    other = &gPortPlayerEntities[1 - sCurrent].base;
    other->x.HALF.HI += dx;
    other->y.HALF.HI += dy;
}

/* A player hit directly takes precedence over the attack's owner. For
 * example, when P2's bomb hits P1, CalculateDamage writes P1's entity
 * HP and ModHealth must update P1's saved HP as well. Without a player
 * body in the pair, use the owner of P2's weapons and effects as before. */
int Port_Coop_BeginCollision(const void* a, const void* b) {
    const Entity* p1 = &gPortPlayerEntities[0].base;
    if (!sP2Active)
        return 0;
    if (a == p1 || b == p1)
        return sCurrent == 1 ? Port_Coop_PushPlayer(0) + 1 : 0;
    if (sCurrent == 0 && (Port_Coop_IsPlayer2Entity(a) || Port_Coop_IsPlayer2Entity(b)))
        return Port_Coop_PushPlayer(1) + 1;
    return 0;
}

void Port_Coop_EndCollision(int token) {
    if (token)
        Port_Coop_PopPlayer(token - 1);
}

/* Enemy target filters (src/code_08049DF4.c): run the filter for each
 * player and keep the eligible one nearest to the enemy being updated. */
Entity* Port_Coop_PickEnemyTarget(Entity* (*filter)(void)) {
    const Entity* self = gUpdateContext.current_entity;
    Entity* best = NULL;
    s32 bestD2 = 0x7fffffff;
    int prev, i;

    if (!sP2Active || sHidden || sPassenger || !P2Linked() || sFocusContext)
        return filter(); /* an enemy's focus player decides (EndEntityUpdate) */
    prev = sCurrent;
    for (i = 0; i < PORT_MAX_PLAYERS; i++) {
        Entity* t;
        SetCurrent(i);
        gEnemyTarget = NULL;
        t = filter();
        if (t != NULL) {
            s32 dx = self ? t->x.HALF.HI - self->x.HALF.HI : (i == prev ? 0 : 0x7fff);
            s32 dy = self ? t->y.HALF.HI - self->y.HALF.HI : 0;
            s32 d2 = dx * dx + dy * dy;
            if (d2 < bestD2) {
                bestD2 = d2;
                best = t;
            }
        }
    }
    SetCurrent(prev);
    gEnemyTarget = best;
    return best;
}

/* Player 2's tunic: its OBJ palette ids are the game's player palette ids
 * (normal 0x16, charms 0x17-0x19, hurt blink 0x1a-0x1b) + this offset; the
 * colours are the game's own palette with the green recoloured red. */
#define COOP_P2_PALETTE_OFFSET 0x400

unsigned int Port_Coop_PlayerPalette(unsigned int paletteId) {
    return sCurrent == 1 ? paletteId + COOP_P2_PALETTE_OFFSET : paletteId;
}

int Port_Coop_IsP2Palette(unsigned int paletteId) {
    return paletteId >= COOP_P2_PALETTE_OFFSET && paletteId < COOP_P2_PALETTE_OFFSET + 0x100;
}

unsigned int Port_Coop_P2PaletteBase(unsigned int paletteId) {
    return paletteId - COOP_P2_PALETTE_OFFSET;
}

/* Recolour one loaded 16-colour OBJ palette (GBA BGR555): green-dominant
 * colours (tunic, cap) swap their red and green channels. */
void Port_Coop_TintP2Palette(unsigned short* colors) {
    int i;
    for (i = 1; i < 16; i++) {
        u16 c = colors[i];
        u16 r = c & 0x1f, g = (c >> 5) & 0x1f, b = (c >> 10) & 0x1f;
        if (g > r + 2 && g > b + 2)
            colors[i] = (u16)(g | (r << 5) | (b << 10));
    }
}

/* Enemy target selection and grabs. */

/* Can an enemy go after player idx right now? */
static int Targetable(int idx) {
    const PlayerState* ps = &gPortPlayerStates[idx];
    if (idx == 1 && (!sP2Active || sHidden || sPassenger))
        return 0;
    return ps->killed == 0 &&
           !(ps->flags & (PL_DROWNING | PL_USE_PORTAL | PL_HIDDEN | PL_FALLING | PL_IN_HOLE | PL_CLIMBING));
}

static s32 Dist2(const Entity* a, const Entity* b) {
    s32 dx = a->x.HALF.HI - b->x.HALF.HI, dy = a->y.HALF.HI - b->y.HALF.HI;
    return dx * dx + dy * dy;
}

/* A bracelet reads its child hand's contact. The carriers inside the head
 * (VAATI_PROJECTILE) each grab independently of the pillar that spawned them.
 * Only split a grab from its parent's focus during contact and captivity. */
static const Entity* MazaalGrabber(const Entity* e) {
    if (e->kind == ENEMY) {
        if (e->id == MAZAAL_BRACELET && e->type < 2) {
            if (e->action >= 0x18 && e->action <= 0x1a)
                return e;
            if ((e->action == 0x12 || e->action == 0x13) && e->child && (e->child->contactFlags & CONTACT_NOW))
                return e->child;
        }
        if (e->id == VAATI_PROJECTILE && e->type == 0 &&
            (e->contactFlags == CONTACT_NOW || (e->action >= 5 && e->action <= 7)))
            return e;
    }
    return NULL;
}

/* Vaati aims the dark orb at the same player as his other attacks.
 * On impact the orb must follow the player it actually caught, even
 * after the other player moves closer. The circling eyes also deal
 * extra damage on body contact during this attack (VaatiBall action 6). */
static int VaatiPlayerHit(const Entity* e) {
    const int body = (e->contactFlags & (CONTACT_NOW | 0x3f)) == CONTACT_NOW;
    if (e->kind == PROJECTILE && e->id == V1_DARK_MAGIC_PROJECTILE) {
        if (e->contactFlags == (CONTACT_NOW | COL_SMALL_GUST))
            return 1;
        return !e->type && !e->type2 && (body || e->action == 2);
    }
    return e->kind == ENEMY && e->id == VAATI_BALL && e->action == 6 && body;
}

static int ContactPlayer(const Entity* e) {
    if (e->contactFlags & CONTACT_NOW) {
        if (e->contactedEntity == P2)
            return 1;
        if (e->contactedEntity == &gPortPlayerEntities[0].base)
            return 0;
    }
    return -1;
}

/* Keep the victim until release. A new body contact selects the victim
 * for hands and Like Likes. Big Octorok swallows its current target. */
static int GrabFocus(const Entity* e, int focus) {
    int holding;
    if (VaatiPlayerHit(e)) {
        if (e->kind == PROJECTILE) {
            if (e->action == 2)
                return focus <= 1 ? focus : 0; /* P2 joined during a solo capture */
            /* The protective magic reads the pulling player's jar charge
             * and position each frame, independently of Vaati's target. */
            if (e->contactFlags == (CONTACT_NOW | COL_SMALL_GUST))
                return Port_Coop_IsPlayer2Entity(e->contactedEntity);
        }
        return ContactPlayer(e);
    }
    if (e->kind != ENEMY)
        return -1;
    switch (e->id) {
        case GHINI:
            /* Grabbing starts on body contact. Even a partner's rescue
             * hit must release the original victim (Ghini_OnCollision). */
            if (e->action == 8 || e->action == 9)
                return focus <= 1 ? focus : 0;
            return e->hitType == 0x25 ? ContactPlayer(e) : -1;
        case LIKE_LIKE:
            holding = e->action == 7;
            break;
        case RUPEE_LIKE:
            holding = e->action == 4;
            break;
        case WALL_MASTER:
            holding = e->action == 5 || e->action == 6;
            break;
        case WALL_MASTER_2:
            holding = e->action == 3 || e->action == 4;
            break;
        case MAZAAL_BRACELET:
        case VAATI_PROJECTILE: {
            const Entity* hand = MazaalGrabber(e);
            if (!hand)
                return -1;
            holding = e->id == MAZAAL_BRACELET ? e->action >= 0x18 : e->action >= 5 && e->action <= 7;
            if (holding)
                return focus <= 1 ? focus : 0; /* P2 joined during a solo capture */
            e = hand;
            break;
        }
        case OCTOROK_BOSS: {
            const OctorokBossEntity* boss = (const OctorokBossEntity*)e;
            /* The tail's fire object switches the boss to BURNING before
             * its first burning tick releases the player in its mouth. */
            const int vacuum = e->action == ACTION1 && e->subAction == ACTION1_ATTACK;
            const int interrupted = e->action == BURNING && e->subAction == 0;
            if (focus <= 1 && e->type == WHOLE && (vacuum || interrupted) &&
                boss->currentAttack == ATTACK_VACUUM && boss->unk_80 != 0)
                return focus;
            return -1;
        }
        default:
            return -1;
    }
    if (holding && focus <= 1)
        return focus;
    return ContactPlayer(e);
}

/* Which player this enemy deals with: sticky while it holds that player
 * (captured / swallowed / beetles on it), otherwise the nearer one — with a
 * margin so it doesn't flip-flop between two Links at similar range. */
static int ChooseFocus(const Entity* e, unsigned char* focus) {
    int cur = *focus;
    const int victim = GrabFocus(e, cur);
    if (victim >= 0) {
        cur = victim;
    } else if (cur > 1 || !Targetable(cur)) {
        cur = Targetable(0) ? 0 : (Targetable(1) ? 1 : 0);
    } else {
        const PlayerState* ps = &gPortPlayerStates[cur];
        const int held = (ps->flags & (PL_CAPTURED | PL_MOLDWORM_CAPTURED)) || ps->attachedBeetleCount != 0;
        const int other = 1 - cur;
        if (!held && Targetable(other) &&
            Dist2(e, &gPortPlayerEntities[other].base) + 24 * 24 < Dist2(e, &gPortPlayerEntities[cur].base))
            cur = other;
    }
    *focus = (unsigned char)cur;
    return cur;
}

/* Bosses whose fight moves the player itself (standing on Gleerok's
 * body, riding Gyorg) keep those mechanics on player 1; their aiming still
 * picks the nearer Link through the target filters (PickEnemyTarget). */
static int FocusExcluded(const Entity* e) {
    switch (e->id) {
        case GLEEROK:
        case GYORG_FEMALE:
        case GYORG_MALE:
        case GYORG_CHILD:
        case GYORG_FEMALE_EYE:
        case GYORG_MALE_EYE:
        case GYORG_FEMALE_MOUTH:
            return 1;
        default:
            return 0;
    }
}

/* The entity whose focus an enemy part shares: a boss's hands, head,
 * segments and shots follow the same Link as its body (parent chain). */
static const Entity* FocusRoot(const Entity* e) {
    int depth;
    for (depth = 0; depth < 8 && e->parent != NULL && e->parent != e; depth++) {
        const GenericEntity* g = (const GenericEntity*)e->parent;
        if (MazaalGrabber(e) || VaatiPlayerHit(e))
            break;
        if (g < &gEntities[0] || g >= &gEntities[MAX_ENTITIES] || (e->parent->kind != ENEMY))
            break;
        e = e->parent;
    }
    return e;
}

/* Enemies (bosses included) and enemy projectiles follow their focus player. */
static int FocusManaged(const Entity* e) {
    const Entity* root;
    if (e->kind != ENEMY && e->kind != PROJECTILE)
        return 0;
    if (e->kind == ENEMY) {
        /* Scripted exits are owned by P1 even if the boss targets P2.
         * Check the actual trigger before following the parent chain. */
        if ((e->id == MAZAAL_MACRO && e->type == 2) || /* defeat script */
            (e->id == MAZAAL_HEAD && e->type == 4) ||  /* mouth */
            (e->id == VAATI_PROJECTILE && e->type == 0 && e->type2 == 1) || /* Mazaal phase change */
            (e->id == VAATI_ARM && e->type == 0 && e->action == 7 && e->subAction == 3) || /* exposed arm */
            (e->id == ARMOS && e->type2 != 0 && e->action == 1 && (gPortPlayerStates[0].flags & PL_MINISH)))
            return 0;
    }
    root = FocusRoot(e);
    return root->kind == ENEMY ? !FocusExcluded(root) : e->kind == PROJECTILE;
}

/* Shared camera. */

/* Scroll1's follow point: the middle of the two Links while both play
 * freely; otherwise (player 2 away or put away, a cutscene, a scripted
 * camera target) the game's own target. Display only — no game logic reads
 * it, so different screens may frame differently. */
void Port_Coop_CameraFocus(const Entity* target, s32* x, s32* y) {
    const Entity* p1 = &gPortPlayerEntities[0].base;
    if (!sP2Active || sHidden || target != p1 || !P2Linked())
        return;
    if (gPortPlayerStates[0].controlMode != CONTROL_ENABLED)
        return;
    *x = (p1->x.HALF.HI + P2->x.HALF.HI) / 2;
    *y = (p1->y.HALF.HI + P2->y.HALF.HI) / 2;
}

/* ---- lifecycle -------------------------------------------------------- */

static int P2Linked(void) {
    LinkedList* list = &gEntityLists[1];
    Entity* e = list->first;
    int steps = 0;
    while (e != NULL && e != (Entity*)list && steps++ < 64) {
        if (e == P2)
            return 1;
        e = e->next;
    }
    return 0;
}

static void UnlinkP2(void) {
    Entity* e = P2;
    if (P2Linked()) {
        e->prev->next = e->next;
        e->next->prev = e->prev;
        gEntCount--;
    }
    e->prev = NULL;
    e->next = NULL;
}

/* Is (x, y) — world pixels — walkable on layer for a standing Link? */
static int Walkable(int x, int y, unsigned layer) {
    int tx = (x - (int)gRoomControls.origin_x) >> 4;
    int ty = (y - (int)gRoomControls.origin_y) >> 4;
    if (tx < 0 || ty < 0 || tx >= gRoomControls.width / 16 || ty >= gRoomControls.height / 16)
        return 0;
    return GetCollisionDataAtTilePos((u32)((tx & 0x3f) | ((ty & 0x3f) << 6)), layer ? layer : 1) == 0;
}

/* Release the partner's items at their original position, before a ride
 * or portal suspends their updates. Keep the lantern as on a room scroll. */
static void ReleaseP2Items(void) {
    const int prev = Port_Coop_PushPlayer(1);
    DeleteClones();
    ResetActiveItems();
    PlayerDropHeldObject();
    gPlayerState.chargeState = (ChargeState){ 0 };
    gCarriedEntity = (CarriedEntity){ 0 };
    Port_Coop_PopPlayer(prev);
}

/* P1 can start a scroll while P2 carries an object. Drop references
 * before the old room's items are deleted and their slots reused. */
void Port_Coop_BeforeRoomRecycle(void) {
    if (sP2Active && P2Linked())
        ReleaseP2Items();
}

/* Where player 2 appears: one tile beside player 1 if walkable, else on top. */
static void SpotNextToP1(s16* x, s16* y) {
    static const s8 kOffsets[][2] = { { 16, 0 }, { -16, 0 }, { 0, 16 }, { 0, -16 } };
    const Entity* p1 = &gPortPlayerEntities[0].base;
    *x = p1->x.HALF.HI;
    *y = p1->y.HALF.HI;
    /* Once the Water Element activates the garden patrols, walkable
     * neighbours may be inside a guard's sight. At the ejection point
     * that immediately restarts the arrest before either player can move.
     * Use the game's landing spot for both players, including on retry. */
    if (gRoomControls.area == AREA_CASTLE_GARDEN && GetInventoryValue(ITEM_WATER_ELEMENT))
        return;
    for (unsigned i = 0; i < sizeof(kOffsets) / sizeof(kOffsets[0]); ++i) {
        int nx = p1->x.HALF.HI + kOffsets[i][0], ny = p1->y.HALF.HI + kOffsets[i][1];
        if (Walkable(nx, ny, p1->collisionLayer)) {
            *x = (s16)nx;
            *y = (s16)ny;
            return;
        }
    }
}

/* Free what player 2's last spawn took (VRAM slot, palettes, sprite parts,
 * hitbox) before spawning it again in the same area — what DeleteEntity
 * does, minus unlinking the list node, which UnlinkP2 handles. After an
 * area load those pools were reset and must not be touched. */
static void ReleaseP2(void) {
    Entity* e = P2;
    if (!P2Linked())
        return;
    UnloadGFXSlots(e);
    UnloadOBJPalette(e);
    UnloadOBJPalette2(e);
    sub_0805EC60(e);
    sub_08017744(e);
    UnloadHitbox(e);
}

static void SpawnP2As(int minish) {
    const Entity* p1 = &gPortPlayerEntities[0].base;
    PlayerRoomStatus saved = gRoomTransition.player_status;
    s16 x, y;

    /* Separate hearts: player 2's health is set before its spawn reads
     * gSave.stats.health (InitializePlayer -> entity health). */
    if (!gPortCoopState.healthInit) {
        const int slotHp = Port_CoopItems_SlotHealth();
        gPortCoopState.health[0] = gSave.stats.health;
        gPortCoopState.health[1] =
            (u8)(slotHp > 0 && slotHp <= gSave.stats.maxHealth ? slotHp : gSave.stats.maxHealth);
        gPortCoopState.healthInit = 1;
    }
    sP2Active = 1;
    gPortCoopState.p2RAction = R_ACTION_NONE;

    ReleaseP2();
    UnlinkP2();
    if (minish) {
        /* Minish paths are a tile wide: stand on player 1. */
        x = p1->x.HALF.HI;
        y = p1->y.HALF.HI;
    } else {
        SpotNextToP1(&x, &y);
    }
    gRoomTransition.player_status.spawn_type = minish ? PL_SPAWN_MINISH : PL_SPAWN_DEFAULT;
    gRoomTransition.player_status.start_pos_x = x;
    gRoomTransition.player_status.start_pos_y = y;
    gRoomTransition.player_status.start_anim = p1->animationState;
    gRoomTransition.player_status.layer = p1->collisionLayer;

    sP2Input = (Input){ 0 };
    EnterP2();
    InitializePlayer(); /* the game's own player spawn, against player 2's storage */
    sLeaveIsPlayer = 0;
    LeaveP2();
    /* InitializePlayer re-rooted the player hitbox list on player 2. */
    RegisterPlayerHitbox();
    gRoomTransition.player_status = saved;

    sP2Active = 1;
    sHidden = 0;
    /* A minish spawn only sets PL_MINISH on player 2's first update(s);
     * don't compare sizes until it has (no re-spawn loop). */
    sSpawnSettle = 30;
    fprintf(stderr, "[coop] player 2 %s at (%d,%d) area=0x%02x room=0x%02x\n",
            minish ? "spawned (minish)" : "spawned", (int)(x - gRoomControls.origin_x),
            (int)(y - gRoomControls.origin_y), (unsigned)gRoomControls.area, (unsigned)gRoomControls.room);
}

static void SpawnP2(void) {
    SpawnP2As((gPortPlayerStates[0].flags & PL_MINISH) != 0);
}

/* Player 1 changed rooms within the area: bring player 2 along. */
static void FollowP1(const char* reason) {
    Entity* p2 = P2;
    const Entity* p1 = &gPortPlayerEntities[0].base;
    s16 x, y;
    if (gPortPlayerStates[0].flags & PL_MINISH) {
        x = p1->x.HALF.HI; /* minish paths are a tile wide */
        y = p1->y.HALF.HI;
    } else {
        SpotNextToP1(&x, &y);
    }
    p2->x.HALF.HI = x;
    p2->y.HALF.HI = y;
    p2->z.WORD = 0;
    p2->collisionLayer = p1->collisionLayer;
    UpdateSpriteForCollisionLayer(p2);
    fprintf(stderr, "[coop] player 2 follows into area=0x%02x room=0x%02x reason=%s\n", (unsigned)gRoomControls.area,
            (unsigned)gRoomControls.room, reason);
}

/* The first-visit area-name banner (EnterRoomTextboxManager) is up. */
static int AreaBannerActive(void) {
    LinkedList* list = &gEntityLists[8];
    Entity* e = list->first;
    int steps = 0;
    while (e != NULL && e != (Entity*)list && steps++ < 64) {
        if (e->kind == MANAGER && e->id == ENTER_ROOM_TEXTBOX_MANAGER)
            return 1;
        e = e->next;
    }
    return 0;
}

/* A minigame run by player 1 is on: Anju's cucco roundup (its CUCCO_MINIGAME
 * object lives only while the timer runs), or Borlov's double-or-nothing
 * chest game (its chest controller, the PICOLYTE_BOTTLE npc with
 * script_CarlovChest, exists only in that game's room). Player 2 is put away
 * for it — the angry cuccos would chase it, and a chest it opened would be
 * player 1's pick. */
static int MinigameActive(void) {
    int i;
    for (i = 0; i < 9; i++) {
        LinkedList* list = &gEntityLists[i];
        Entity* e = list->first;
        int steps = 0;
        while (e != NULL && e != (Entity*)list && steps++ < 96) {
            if ((e->kind == OBJECT && e->id == CUCCO_MINIGAME) || (e->kind == NPC && e->id == PICOLYTE_BOTTLE))
                return 1;
            e = e->next;
        }
    }
    return 0;
}

static int GameplayLive(void) {
    const Entity* p1 = &gPortPlayerEntities[0].base;
    return gMain.task == TASK_GAME && gMain.state == GAMETASK_MAIN &&
           (gMain.substate == GAMEMAIN_UPDATE || gMain.substate == GAMEMAIN_BARRELUPDATE) &&
           gRoomControls.camera_target != NULL && gSave.stats.health != 0 && p1->kind == PLAYER;
}

/* Called only after the current file has entered gameplay at least
 * once. An area load briefly passes through GameTask_Init between
 * the outgoing animation and the new room. Ignore unrelated menus. */
static bool JoinTransition(void) {
    if (gMain.task != TASK_GAME)
        return false;
    if (gMain.state != GAMETASK_MAIN)
        return gMain.state == GAMETASK_INIT && gMain.substate == GAMEMAIN_INITROOM;
    switch (gMain.substate) {
        case GAMEMAIN_CHANGEROOM:
        case GAMEMAIN_CHANGEAREA:
        case GAMEMAIN_INITROOM:
        case GAMEMAIN_MINISHPORTAL:
            return true;
        case GAMEMAIN_UPDATE:
            /* PortalActivateInit clears the camera target during shrinking. */
            return gPortPlayerEntities[0].base.action == PLAYER_USEPORTAL;
        case GAMEMAIN_SUBTASK:
            return gUI.lastState == SUBTASK_PORTALCUTSCENE;
        default:
            return false;
    }
}

void Port_Coop_FrameTick(void) {
    Port_CoopItems_FrameTick(); /* player 2's pause menu opening / closing */
    MenuP2Tick();               /* the kinstone menu of a fusion player 2 started */
    /* Player 2's gInput for this frame. */
    sP2Input.heldKeys = sP2Held;
    sP2Input.newKeys = (u16)(sP2Held & ~sP2PrevHeld);

    if (!GameplayLive()) {
        /* A tap during a scroll or portal can end before the new room
         * accepts players. Keep the join only, never replay the button. */
        if (!sP2Active && sSessionChecked && JoinTransition()) {
            if (sP2Input.newKeys && Port_Config_CoopP2JoinEnabled())
                sJoinAfterTransition = true;
        } else {
            sJoinAfterTransition = false;
        }
        /* Both Game Over and the credits offer to save this party.
         * Retain its gear and hearts until the title or file selection.
         * Continue without saving also needs to keep a late joiner. */
        if (gMain.task == TASK_GAMEOVER || gMain.task == TASK_STAFFROLL) {
            /* A transition can freeze P2 before its own KO begins.
             * Resolve it once. Zero would refill all hearts on reload. */
            if (SeparateHearts() && gPortCoopState.healthInit && !gPortCoopState.health[1])
                gPortCoopState.health[1] = P2RespawnHealth();
            sP2KnockOut = 0;
            gPortCoopState.koTimer = 0;
        } else if (gMain.task != TASK_GAME) {
            sP2KnockOut = 0;
            sP2Active = 0; /* back at the title / file select */
            gPortCoopState.healthInit = 0;
            gPortCoopState.koTimer = 0;
            sSessionChecked = 0;
            sLastArea = sLastRoom = 0xff;
        }
        return;
    }

    const bool joinFromInput = sJoinAfterTransition || sP2Held != 0;
    sJoinAfterTransition = false;
    if (!sP2Active) {
        const bool allowJoin = Port_Config_CoopP2JoinEnabled();
        bool restorePartner = false;
        if (!sSessionChecked) {
            /* A file was loaded: player 2 was along when it was saved. */
            sSessionChecked = 1;
            if (allowJoin && Port_CoopItems_SlotJoined())
                restorePartner = true;
        }
        if (allowJoin && (restorePartner || joinFromInput)) {
            SpawnP2();
            sLastArea = gRoomControls.area;
            sLastRoom = gRoomControls.room;
        }
        return;
    }

    MirrorInteractions();

    /* Separate hearts: player 2 at zero hearts is knocked out — no game
     * over (that is player 1's) — and is back beside player 1 after 3 s with
     * half its hearts. Its death sequence is cut off here, before it can
     * end the game. */
    if (SeparateHearts() && gPortCoopState.healthInit) {
        Entity* p2 = P2;
        if (gPortCoopState.koTimer > 0) {
            /* A room change can remove P2 from the lists. Leave it unlinked
             * until the timer expires, then spawn once in the current room. */
            if (--gPortCoopState.koTimer != 0)
                return;
            gPortCoopState.health[1] = P2RespawnHealth();
            sP2Rescue = 1;
        }
        /* Player 2's own death sequence plays first (a fairy in a bottle
         * revives it, as for player 1); with no fairy its game-over request
         * is cancelled (LeaveP2) and it is knocked out here. */
        if (sP2KnockOut) {
            sP2KnockOut = 0;
            gPortCoopState.koTimer = 180;
            sHidden = 1;
            sHiddenDraw = 1;
            p2->spriteSettings.draw = 0;
            COLLISION_OFF(p2);
            /* Its death started a player event (world freeze): end it unless
             * player 1 is in one of its own. */
            p2->updatePriority = PRIO_PLAYER;
            if (gPriorityHandler.event_priority == PRIO_PLAYER_EVENT &&
                gPortPlayerEntities[0].base.updatePriority < PRIO_PLAYER_EVENT)
                gPriorityHandler.event_priority = PRIO_MIN;
            fprintf(stderr, "[coop] player 2 knocked out\n");
            return;
        }
    }

    if (!P2Linked() || sP2Rescue) {
        sP2Rescue = 0;
        SpawnP2();
    } else if (gRoomControls.area != sLastArea || gRoomControls.room != sLastRoom) {
        FollowP1("room");
        /* sub_0807FEC8 resets only P1 at the end of a scroll. P2's old
         * path is relative to the previous room, and a lily pad there
         * may already have been recycled. A fall before the first safe
         * step must use the destination and its collision layer. */
        PlayerState* partner = &gPortPlayerStates[1];
        memset(partner->path_memory, 0xff, sizeof(partner->path_memory));
        partner->startPosX = P2->x.HALF.HI;
        partner->startPosY = P2->y.HALF.HI;
        partner->flags &= ~(PL_FLAGS2 | PL_FLAGS10000);
        partner->lilypad = NULL;
    }
    sLastArea = gRoomControls.area;
    sLastRoom = gRoomControls.room;

    {
        /* Player 1 rides a minecart or glides off a whirlwind (Roc's cape):
         * player 2 rides along as a passenger, and gets off where player 1
         * does. */
        const PlayerState* p1s = &gPortPlayerStates[0];
        /* (PL_FLAGS2: standing on a carrier that moves player 1 — large
         * lilypads, Cloud Tops clouds, Enemy64; the Deepwood rolling barrel
         * turns player 1 inside it: player 2 rides along there too.) */
        /* Preserve the passenger for the frame between leaving a pad and
         * a possible fall into water. The game keeps PL_FLAGS10000 set
         * throughout drowning until P1 returns to the pad. */
        /* The whirlwind hands P1 to a scripted cape jump over open air.
         * Release the passenger on the small Gyorg, not at the room edge.
         * Once landed, later jumps belong to the individual player. */
        const int gyorgLanding = (p1s->flags & PL_GYORG_FIGHT) &&
                                 (gPortPlayerEntities[0].base.action == PLAYER_WARP ||
                                  (sPassenger && p1s->jump_status));
        const int ride = gyorgLanding || (p1s->flags & (PL_IN_MINECART | PL_PARACHUTE | PL_FLAGS2)) != 0 ||
                         /* The cart clears PL_IN_MINECART at takeoff, not at landing. */
                         (sPassenger && (p1s->flags & PL_ENTER_MINECART)) || PreviousLilyPad() != NULL ||
                         gPortPlayerEntities[0].base.action == PLAYER_PARACHUTE ||
                         gMain.substate == GAMEMAIN_BARRELUPDATE;
        if (ride && gPortCoopState.koTimer == 0) {
            if (sHidden) {
                /* Put away while boarding: back on screen as a passenger. */
                sHidden = 0;
                P2->spriteSettings.draw = sHiddenDraw ? sHiddenDraw : 1;
            }
            if (!sPassenger) {
                if (p1s->flags & PL_IN_MINECART)
                    ReleaseP2Items();
                COLLISION_OFF(P2);
                /* A partner already standing on a large lily pad no longer
                 * runs its own floor checks until the ride ends. */
                gPortPlayerStates[1].flags &= ~(PL_FLAGS2 | PL_FLAGS10000);
                gPortPlayerStates[1].lilypad = NULL;
                sPassenger = 1;
                fprintf(stderr, "[coop] player 2 rides along\n");
            }
            return;
        }
        if (sPassenger) {
            Entity* p2 = P2;
            sPassenger = 0;
            p2->z.WORD = 0;
            FollowP1("passenger");
            /* The floor is a moving enemy. It skipped P2's footing check
             * while P2 was a passenger on the previous frame. */
            if (p1s->flags & PL_GYORG_FIGHT)
                gPortPlayerStates[1].field_0x14 = p1s->field_0x14;
            COLLISION_ON(p2);
            return;
        }
    }

    {
        const Entity* p1 = &gPortPlayerEntities[0].base;
        const PlayerState* p1s = &gPortPlayerStates[0];
        Entity* p2 = P2;
        /* Player 1 is in a cutscene, dialogue, item get, portal, transition:
         * player 2 is put away (not updated, drawn or hit) until it ends. */
        /* (A plain dialogue is not on the list: both Links stay on screen,
         * frozen by the message box.) */
        /* Ladders, vines, holes and mushroom launches (PLAYER_08072C9C)
         * are individual moves. P2 can wait on either bank or above P1.
         * A furniture push requests one poll of input edge suppression.
         * Both players still move, and neither should be teleported. */
        const int pushing = p1s->controlMode == CONTROL_1 &&
                            (p1s->queued_action == PLAYER_PUSH || p1->action == PLAYER_PUSH);
        /* RespawnPlayer waits in PLAYER_080728AC while the camera catches
         * up. Hiding P2 during the fall or this wait interrupts a second
         * fall and teleports a safe partner when P1 lands. Real room
         * changes were handled above. Keep existing event hides intact. */
        const int recovering = !sHidden && !(p1s->flags & PL_PIT_IS_EXIT) &&
                               (p1->action == PLAYER_LAVA || p1->action == PLAYER_FALL ||
                                p1->action == PLAYER_DROWN || p1->action == PLAYER_080728AC);
        /* Ice, shocks and the Big Octorok spitting out its victim only
         * interrupt one player. Disabled controls and room events still
         * take precedence. */
        const int launched = p1->action == PLAYER_08072454;
        const int stunned = p1->action == PLAYER_FROZEN || p1->action == PLAYER_0807204C || launched;
        const int busy = (p1s->controlMode != CONTROL_ENABLED && !pushing) ||
                         gPriorityHandler.event_priority != 0 || (p1s->flags & (PL_USE_PORTAL | PL_IN_MINECART)) ||
                         (p1->action != PLAYER_NORMAL && p1->action != PLAYER_MINISH && p1->action != PLAYER_ROLL &&
                          p1->action != PLAYER_JUMP && p1->action != PLAYER_PUSH && p1->action != PLAYER_PULL &&
                          p1->action != PLAYER_BOUNCE && p1->action != PLAYER_CLIMB && p1->action != PLAYER_08072C9C &&
                          p1->action != PLAYER_INHOLE && !recovering && !stunned) ||
                         MinigameActive();
        /* ...unless player 2 is the one taking part in the event (its update
         * priority raised for it): putting it away would leave the event
         * waiting on it forever. */
        const int p2InEvent = !sHidden && p2->updatePriority > PRIO_PLAYER &&
                              p2->updatePriority >= gPriorityHandler.event_priority;
        /* The area-name banner freezes the world (control off, top
         * priority) but isn't a cutscene: player 2 stays on screen, frozen
         * like player 1. */
        const int banner = !sHidden && AreaBannerActive();
        /* An item presentation already freezes the other player. Moving
         * a formation next to the chest afterwards can put its clones in
         * a wall, cancelling a solved puzzle as soon as play resumes. */
        const int keepFormation = !sHidden && gPriorityHandler.event_priority == PRIO_PLAYER_EVENT &&
                                  (gPortPlayerStates[1].flags & PL_CLONING) && p1->action == PLAYER_NORMAL &&
                                  p1s->controlMode == CONTROL_ENABLED && FindEntityByID(OBJECT, LINK_ANIMATION, 6);
        if (busy && !p2InEvent && !banner && !keepFormation) {
            if (!sHidden) {
                if (p1s->flags & PL_USE_PORTAL)
                    ReleaseP2Items();
                sHidden = 1;
                sHiddenDraw = p2->spriteSettings.draw;
                p2->spriteSettings.draw = 0;
                COLLISION_OFF(p2);
            }
            return;
        }
        if (sHidden) {
            /* The Ezlo cutscene clears PL_NO_CAP on P1 only. A partner
             * already in the room skips InitializePlayer, so update the
             * costume on return without replaying the story event. */
            if (!busy && p1->action == PLAYER_NORMAL && !(p1s->flags & PL_NO_CAP))
                gPortPlayerStates[1].flags &= ~PL_NO_CAP;
            sHidden = 0;
            if ((p1s->flags & PL_MINISH) != (gPortPlayerStates[1].flags & PL_MINISH)) {
                SpawnP2(); /* comes back at player 1's size */
            } else {
                FollowP1("event");
                p2->spriteSettings.draw = sHiddenDraw ? sHiddenDraw : 1;
                COLLISION_ON(p2);
            }
            return;
        }
        if (sSpawnSettle > 0) {
            sSpawnSettle--;
            return;
        }
        /* Minish: only together. Player 1 shrank or grew (portal, cap):
         * player 2 is spawned again on player 1 at the same size. */
        if ((p1s->flags & PL_MINISH) != (gPortPlayerStates[1].flags & PL_MINISH)) {
            SpawnP2();
            return;
        }
        if (busy)
            return; /* banner / player 2's own event: nothing else to do */
        /* Leash, player 1's side: walked off further than a screen away,
         * player 2 is brought along. */
        /* During a mushroom launch P1 can be high above a pit. Choose
         * a recovery tile only once the leader is back on the ground. */
        if (!recovering && !launched && p1->action != PLAYER_08072C9C &&
            Apart(p2->x.HALF.HI, p2->y.HALF.HI, LEASH_PULL_X, LEASH_PULL_Y) && !P2UsingMushroom())
            FollowP1("leash");
        /* Watchdog: player 2 stuck falling / in lava / drowning / waiting to
         * respawn for 5 s (a boss arena's lava, a pit with no ground) comes
         * back beside player 1. */
        {
            static int sStuck;
            const u8 a = p2->action;
            if (a == PLAYER_FALL || a == PLAYER_LAVA || a == PLAYER_DROWN || a == PLAYER_080728AC) {
                if (++sStuck > 300) {
                    sStuck = 0;
                    SpawnP2();
                }
            } else {
                sStuck = 0;
            }
        }
        /* Watchdog: player 2 left without control for 10 s while player 1
         * plays freely and no text is up — an enemy that grabbed it ran
         * player-1-only follow-up (a boss carrying it off, a capture whose
         * release went to player 1) — is respawned beside player 1. */
        {
            static int sLocked;
            if (gPortPlayerStates[1].controlMode != CONTROL_ENABLED && (gMessage.state & MESSAGE_ACTIVE) == 0) {
                if (++sLocked > 600) {
                    sLocked = 0;
                    fprintf(stderr, "[coop] player 2 without control for 10 s; respawned\n");
                    SpawnP2();
                }
            } else {
                sLocked = 0;
            }
        }
    }
}
