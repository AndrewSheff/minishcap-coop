/*
 * port_coop_quicksave.c — profile-scoped snapshots for local co-op.
 *
 * Snapshots a curated set of game-state regions into an in-memory slot
 * on save, restores them on load. Slots also get serialized to disk as
 * `state_coop_v<version>_<region>_<profile>[_seed_<hash>]_<slot>.bin`
 * next to the binary. Practice points live in RAM only.
 *
 * Slot layout:
 *   slot 0:    F5 quicksave / F6 quickload (legacy single-slot API)
 *   slot 1-4:  F1..F4 load,  Shift+F1..F4 save (numbered manual slots)
 *   slot 5-7:  auto-save ring (Port_CoopSnapshot_Auto cycles through these)
 *
 * File format (disk persistence):
 *   magic    "TMCS"                          (4 bytes)
 *   version  PORT_QUICKSAVE_VERSION          (u32 LE)
 *   total    sum of all region sizes         (u32 LE)
 *   saved_at timestamp                       (u64 LE)
 *   bases    saved native addresses          (NUM_REGIONS u64 LE)
 *   scope    profile, region and seed prefix (112 bytes, zero padded)
 *   checksum checksum of metadata + snapshot (u32 LE)
 *   data     concatenated region bytes       (in sRegions[] order)
 *
 * A failed load leaves the current snapshot and game untouched. This is
 * defensive against schema changes between builds; saves are best-effort,
 * not a contract.
 *
 * Coverage: emulated GBA memory (EWRAM/IWRAM/VRAM/IO), the save file,
 * the player + state, the room controls + transition, gMain, and the
 * entity pools, list heads, allocation counts and active item state.
 * This is not a complete serialization of every host global or heap asset;
 * HUD, OAM, graphics allocation and script/asset state are not fully covered.
 *
 * Caveats:
 *  - Snapshotting mid-frame is supported but the visible result is
 *    "next frame" — entity logic that ran this frame may have already
 *    written to OAM, which is not snapshotted.
 *  - Save-states are not the same as the game's in-engine save file
 *    (`tmc.sav`). The game's own save still goes through its file-select
 *    flow. Rewinding a scripted scene while controls are locked is
 *    refused because its script cursor lives outside the snapshot.
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include <SDL3/SDL.h>

#include "structures.h"
#include "save.h"
#include "main.h"
#include "backgroundAnimations.h"
#include "area.h"
#include "subtask.h"
#include "entity.h"
#include "port_entity_ctx.h"
#include "port_player_storage.h"
#include "playeritem.h"
#include "beanstalkSubtask.h"
#include "menu.h"
#include "pauseMenu.h"
#include "room.h"
#include "tileMap.h"
#include "port_gba_mem.h"
#include "port_runtime_config.h"
#include "port_coop.h"
#include "port_coop_snapshot.h"
#include "port_save.h"
#include "port_asset_loader.h"
#include "port_rom.h"
#include "rando/rando_save.h"
#include "region.h" /* REGION_IS_EU/JP — per-region savestate isolation (#21) */

#include "port_practice.h"

typedef struct {
    void* ptr;
    size_t size;
    const char* name;
    int hasPointers;
} StateRegion;

/* The room loader owns sprite buffers and static object hitboxes. Their
 * addresses cannot be reused after a restart. Keep animation cursors as
 * byte offsets as well as native pointers (for fast in-process rewinds). */
#define ACTOR_COUNT (PORT_MAX_PLAYERS + MAX_ENTITIES + MAX_AUX_PLAYER_ENTITIES)
typedef struct {
    u16 animOffset[ACTOR_COUNT];
    u8 area, room, live, paused;
} RoomBindings;
static RoomBindings sBindings;

static Entity* LiveActor(int i) {
    if (i < PORT_MAX_PLAYERS)
        return &gPortPlayerEntities[i].base;
    i -= PORT_MAX_PLAYERS;
    return i < MAX_ENTITIES ? &gEntities[i].base : &gAuxPlayerEntities[i - MAX_ENTITIES].base;
}

/* Sword, bottle and lantern can allocate a mutable hitbox. The allocator
 * lives outside the snapshot, so even RAM could rewind into a freed block. */
static int HasMutableItemHitbox(void) {
    for (int i = PORT_MAX_PLAYERS; i < ACTOR_COUNT; ++i) {
        const Entity* actor = LiveActor(i);
        if (actor->next && actor->kind == PLAYER_ITEM &&
            (uintptr_t)actor->hitbox - (uintptr_t)gzHeap < sizeof(gzHeap))
            return 1;
    }
    return 0;
}

static const RoomControls* ActiveRoom(void) {
    if (gMain.task == TASK_GAME && gMain.state == GAMETASK_MAIN && gMain.substate == GAMEMAIN_SUBTASK &&
        gUI.lastState == SUBTASK_PAUSEMENU && gUI.nextToLoad >= 1 && gUI.nextToLoad <= 3)
        return &gUI.roomControls;
    return &gRoomControls;
}

static const u8* AnimationBase(const Entity* actor) {
    if ((u16)actor->spriteIndex >= 512 || actor->animIndex == 0xff)
        return NULL;
    return Port_GetSpriteAnimationData((u16)actor->spriteIndex, actor->animIndex);
}

static void CaptureBindings(void) {
    const RoomControls* room = ActiveRoom();
    sBindings.area = room->area;
    sBindings.room = room->room;
    sBindings.paused = room == &gUI.roomControls;
    sBindings.live = gMain.task == TASK_GAME && gPortPlayerEntities[0].base.next != NULL;
    for (int i = 0; i < ACTOR_COUNT; ++i) {
        const Entity* actor = LiveActor(i);
        sBindings.animOffset[i] = 0xffff;
        if ((!actor->next && i >= PORT_MAX_PLAYERS) || actor->kind == MANAGER || !actor->animPtr)
            continue;
        const u8* start = AnimationBase(actor);
        uintptr_t offset = (uintptr_t)actor->animPtr - (uintptr_t)start;
        if (start && offset < 0xffff)
            sBindings.animOffset[i] = (u16)offset;
    }
}

/* List of regions captured by a save-state. The order doesn't matter for
 * save, but for restore the order must stay consistent with what was on
 * disk — which is why the disk format records the total size and we
 * reject files that don't match the current region layout. */
static StateRegion sRegions[] = {
    { gEwram, 0x40000, "gEwram" },
    { gIwram, 0x8000, "gIwram" },
    { gVram, 0x18000, "gVram" },
    { gIoMem, 0x400, "gIoMem" },
    { &gSave, sizeof(gSave), "gSave" },
    { gPortPlayerEntities, sizeof(gPortPlayerEntities), "gPlayerEntity", 1 },
    { gPortPlayerStates, sizeof(gPortPlayerStates), "gPlayerState", 1 },
    { &gMain, sizeof(gMain), "gMain" },
    { &gRoomControls, sizeof(gRoomControls), "gRoomControls", 1 },
    { &gRoomTransition, sizeof(gRoomTransition), "gRoomTransition", 1 },
    { gEntities, sizeof(gEntities), "gEntities", 1 },
    { &gRand, sizeof(gRand), "gRand" },
    { &gPracticeFrame, sizeof(gPracticeFrame), "gPracticeFrame" },
    { gEntityLists, sizeof(gEntityLists), "gEntityLists", 1 },
    { gEntityListsBackup, sizeof(gEntityListsBackup), "gEntityListsBackup", 1 },
    { gAuxPlayerEntities, sizeof(gAuxPlayerEntities), "gAuxPlayerEntities", 1 },
    { gPortCarriedEntities, sizeof(gPortCarriedEntities), "gCarriedEntity", 1 },
    { &gEntCount, sizeof(gEntCount), "gEntCount" },
    { &gManagerCount, sizeof(gManagerCount), "gManagerCount" },
    { gPortActiveItems, sizeof(gPortActiveItems), "gActiveItems", 1 },
    { gPortPlayerClones, sizeof(gPortPlayerClones), "gPlayerClones", 1 },
    { gPortPossibleInteractions, sizeof(gPortPossibleInteractions), "gPossibleInteraction", 1 },
    { &gUpdateContext, sizeof(gUpdateContext), "gUpdateContext", 1 },
    { &gPortCoopState, sizeof(gPortCoopState), "coop", 0 },
    { &gPortCoopItems, sizeof(gPortCoopItems), "coopItems", 0 },
    /* Only the control fields before the first asset pointer. The pause
     * menu rebuilds its own graphics and pointer-based navigation table. */
    { &gUI, offsetof(UI, currentRoomProperties), "uiControl", 0 },
    { &gUI.roomControls, sizeof(gUI.roomControls), "uiRoomControls", 1 },
    { &gPauseMenuOptions, sizeof(gPauseMenuOptions), "pauseOptions", 0 },
    { &sBindings, sizeof(sBindings), "roomBindings", 0 },
    /* v13 appends pointer-free tile state. A v12 file ends above.
     * Keep each layer's native bgSettings pointer owned by the room.
     * Restoring only VRAM leaves cut bushes solid and the next redraw
     * replaces the saved image with the current room's uncut tiles. */
    { (u8*)&gMapBottom + offsetof(MapLayer, mapData), sizeof(MapLayer) - offsetof(MapLayer, mapData), "gMapBottom" },
    { (u8*)&gMapTop + offsetof(MapLayer, mapData), sizeof(MapLayer) - offsetof(MapLayer, mapData), "gMapTop" },
    { gMapDataBottomSpecial, sizeof(gMapDataBottomSpecial), "gMapDataBottomSpecial" },
    { gMapDataTopSpecial, sizeof(gMapDataTopSpecial), "gMapDataTopSpecial" },
    { gRoomVars.flags, sizeof(gRoomVars.flags), "roomFlags" },
    { &gRoomVars.tileEntityCount, sizeof(gRoomVars.tileEntityCount), "tileEntityCount" },
    { gTilesForSpecialTiles, sizeof(gTilesForSpecialTiles), "gTilesForSpecialTiles" },
    { &gUpdateVisibleTiles, sizeof(gUpdateVisibleTiles), "gUpdateVisibleTiles" },
};

#define NUM_REGIONS (sizeof(sRegions) / sizeof(sRegions[0]))
#define V12_REGIONS 29u
_Static_assert(NUM_REGIONS == V12_REGIONS + 8, "Check the slot layout and backward reader before changing regions");
#define NUM_SLOTS 8 /* 0..4 manual + 5..7 auto-save ring */
#define AUTO_SLOT_BASE 5
#define NUM_AUTO_SLOTS 3
#define MAGIC 0x53434D54u /* "TMCS" little-endian */
#define VERSION                                         \
    13u /* v2: header carries gEntities base address for \
        * cross-process pointer-fixup on restore.       \
        * v3: gRand added to region list so RNG         \
        * state round-trips (GBA had it in IWRAM).      \
        * v4: gPracticeFrame added so speedrun IGT      \
        * timer rewinds with state.                     \
        * v5: ROM region tag — USA state restored     \
        * into a JP session contaminates tmc_jp.sav     \
        * (#21); cross-region loads are refused.        \
        * v6: entity subclass layouts changed; older    \
        * snapshots are rejected.                       \
        * v7: entity bookkeeping and per-region bases   \
        * for relocating both nodes and list sentinels. \
        * v7 is also the first with gSave.flags at the  \
        * retail 0x25C; v6 may hold the old PC layout. \
        * v8: coop — every player's state is captured.  \
        * v9: coop state (player 2 joined / owners).    \
        * v10: coop state carries player 2's health.     \
        * v11: coop passenger mode.                      \
        * v12: co-op equipment, pause state, profile,   \
        * region and seed binding, snapshot checksum.   \
        * v13: both tile layers, collisions, tile maps. */

#define SCOPE_SIZE 112
#define SLOT_PATH_SIZE (SCOPE_SIZE + 16)
typedef struct {
    u8* snapshot; /* heap, NULL if slot empty */
    size_t bytes;
    int valid;
    int fromDisk;
    int v12; /* read-only fallback, no tile layers in the payload */
    int memoryOnly;
    u64 saved_at_unix;       /* clock_gettime CLOCK_REALTIME seconds */
    u64 saved_bases[NUM_REGIONS]; /* native addresses when captured */
    char scope[SCOPE_SIZE];
    /* UpdateBgAnimations advances native timers, uploads tiles to gVram
     * and may consume the gameplay RNG. Its frame pointers refer only to
     * static tables in backgroundAnimations.c. Keep them in RAM, outside
     * the file and its relocation table. */
    BgAnimation bgAnimations[MAX_BG_ANIMATIONS];
    /* The event gate is a native global, too. Its requester is an entity
     * pointer, so only idle gates can be reconstructed after a restart. */
    PriorityHandler priority;
    /* Managers share entity lists but live in a separate native pool.
     * Their links and room-specific pointers are valid in this process only. */
    PortManagerSlot managers[MAX_MANAGERS];
    /* A fight can replace the normal Ezlo hints with a temporary one.
     * Leaving the room reshuffles them with the gameplay RNG. Rewind
     * the hint state alongside the managers that set it. */
    struct_area_28 hints;
    /* Re-entering the same room can allocate different sprite tiles.
     * Keep the allocator and colors paired with the saved VRAM. A slot
     * has native asset pointers, so it must never enter the disk payload. */
    /* The HUD holds frame and tile pointers into native sprite tables.
     * Keep its animation phase with the matching VRAM, in this process only. */
    HUD hud;
    GfxSlotList gfx;
    Palette palettes[ARRAY_COUNT(gPaletteList)];
    u16 paletteBuffer[0x200];
} Slot;

static int sPendingDungeonFloor = -1;

int Port_QuickSave_TakeDungeonFloor(void) {
    int floor = sPendingDungeonFloor;
    sPendingDungeonFloor = -1;
    return floor;
}

static char sLoadError[144];
static char sSaveError[192];

const char* Port_CoopSnapshot_LastLoadError(void) {
    return sLoadError;
}

const char* Port_CoopSnapshot_LastSaveError(void) {
    return sSaveError;
}

static Slot sSlots[NUM_SLOTS];
static size_t RegionCount(const Slot* s) {
    return s->v12 ? V12_REGIONS : NUM_REGIONS;
}

static size_t TotalRegionBytes(size_t count) {
    size_t total = 0;
    for (size_t i = 0; i < count; i++) {
        total += sRegions[i].size;
    }
    return total;
}

/* Use the same key for the disk namespace, the file header and RAM caches.
 * The save module supplies a validated profile filename (up to 63 bytes).
 * Reject truncation rather than allowing two profiles to share a slot. */
static int VersionScope(char scope[SCOPE_SIZE], unsigned version) {
    const char* profile = Port_Save_GetActivePath();
    const char* region = REGION_IS_EU ? "eu" : REGION_IS_JP ? "jp" : "usa";
    const u64 seed = Port_RandoSave_ActiveBindingHash();
    char suffix[24] = {0};
    if (!profile || !*profile || strpbrk(profile, "/\\"))
        return 0;
    if (seed)
        snprintf(suffix, sizeof(suffix), "_seed_%016llx", (unsigned long long)seed);
    memset(scope, 0, SCOPE_SIZE);
    int n = snprintf(scope, SCOPE_SIZE, "state_coop_v%u_%s_%s%s", version, region, profile, suffix);
    return n > 0 && n < SCOPE_SIZE;
}

static int CurrentScope(char scope[SCOPE_SIZE]) {
    return VersionScope(scope, VERSION);
}

static int SlotMatchesScope(const Slot* s) {
    char scope[SCOPE_SIZE];
    return s->valid && VersionScope(scope, s->v12 ? 12 : VERSION) && memcmp(scope, s->scope, sizeof(scope)) == 0;
}

static int Snapshot_Capture(Slot* s) {
    char scope[SCOPE_SIZE];
    if (!CurrentScope(scope) || gRoomVars.tileEntityCount > MAX_SPECIAL_TILES)
        return 0;
    const size_t total = TotalRegionBytes(NUM_REGIONS);
    if (s->snapshot == NULL || s->bytes != total) {
        u8* resized = (u8*)realloc(s->snapshot, total);
        if (!resized) {
            fprintf(stderr, "[quicksave] alloc failed (%zu bytes)\n", total);
            return 0;
        }
        s->snapshot = resized;
        s->bytes = total;
    }
    s->v12 = 0;
    CaptureBindings();
    memcpy(s->bgAnimations, gBgAnimations, sizeof(gBgAnimations));
    memcpy(&s->priority, &gPriorityHandler, sizeof(gPriorityHandler));
    memcpy(s->managers, gUnk_02033290, sizeof(gUnk_02033290));
    s->hints = gArea.unk28;
    memcpy(&s->hud, &gHUD, sizeof(gHUD));
    s->gfx = gGFXSlots;
    memcpy(s->palettes, gPaletteList, sizeof(s->palettes));
    memcpy(s->paletteBuffer, gPaletteBuffer, sizeof(s->paletteBuffer));
    s->fromDisk = 0;
    s->memoryOnly = 0;
    u8* dst = s->snapshot;
    for (size_t i = 0; i < NUM_REGIONS; i++) {
        memcpy(dst, sRegions[i].ptr, sRegions[i].size);
        dst += sRegions[i].size;
        s->saved_bases[i] = (u64)(uintptr_t)sRegions[i].ptr;
    }
    s->valid = 1;
    memcpy(s->scope, scope, sizeof(scope));
    s->saved_at_unix = (u64)time(NULL);
    return 1;
}

static inline int Snapshot_MatchesCurrent(const Slot* s, const char** region, size_t* offset, u8* expected, u8* actual) {
    const u8* src;
    size_t i;

    if (!s->valid || s->snapshot == NULL || s->bytes != TotalRegionBytes(RegionCount(s))) {
        *region = "snapshot";
        *offset = 0;
        *expected = 0;
        *actual = 0;
        return 0;
    }

    src = s->snapshot;
    for (i = 0; i < RegionCount(s); i++) {
        const u8* current = (const u8*)sRegions[i].ptr;
        size_t j;

        if (memcmp(src, current, sRegions[i].size) == 0) {
            src += sRegions[i].size;
            continue;
        }
        for (j = 0; j < sRegions[i].size && src[j] == current[j]; j++) {}
        *region = sRegions[i].name;
        *offset = j;
        *expected = src[j];
        *actual = current[j];
        return 0;
    }
    if (!s->fromDisk) {
        const struct {
            const char* name;
            const void* saved;
            const void* live;
            size_t size;
        } native[] = {
            { "gPriorityHandler", &s->priority, &gPriorityHandler, sizeof(gPriorityHandler) },
            { "gBgAnimations", s->bgAnimations, gBgAnimations, sizeof(gBgAnimations) },
            { "managers", s->managers, gUnk_02033290, sizeof(gUnk_02033290) },
            { "areaHints", &s->hints, &gArea.unk28, sizeof(gArea.unk28) },
            { "gHUD", &s->hud, &gHUD, sizeof(s->hud) },
            { "gGFXSlots", &s->gfx, &gGFXSlots, sizeof(s->gfx) },
            { "gPaletteList", s->palettes, gPaletteList, sizeof(s->palettes) },
            { "gPaletteBuffer", s->paletteBuffer, gPaletteBuffer, sizeof(s->paletteBuffer) },
        };
        for (i = 0; i < ARRAY_COUNT(native); i++) {
            const u8* current = native[i].live;
            src = native[i].saved;
            for (size_t j = 0; j < native[i].size; j++) {
                if (src[j] != current[j]) {
                    *region = native[i].name;
                    *offset = j;
                    *expected = src[j];
                    *actual = current[j];
                    return 0;
                }
            }
        }
    }
    return 1;
}

/* Relocate references between captured native regions, including list heads,
 * sentinels, the player and auxiliary entities. As in the old entity-only
 * fixup, aligned words in pointer-bearing structs are matched by address
 * range; raw emulated memory and integer-only globals are never scanned.
 * This does not serialize arbitrary heap allocations or asset pointers. */
static void FixupEntityPointers(const Slot* s) {
    for (size_t i = 0; i < RegionCount(s); ++i) {
        if (!sRegions[i].hasPointers)
            continue;
        u8* bytes = sRegions[i].ptr;
        for (size_t offset = 0; offset + sizeof(uintptr_t) <= sRegions[i].size; offset += sizeof(uintptr_t)) {
            uintptr_t value;
            memcpy(&value, bytes + offset, sizeof(value));
            for (size_t target = 0; target < RegionCount(s); ++target) {
                u64 base = s->saved_bases[target];
                if (base != 0 && value >= base && value - base < sRegions[target].size) {
                    value = (uintptr_t)sRegions[target].ptr + (uintptr_t)(value - base);
                    memcpy(bytes + offset, &value, sizeof(value));
                    break;
                }
            }
        }
    }
}

static int PauseMenuActive(void) {
    return gMain.task == TASK_GAME && gMain.state == GAMETASK_MAIN && gMain.substate == GAMEMAIN_SUBTASK &&
           gUI.lastState == SUBTASK_PAUSEMENU;
}

static const u8* StoredRegion(const Slot* s, const void* ptr) {
    const u8* cursor = s->snapshot;
    for (size_t i = 0; i < RegionCount(s); ++i) {
        if (sRegions[i].ptr == ptr)
            return cursor;
        cursor += sRegions[i].size;
    }
    return NULL;
}

static int SavedEntityRef(const Slot* s, const void* ptr) {
    if (!ptr)
        return 1;
    for (size_t i = 0; i < RegionCount(s); ++i) {
        u64 base = s->saved_bases[i];
        if (base && (uintptr_t)ptr >= base && (uintptr_t)ptr - base < sRegions[i].size)
            return 1;
    }
    return 0;
}

typedef struct {
    Hitbox* hitbox;
    const u8* anim;
    int active;
} ActorBinding;

/* A room's graphics, manager pool and script storage are owned by the
 * running game. A title screen or a half-loaded room cannot supply them. */
static int RoomReady(void) {
    return gMain.task == TASK_GAME && gMain.state == GAMETASK_MAIN && gPortPlayerEntities[0].base.next &&
           !gRoomTransition.transitioningOut &&
           (gMain.substate == GAMEMAIN_UPDATE || gMain.substate == GAMEMAIN_BARRELUPDATE ||
            (PauseMenuActive() && gUI.nextToLoad == 2 && !gUI.state));
}

/* The engine runs story scripts outside the snapshot regions. Rewinding
 * a locked player without the script cursor can strand the whole party.
 * A settled pause menu has its own restore path and is safe here. */
static int StoryControlsLocked(void) {
    return gMain.task == TASK_GAME && gPortPlayerEntities[0].base.next && !PauseMenuActive() &&
           gPortPlayerStates[0].controlMode == CONTROL_DISABLED;
}

/* P2 can talk to an NPC or open a chest while P1 still has control.
 * The shared message and its text cursor live outside the snapshot. */
static int CoopDialogueActive(void) {
    return gMain.task == TASK_GAME && !PauseMenuActive() && Port_Coop_TextBoxShared();
}

static int CheckLiveRoom(const RoomBindings* saved) {
    if (!saved->live)
        return 1;
    const RoomControls* room = ActiveRoom();
    if (!RoomReady() || room->area != saved->area || room->room != saved->room) {
        snprintf(sLoadError, sizeof(sLoadError), "Load the save in area %02X, room %02X first. Current game unchanged.",
                 saved->area, saved->room);
        return 0;
    }
    if (!saved->paused && PauseMenuActive()) {
        snprintf(sLoadError, sizeof(sLoadError), "Close the pause menu before loading this gameplay snapshot.");
        return 0;
    }
    return 1;
}

/* Return the same reason on save preflight and on disk load. No address
 * taken from a saved process is dereferenced. */
static const char* CheckPlayerBindings(const Slot* s) {
    for (int i = 0; i < PORT_MAX_PLAYERS; ++i) {
        PlayerEntity player;
        PlayerState state;
        PossibleInteraction interaction;
        CarriedEntity carried;
        ItemBehavior items[MAX_ACTIVE_ITEMS];
        Entity* clones[3];
        memcpy(&player, StoredRegion(s, gPortPlayerEntities) + i * sizeof(player), sizeof(player));
        memcpy(&state, StoredRegion(s, gPortPlayerStates) + i * sizeof(state), sizeof(state));
        memcpy(&interaction, StoredRegion(s, gPortPossibleInteractions) + i * sizeof(interaction), sizeof(interaction));
        memcpy(&carried, StoredRegion(s, gPortCarriedEntities) + i * sizeof(carried), sizeof(carried));
        memcpy(items, StoredRegion(s, gPortActiveItems) + i * sizeof(items), sizeof(items));
        memcpy(clones, StoredRegion(s, gPortPlayerClones) + i * sizeof(clones), sizeof(clones));
        if (!i && player.base.action == PLAYER_MINISHDIE)
            return "The player is down.";
        if (state.playerInput.playerMacro)
            return "A scripted player action is active.";
        if (!SavedEntityRef(s, player.carriedEntity) || !SavedEntityRef(s, player.pulledJarEntity) ||
            !SavedEntityRef(s, state.item) || !SavedEntityRef(s, state.lilypad) ||
            !SavedEntityRef(s, carried.unk_8) || carried.count > sizeof(carried.unk_c) / sizeof(carried.unk_c[0]))
            return "A player object cannot be restored.";
        for (size_t j = 0; j < carried.count; ++j)
            if (!SavedEntityRef(s, carried.unk_c[j]))
                return "A carried object cannot be restored.";
        for (size_t j = 0; j < MAX_ACTIVE_ITEMS; ++j)
            if (!SavedEntityRef(s, items[j].field_0x18))
                return "An active item uses temporary data.";
        for (size_t j = 0; j < sizeof(clones) / sizeof(clones[0]); ++j)
            if (!SavedEntityRef(s, clones[j]))
                return "A player clone cannot be restored.";
        for (size_t j = 0; j < sizeof(interaction.candidates) / sizeof(interaction.candidates[0]); ++j) {
            const InteractableObject* item = &interaction.candidates[j];
            if (item->entity && (!SavedEntityRef(s, item->entity) || !SavedEntityRef(s, item->customHitbox)))
                return "A nearby interaction uses room-specific data.";
        }
    }
    return NULL;
}

/* The manager pool is not among the serialized regions. A list head
 * pointing there would refer to the old process after a restart. */
static int SavedListLinksValid(const Slot* s, const LinkedList* lists) {
    const u8* src = StoredRegion(s, lists);
    for (size_t i = 0; i < sizeof(gEntityLists) / sizeof(gEntityLists[0]); ++i) {
        LinkedList list;
        memcpy(&list, src + i * sizeof(list), sizeof(list));
        if (!SavedEntityRef(s, list.first) || !SavedEntityRef(s, list.last))
            return 0;
    }
    return 1;
}

static const char* BindRoomActors(const Slot* s, const RoomBindings* saved, ActorBinding bindings[ACTOR_COUNT],
                                  int forDisk) {
    if (forDisk) {
        const char* reason = CheckPlayerBindings(s);
        if (reason)
            return reason;
        if (!SavedListLinksValid(s, gEntityLists) ||
            (saved->paused && !SavedListLinksValid(s, gEntityListsBackup)))
            return "This room uses objects outside the snapshot.";
    }
    const u8* players = StoredRegion(s, gPortPlayerEntities);
    const u8* entities = StoredRegion(s, gEntities);
    const u8* aux = StoredRegion(s, gAuxPlayerEntities);
    for (int i = 0; i < ACTOR_COUNT; ++i) {
        Entity actor;
        int n = i - PORT_MAX_PLAYERS;
        const u8* bytes = n < 0 ? players + i * sizeof(PlayerEntity) :
                          n < MAX_ENTITIES ? entities + n * sizeof(GenericEntity) :
                          aux + (n - MAX_ENTITIES) * sizeof(GenericEntity);
        memcpy(&actor, bytes, sizeof(actor));
        if ((!actor.next && n >= 0) || actor.kind == MANAGER)
            continue;
        const Entity* live = LiveActor(i);
        const int sameActor = live->next && live->kind == actor.kind && live->id == actor.id &&
                              live->type == actor.type && live->type2 == actor.type2;
        if (!forDisk) {
            /* Same-process rewinds can retain a live script or heap, but
             * cannot put back a freed allocation or a replaced owner. */
            if (actor.myHeap && (!sameActor || live->myHeap != actor.myHeap))
                return "The object owning this temporary data is gone.";
            if (actor.flags & ENT_SCRIPTED) {
                if (!sameActor || !(live->flags & ENT_SCRIPTED))
                    return "The saved script is no longer active.";
                if (n >= 0) {
                    void* context;
                    memcpy(&context, bytes + offsetof(GenericEntity, scriptContext), sizeof(context));
                    if (context != ((const GenericEntity*)live)->scriptContext)
                        return "The saved script has been replaced.";
                }
            }
            continue;
        }
        if (actor.flags & ENT_SCRIPTED)
            return "A scripted object is active.";
        if (actor.myHeap)
            return "A room object uses temporary memory.";
        if (!SavedEntityRef(s, actor.next) || !SavedEntityRef(s, actor.prev) ||
            !SavedEntityRef(s, actor.parent) || !SavedEntityRef(s, actor.child) ||
            !SavedEntityRef(s, actor.contactedEntity))
            return "A room object uses an external reference.";
        bindings[i].active = 1;
        if (n >= 0 && actor.hitbox) {
            if (actor.kind == PLAYER_ITEM && actor.id == PLAYER_ITEM_BOW && actor.type == 1) {
                /* Arrows are transient. A freshly loaded room will have no
                 * matching actor, and a live arrow could face another way. */
                bindings[i].hitbox = Port_ArrowHitbox(actor.animationState);
                if (!bindings[i].hitbox || !actor.action || actor.action > 3)
                    return "This arrow cannot be restored.";
            } else {
                if (actor.kind == PLAYER_ITEM)
                    return "Finish using the item before saving to disk.";
                /* Only the corresponding live object can supply its hitbox. */
                if (!sameActor || !live->hitbox)
                    return "Room objects do not match.";
                bindings[i].hitbox = live->hitbox;
            }
        }
        if (actor.animPtr) {
            const u8* start = AnimationBase(&actor);
            u32 offset = saved->animOffset[i];
            uintptr_t delta = (uintptr_t)start - (uintptr_t)gRomData;
            if (!start || offset == 0xffff ||
                (!(gRomData && delta < gRomSize && offset + 4 <= gRomSize - delta) &&
                 !Port_IsLoadedAssetBytes(start, offset + 4)))
                return "This animation cannot be restored.";
            bindings[i].anim = start + offset;
        }
    }
    return NULL;
}

/* Neither a slot nor a practice point goes through file select. Marking
 * a resume here suppressed the hint shuffle on the next unrelated room
 * transition, changing enemy behavior even after an exact rewind. */
static int Snapshot_Restore(const Slot* s) {
    if (!SlotMatchesScope(s) || s->snapshot == NULL || s->bytes != TotalRegionBytes(RegionCount(s))) {
        return 0;
    }
    if (!s->v12) {
        u16 count;
        memcpy(&count, StoredRegion(s, &gRoomVars.tileEntityCount), sizeof(count));
        if (count > MAX_SPECIAL_TILES) {
            snprintf(sLoadError, sizeof(sLoadError), "Invalid special tile count. Current game unchanged.");
            return 0;
        }
    }
    if (CoopDialogueActive()) {
        snprintf(sLoadError, sizeof(sLoadError), "Close the dialogue before loading. Current game unchanged.");
        return 0;
    }
    /* Restoring over a live item would bypass its deletion and leak
     * the hitbox in the small room heap on each rewind. */
    if (HasMutableItemHitbox()) {
        snprintf(sLoadError, sizeof(sLoadError), "Finish the attack or put the item away. Current game unchanged.");
        return 0;
    }
    if (!Port_Config_CoopP2JoinEnabled()) {
        PortCoopState coop;
        memcpy(&coop, StoredRegion(s, &gPortCoopState), sizeof(coop));
        if (coop.p2Active) {
            snprintf(sLoadError, sizeof(sLoadError), "Enable co-op to restore a two-player snapshot.");
            return 0;
        }
    }
    RoomBindings restoredRoom;
    memcpy(&restoredRoom, StoredRegion(s, &sBindings), sizeof(restoredRoom));
    if (!CheckLiveRoom(&restoredRoom))
        return 0;
    if (restoredRoom.live) {
        PlayerState player;
        memcpy(&player, StoredRegion(s, gPortPlayerStates), sizeof(player));
        if (StoryControlsLocked() || (!restoredRoom.paused && player.controlMode == CONTROL_DISABLED)) {
            snprintf(sLoadError, sizeof(sLoadError), "Cannot rewind during a scripted scene. Current game unchanged.");
            return 0;
        }
    }
    ActorBinding bindings[ACTOR_COUNT] = {0};
    const char* reason = BindRoomActors(s, &restoredRoom, bindings, s->fromDisk);
    if (reason) {
        snprintf(sLoadError, sizeof(sLoadError), "%s Current game unchanged.", reason);
        return 0;
    }
    if (restoredRoom.paused && ActiveRoom() != &gUI.roomControls)
        Port_BackupSubtaskGraphics();
    /* Load the current profile's backing store first. Lazy initialisation
     * after the memcpy would overwrite the snapshot's live equipment. */
    Port_CoopItems_PrepareRestore();
    const u8* src = s->snapshot;
    for (size_t i = 0; i < RegionCount(s); i++) {
        memcpy(sRegions[i].ptr, src, sRegions[i].size);
        src += sRegions[i].size;
    }
    /* A death or item event started after capture can otherwise leave
     * both players frozen. Disk slots have an idle, zero-initialized gate. */
    memcpy(&gPriorityHandler, &s->priority, sizeof(gPriorityHandler));
    /* Disk snapshots have no phase information. Keep the current room's
     * animation schedule in that case, never import raw frame pointers. */
    if (!s->fromDisk) {
        memcpy(gBgAnimations, s->bgAnimations, sizeof(gBgAnimations));
        memcpy(gUnk_02033290, s->managers, sizeof(gUnk_02033290));
        gArea.unk28 = s->hints;
        memcpy(&gHUD, &s->hud, sizeof(gHUD));
        gGFXSlots = s->gfx;
        memcpy(gPaletteList, s->palettes, sizeof(s->palettes));
        memcpy(gPaletteBuffer, s->paletteBuffer, sizeof(s->paletteBuffer));
        gUsedPalettes = UINT32_MAX; /* Re-upload the restored colors at VBlank. */
    }
    if (s->fromDisk || s->saved_bases[0] != (u64)(uintptr_t)sRegions[0].ptr) {
        FixupEntityPointers(s);
        /* The no-interaction sentinel lives in .rodata. It is not in the
         * relocation table and must never retain the saved address. */
        for (int i = 0; i < PORT_MAX_PLAYERS; ++i) {
            PossibleInteraction* state = &gPortPossibleInteractions[i];
            if (state->currentObject &&
                (state->currentIndex >= 0x20 || state->currentObject != &state->candidates[state->currentIndex])) {
                state->currentObject = (InteractableObject*)&gNoInteraction;
                state->isUpdated = 0;
            }
        }
        for (int i = 0; i < ACTOR_COUNT; ++i) {
            if (bindings[i].active) {
                Entity* actor = LiveActor(i);
                if (i >= PORT_MAX_PLAYERS)
                    actor->hitbox = bindings[i].hitbox;
                actor->animPtr = (void*)bindings[i].anim;
            }
        }
        /* The player's hitbox is static asset data outside the snapshot.
         * Preserve relocated entity camera targets; replace unknown targets. */
        RoomControls* room = PauseMenuActive() && gUI.nextToLoad >= 1 && gUI.nextToLoad <= 3
                                 ? &gUI.roomControls
                                 : &gRoomControls;
        uintptr_t ct = (uintptr_t)room->camera_target;
        uintptr_t lo = (uintptr_t)gEntities;
        uintptr_t hi = lo + sizeof(gEntities);
        if (ct == 0 || ct < lo || ct >= hi) {
            room->camera_target = (Entity*)&gPlayerEntity;
        }
        Port_RestorePlayerHitbox();
        /* Static hitboxes live outside the relocated snapshot for both
         * players. A hidden or knocked-out P2 still needs a valid address. */
        if (gPortCoopState.p2Active) {
            const int previous = Port_Coop_PushPlayer(1);
            Port_RestorePlayerHitbox();
            Port_Coop_PopPlayer(previous);
        }
    }
    sPendingDungeonFloor = -1;
    if (PauseMenuActive() && gUI.nextToLoad == 2 && !gUI.state) {
        if (!s->v12 && gPauseMenuOptions.screen == PauseMenuScreen_5)
            sPendingDungeonFloor = gPauseMenuOptions.unk2[PauseMenuScreen_5];
        /* Re-enter through Subtask_Init and PauseMenu_Variant0. Starting
         * from FadeIn would overwrite gEntityListsBackup with the menu's
         * empty lists. Resuming Update directly would use stale gMenu
         * pointers and leave the last menu's graphics on screen. */
        gUI.nextToLoad = 1;
        gPauseMenuOptions.unk11 = 0;
        gPauseMenuOptions.unk12 = 0;
        gPauseMenuOptions.unk16 = 0;
    }
    return 1;
}

static void SlotFilename(const char* prefix, int slot, char* out, size_t cap) {
    if (slot >= AUTO_SLOT_BASE) {
        snprintf(out, cap, "%s_auto_%d.bin", prefix, slot - AUTO_SLOT_BASE);
    } else if (slot == 0) {
        snprintf(out, cap, "%s_quick.bin", prefix);
    } else {
        snprintf(out, cap, "%s_%d.bin", prefix, slot);
    }
}

/* Accidental corruption of raw pointer-bearing snapshots is unsafe.
 * FNV-1a is a file integrity check, not protection against untrusted files. */
static u32 ChecksumUpdate(u32 hash, const void* data, size_t bytes) {
    const u8* p = data;
    for (size_t i = 0; i < bytes; ++i)
        hash = (hash ^ p[i]) * 16777619u;
    return hash;
}

static u32 SlotChecksum(const Slot* s) {
    u32 hash = ChecksumUpdate(2166136261u, &s->saved_at_unix, sizeof(s->saved_at_unix));
    hash = ChecksumUpdate(hash, s->saved_bases, RegionCount(s) * sizeof(u64));
    hash = ChecksumUpdate(hash, s->scope, sizeof(s->scope));
    return ChecksumUpdate(hash, s->snapshot, s->bytes);
}

static int WriteSlotToDisk(int slot, const Slot* s) {
    if (slot < 0 || slot >= NUM_SLOTS)
        return 0;
    if (s->v12 || !SlotMatchesScope(s) || s->snapshot == NULL)
        return 0;

    char path[SLOT_PATH_SIZE];
    SlotFilename(s->scope, slot, path, sizeof(path));
    char tmp[SLOT_PATH_SIZE + 4];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE* f = fopen(tmp, "wb");
    if (!f) {
        fprintf(stderr, "[quicksave] open %s for write failed\n", path);
        return 0;
    }
    const u32 magic = MAGIC;
    const u32 version = VERSION;
    const u32 total = (u32)s->bytes;
    const u64 saved_at = s->saved_at_unix;
    const u32 checksum = SlotChecksum(s);
    int ok = fwrite(&magic, sizeof(magic), 1, f) == 1 && fwrite(&version, sizeof(version), 1, f) == 1 &&
             fwrite(&total, sizeof(total), 1, f) == 1 && fwrite(&saved_at, sizeof(saved_at), 1, f) == 1 &&
             fwrite(s->saved_bases, sizeof(s->saved_bases), 1, f) == 1 &&
             fwrite(s->scope, sizeof(s->scope), 1, f) == 1 && fwrite(&checksum, sizeof(checksum), 1, f) == 1 &&
             fwrite(s->snapshot, 1, s->bytes, f) == s->bytes;
    if (ok)
        ok = fflush(f) == 0;
#ifdef _WIN32
    if (ok)
        ok = _commit(_fileno(f)) == 0;
#else
    if (ok)
        ok = fsync(fileno(f)) == 0;
#endif
    if (fclose(f) != 0)
        ok = 0;
    /* Replace only after every write has reached disk; retain the old slot on failure. */
    if (ok) {
#ifdef _WIN32
        ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
        ok = rename(tmp, path) == 0;
#endif
    }
    if (!ok) {
        fprintf(stderr, "[quicksave] disk save failed for %s; previous disk snapshot retained\n", path);
        remove(tmp);
        return 0;
    }
    return 1;
}

/* The new slot always takes precedence, including when damaged. Only
 * consult the old namespace if the new path does not exist. Saving
 * writes a separate v13 file so the older build can still read v12. */
static FILE* OpenSlotForRead(int slot, Slot* s, char path[SLOT_PATH_SIZE]) {
    char scope[SCOPE_SIZE];
    if (!CurrentScope(scope))
        return NULL;
    SlotFilename(scope, slot, path, SLOT_PATH_SIZE);
    FILE* f = fopen(path, "rb");
    if (!f && errno == ENOENT && VersionScope(scope, 12)) {
        SlotFilename(scope, slot, path, SLOT_PATH_SIZE);
        f = fopen(path, "rb");
        s->v12 = 1;
    }
    return f;
}

/* Validate metadata and exact file length even for the menu's fast
 * timestamp probe. Only explicit loads read and checksum the payload. */
static int ReadSlotHeader(FILE* f, Slot* s, u32* checksum) {
    u32 magic, version, total;
    char current[SCOPE_SIZE];
    if (fread(&magic, sizeof(magic), 1, f) != 1 || magic != MAGIC ||
        fread(&version, sizeof(version), 1, f) != 1 || version != (s->v12 ? 12u : VERSION) ||
        fread(&total, sizeof(total), 1, f) != 1 || total != TotalRegionBytes(RegionCount(s)) ||
        fread(&s->saved_at_unix, sizeof(s->saved_at_unix), 1, f) != 1 ||
        fread(s->saved_bases, sizeof(u64), RegionCount(s), f) != RegionCount(s) ||
        fread(s->scope, sizeof(s->scope), 1, f) != 1 ||
        !VersionScope(current, version) || memcmp(current, s->scope, sizeof(current)) != 0 ||
        fread(checksum, sizeof(*checksum), 1, f) != 1)
        return 0;
    long pos = ftell(f);
    if (pos < 0 || fseek(f, 0, SEEK_END) != 0 || ftell(f) != pos + (long)total || fseek(f, pos, SEEK_SET) != 0)
        return 0;
    s->bytes = total;
    return 1;
}

static int ReadSlotFromDisk(int slot) {
    char path[SLOT_PATH_SIZE];
    if (slot < 0 || slot >= NUM_SLOTS)
        return 0;
    Slot next = {0};
    FILE* f = OpenSlotForRead(slot, &next, path);
    if (!f) {
        /* Vanilla and pre-v12 co-op used the same filenames. Never migrate
         * either format implicitly, or replace it when saving a new slot. */
        const char* legacy = REGION_IS_EU ? "state_eu" : REGION_IS_JP ? "state_jp" : "state";
        SlotFilename(legacy, slot, path, sizeof(path));
        f = fopen(path, "rb");
        if (f) {
            fclose(f);
            snprintf(sLoadError, sizeof(sLoadError), "Legacy snapshot. Open it in the original build.");
            fprintf(stderr, "[quicksave] %s is a legacy snapshot without co-op equipment and profile binding; "
                            "use its original build to load it\n", path);
        }
        return 0;
    }
    u32 checksum;
    if (!ReadSlotHeader(f, &next, &checksum)) {
        fprintf(stderr, "[quicksave] %s has an incompatible format, size, profile, region or seed\n", path);
        fclose(f);
        return 0;
    }
    next.snapshot = (u8*)malloc(next.bytes);
    int ok = next.snapshot != NULL && fread(next.snapshot, 1, next.bytes, f) == next.bytes &&
             checksum == SlotChecksum(&next);
    fclose(f);
    if (!ok) {
        fprintf(stderr, "[quicksave] %s read or checksum failed; keeping previous state\n", path);
        free(next.snapshot);
        return 0;
    }
    next.valid = 1;
    next.fromDisk = 1;
    free(sSlots[slot].snapshot);
    sSlots[slot] = next;
    return 1;
}

static Slot* ActiveSlot(int slot) {
    return &sSlots[slot];
}

static int GetSlotInfo(int slot, u64* saved_at) {
    if (slot < 0 || slot >= NUM_SLOTS)
        return 0;
    const Slot* cached = ActiveSlot(slot);
    if (SlotMatchesScope(cached)) {
        *saved_at = cached->saved_at_unix;
        return 1;
    }
    char path[SLOT_PATH_SIZE];
    Slot info = {0};
    FILE* f = OpenSlotForRead(slot, &info, path);
    if (!f)
        return 0;
    u32 checksum;
    int ok = ReadSlotHeader(f, &info, &checksum);
    fclose(f);
    if (ok)
        *saved_at = info.saved_at_unix;
    return ok;
}

/* ============================================================
 *   Public API
 * ============================================================ */

static const char* SavePreflight(const Slot* s) {
    RoomBindings room;
    ActorBinding bindings[ACTOR_COUNT] = {0};
    memcpy(&room, StoredRegion(s, &sBindings), sizeof(room));
    const PriorityHandler* gate = &s->priority;
    if (gate->event_priority || gate->ent_priority || gate->queued_priority || gate->queued_priority_reset ||
        gate->priority_timer)
        return "Wait for the current event to finish.";
    if (room.live && !RoomReady())
        return "Wait for the room or menu to finish loading.";
    if (gPortCoopState.p2Active && !Port_Config_CoopP2JoinEnabled())
        return "Enable co-op before saving both players.";
    return BindRoomActors(s, &room, bindings, 1);
}

/* Quit is transactional for both copies of the slot. Ordinary quicksaves
 * keep a RAM rewind point even when the disk version cannot be replaced. */
static int SaveSlot(int slot, int quitting) {
    sSaveError[0] = 0;
    if (slot < 0 || slot >= NUM_SLOTS)
        return 0;
    if (Port_Config_GetConsoleParity()) {
        snprintf(sSaveError, sizeof(sSaveError), "Save-states disabled (Console-Parity).");
        return 0;
    }
    if (gMain.task != TASK_GAME || (quitting && !RoomReady())) {
        snprintf(sSaveError, sizeof(sSaveError), "Return to gameplay before saving. Previous slot unchanged.");
        return 0;
    }
    if (gMain.task == TASK_GAME && gPortPlayerEntities[0].base.action == PLAYER_MINISHDIE) {
        snprintf(sSaveError, sizeof(sSaveError), "Wait for the player to recover. Previous slot unchanged.");
        return 0;
    }
    if (CoopDialogueActive()) {
        snprintf(sSaveError, sizeof(sSaveError), "Close the dialogue before saving. Previous slot unchanged.");
        return 0;
    }
    if (StoryControlsLocked()) {
        snprintf(sSaveError, sizeof(sSaveError), "Wait for the scene to end before saving. Previous slot unchanged.");
        return 0;
    }
    if (HasMutableItemHitbox()) {
        snprintf(sSaveError, sizeof(sSaveError), "Finish the attack or put the item away. Previous slot unchanged.");
        return 0;
    }
    Slot candidate = {0};
    Slot* current = ActiveSlot(slot);
    Slot* s = quitting ? &candidate : current;
    RoomBindings previous = sBindings;
    if (!Snapshot_Capture(s)) {
        snprintf(sSaveError, sizeof(sSaveError), "Cannot capture the current game. Previous disk slot unchanged.");
        return 0;
    }
    s->memoryOnly = 0;
    {
        const char* reason = SavePreflight(s);
        if (!reason && !WriteSlotToDisk(slot, s))
            reason = "Write failed. Check free space and folder permissions.";
        if (reason) {
            if (quitting) {
                free(candidate.snapshot);
                sBindings = previous;
                snprintf(sSaveError, sizeof(sSaveError), "%s Previous slot unchanged. Save in-game before leaving.",
                         reason);
            } else {
                s->memoryOnly = 1;
                snprintf(sSaveError, sizeof(sSaveError), "%s %s loads from memory only. Disk slot unchanged.",
                         reason, slot == 0 ? "F6" : "This slot");
            }
            fprintf(stderr, "[quicksave] slot %d: %s\n", slot, sSaveError);
            return 0;
        }
    }
    if (quitting) {
        free(current->snapshot);
        *current = candidate;
    }
    fprintf(stderr, "[quicksave] slot %d saved (%zu bytes)\n", slot, current->bytes);
    return 1;
}

int Port_CoopSnapshot_SaveSlot(int slot) {
    return SaveSlot(slot, 0);
}

int Port_CoopSnapshot_SaveBeforeQuit(void) {
    return SaveSlot(0, 1);
}

int Port_CoopSnapshot_IsMemoryOnly(int slot) {
    if (slot < 0 || slot >= NUM_SLOTS)
        return 0;
    const Slot* s = ActiveSlot(slot);
    return s->memoryOnly && SlotMatchesScope(s);
}

int Port_CoopSnapshot_LoadSlot(int slot) {
    snprintf(sLoadError, sizeof(sLoadError), "Snapshot unavailable for this profile, region or seed.");
    /* Refuse any state restore under Console-Parity — covers the menu/imgui
     * load buttons too, not just the F-key hotkeys. */
    if (Port_Config_GetConsoleParity()) {
        snprintf(sLoadError, sizeof(sLoadError), "Save-states disabled (Console-Parity).");
        return 0;
    }
    if (slot < 0 || slot >= NUM_SLOTS)
        return 0;
    Slot* s = ActiveSlot(slot);
    if (!SlotMatchesScope(s)) {
        /* Try loading from disk first — handles "fresh launch, never
         * saved this session but slot exists on disk from last run". */
        if (!ReadSlotFromDisk(slot)) {
            fprintf(stderr, "[quicksave] slot %d unavailable\n", slot);
            return 0;
        }
    }
    if (!Snapshot_Restore(s)) {
        fprintf(stderr, "[quicksave] slot %d restore failed: %s\n", slot, sLoadError);
        return 0;
    }
    sLoadError[0] = 0;
    fprintf(stderr, "[quicksave] slot %d restored\n", slot);
    return 1;
}

int Port_CoopSnapshot_HasSlot(int slot) {
    u64 ignored;
    return GetSlotInfo(slot, &ignored);
}

/* ---- Practice point -------------------------------------------------- *
 * A dedicated in-memory snapshot for the speedrun practice mode, kept
 * separate from the F1..F5 user slots so practising a segment never clobbers
 * a manual save. In-process only (no disk, no pointer fixup needed — the
 * entities base is unchanged within a run), so set/reload is a sub-ms memcpy.
 * Driven from port_practice.c via the Port_Practice_SetPoint/LoadPoint API. */
static Slot sPracticeSlot;

static Slot* PracticeSlot(void) {
    return &sPracticeSlot;
}

int Port_CoopSnapshot_SavePractice(void) {
    Slot* s = PracticeSlot();
    if (StoryControlsLocked() || CoopDialogueActive() || HasMutableItemHitbox() || !Snapshot_Capture(s))
        return 0;
    fprintf(stderr, "[quicksave] practice point set (%zu bytes)\n", s->bytes);
    return 1;
}

int Port_CoopSnapshot_LoadPractice(void) {
    if (Port_Config_GetConsoleParity())
        return 0;
    Slot* s = PracticeSlot();
    if (!SlotMatchesScope(s)) {
        fprintf(stderr, "[quicksave] practice point empty\n");
        return 0;
    }
    if (!Snapshot_Restore(s)) {
        fprintf(stderr, "[quicksave] practice point restore failed\n");
        return 0;
    }
    return 1;
}

int Port_CoopSnapshot_HasPractice(void) {
    return SlotMatchesScope(PracticeSlot());
}

u64 Port_CoopSnapshot_SlotTimestamp(int slot) {
    u64 saved_at;
    return GetSlotInfo(slot, &saved_at) ? saved_at : 0;
}

/* Legacy single-slot API — slot 0 is the F5/F6 quicksave. */
int Port_CoopSnapshot_CanAutoSave(void) {
    if (Port_Config_GetConsoleParity() || !RoomReady() || StoryControlsLocked() || CoopDialogueActive())
        return 0;
    /* Wait until both players have entered the new room. The pause menu
     * and a knocked-out partner intentionally unlink player two. */
    return !gPortCoopState.p2Active || gPortCoopState.koTimer || PauseMenuActive() ||
           (gPortCoopState.lastArea == gRoomControls.area && gPortCoopState.lastRoom == gRoomControls.room &&
            gPortPlayerEntities[1].base.next);
}

int Port_CoopSnapshot_AutoSave(int slot) {
    char previous[sizeof(sSaveError)];
    memcpy(previous, sSaveError, sizeof(previous));
    int saved = Port_CoopSnapshot_SaveSlot(slot);
    memcpy(sSaveError, previous, sizeof(sSaveError));
    return saved;
}
