#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <dirent.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>

static int sFailFlush, sFailSync, sFailClose, sFailRename;
static int TestFlush(FILE* f) {
    if (sFailFlush) { errno = ENOSPC; return EOF; }
    return fflush(f);
}
static int TestSync(int fd) {
    if (sFailSync) { errno = EIO; return -1; }
    return fsync(fd);
}
static int TestClose(FILE* f) {
    int result = fclose(f);
    if (sFailClose) { errno = EIO; return EOF; }
    return result;
}
static int TestRename(const char* from, const char* to) {
    if (sFailRename) { errno = EACCES; return -1; }
    return rename(from, to);
}
#define fflush TestFlush
#define fsync TestSync
#define fclose TestClose
#define rename TestRename
#include "port/port_coop_quicksave.c"
#undef fflush
#undef fsync
#undef fclose
#undef rename
#include <assert.h>
u8 gEwram[0x40000], gIwram[0x8000], gVram[0x18000], gIoMem[0x400];
u8* gRomData;
u8 gzHeap[0x1000];
u32 gRomSize;
static u8 animationData[2][16];
static int assetGeneration;
static Hitbox arrowHitboxes[2];
Hitbox* Port_ArrowHitbox(u8 animationState) {
    return animationState < 8 ? &arrowHitboxes[(animationState >> 1) & 1] : NULL;
}
const u8* Port_GetSpriteAnimationData(u16 spriteIndex, u32 animIndex) {
    return spriteIndex == 42 && animIndex == 1 ? animationData[assetGeneration] : NULL;
}
u32 Port_IsLoadedAssetBytes(const void* ptr, u32 size) {
    return ptr == animationData[assetGeneration] && size <= sizeof(animationData[0]);
}
u32 gRand;
u64 gPracticeFrame;
#define DEFINE_GLOBAL(name) __typeof__(name) name
DEFINE_GLOBAL(gSave);
DEFINE_GLOBAL(gBgAnimations);
DEFINE_GLOBAL(gHUD); DEFINE_GLOBAL(gGFXSlots); DEFINE_GLOBAL(gPaletteList); DEFINE_GLOBAL(gUsedPalettes);
u16 gPaletteBuffer[0x200];
DEFINE_GLOBAL(gArea);
DEFINE_GLOBAL(gUnk_02033290);
DEFINE_GLOBAL(gPriorityHandler);
DEFINE_GLOBAL(gRoomVars); DEFINE_GLOBAL(gTilesForSpecialTiles); DEFINE_GLOBAL(gUpdateVisibleTiles);
DEFINE_GLOBAL(gMapBottom); DEFINE_GLOBAL(gMapTop);
DEFINE_GLOBAL(gMapDataBottomSpecial); DEFINE_GLOBAL(gMapDataTopSpecial);
DEFINE_GLOBAL(gMain); DEFINE_GLOBAL(gRoomControls); DEFINE_GLOBAL(gRoomTransition);
DEFINE_GLOBAL(gUI); DEFINE_GLOBAL(gPauseMenuOptions);
DEFINE_GLOBAL(gEntities); DEFINE_GLOBAL(gEntityLists); DEFINE_GLOBAL(gAuxPlayerEntities);
DEFINE_GLOBAL(gEntCount); DEFINE_GLOBAL(gManagerCount);
LinkedList gEntityListsBackup[9];
/* Mirror the production storage and start the test on player one. */
PlayerEntity gPortPlayerEntities[PORT_MAX_PLAYERS];
PlayerState gPortPlayerStates[PORT_MAX_PLAYERS];
Entity* gPortPlayerClones[PORT_MAX_PLAYERS][3];
ItemBehavior gPortActiveItems[PORT_MAX_PLAYERS][MAX_ACTIVE_ITEMS];
PossibleInteraction gPortPossibleInteractions[PORT_MAX_PLAYERS];
CarriedEntity gPortCarriedEntities[PORT_MAX_PLAYERS];
PlayerEntity* gPortCurPlayerEntity = &gPortPlayerEntities[0];
PlayerState* gPortCurPlayerState = &gPortPlayerStates[0];
Entity* (*gPortCurPlayerClones)[3] = &gPortPlayerClones[0];
ItemBehavior (*gPortCurActiveItems)[MAX_ACTIVE_ITEMS] = &gPortActiveItems[0];
PossibleInteraction* gPortCurPossibleInteraction = &gPortPossibleInteractions[0];
CarriedEntity* gPortCurCarriedEntity = &gPortCarriedEntities[0];
PortCoopState gPortCoopState;
UpdateContext gUpdateContext;
#define TEST_QUICK "state_coop_v13_usa_tmc.sav_quick.bin"
#define PROFILE_B_QUICK "state_coop_v13_usa_tmc_B.sav_quick.bin"
PortCoopItemState gPortCoopItems;
const InteractableObject gNoInteraction = {0};
static const char* profile = "tmc.sav";
static int prepareCount, backupCount;
static uint64_t binding;
static bool allowJoin = true, consoleParity;
static bool dialogue;
int Port_Coop_TextBoxShared(void) { return gPortCoopState.p2Active && dialogue; }
const char* Port_Save_GetActivePath(void) { return profile; }
uint64_t Port_RandoSave_ActiveBindingHash(void) { return binding; }
void Port_CoopItems_PrepareRestore(void) {
    ++prepareCount;
    /* Simulate a first load of the backing profile after a restart. */
    memset(&gPortCoopItems, 0, sizeof(gPortCoopItems));
}
bool Port_Config_CoopP2JoinEnabled(void) { return allowJoin; }
bool Port_Config_GetConsoleParity(void) { return consoleParity; }
static unsigned resumeCount;
void Port_Reborn_NotifyJustResumed(void) { ++resumeCount; }
void Port_BackupSubtaskGraphics(void) { ++backupCount; }
static unsigned hitboxesRestored;
int Port_Coop_PushPlayer(int idx) {
    assert(gPortCurPlayerEntity == &gPortPlayerEntities[0] && idx == 1);
    return Port_SelectPlayerContext(idx);
}
void Port_Coop_PopPlayer(int prev) {
    assert(prev == 0);
    Port_SelectPlayerContext(prev);
}
void Port_RestorePlayerHitbox(void) {
    hitboxesRestored |= 1u << (gPortCurPlayerEntity - gPortPlayerEntities);
}

static void CheckFailedOverwrite(void) {
    gPortPlayerEntities[0].base.next = &gEntities[0].base;
    assert(Port_CoopSnapshot_SaveBeforeQuit());
    struct stat old;
    assert(stat(TEST_QUICK, &old) == 0);
    unsigned char* original = malloc(old.st_size);
    unsigned char* actual = malloc(old.st_size);
    assert(original && actual);
    FILE* f = fopen(TEST_QUICK, "rb");
    assert(f && fread(original, 1, old.st_size, f) == (size_t)old.st_size);
    assert(fclose(f) == 0);
    struct rlimit limit;
    assert(getrlimit(RLIMIT_FSIZE, &limit) == 0);
    void (*oldSignal)(int) = signal(SIGXFSZ, SIG_IGN);
    assert(oldSignal != SIG_ERR);
    enum { SHORT_WRITE, DISK_FULL, FLUSH, SYNC, CLOSE, RENAME };
    for (int failure = SHORT_WRITE; failure <= RENAME; ++failure) {
        if (failure <= DISK_FULL) {
            struct rlimit full = limit;
            full.rlim_cur = failure == SHORT_WRITE ? 128 : old.st_size - 1;
            assert(setrlimit(RLIMIT_FSIZE, &full) == 0);
        }
        sFailFlush = failure == FLUSH;
        sFailSync = failure == SYNC;
        sFailClose = failure == CLOSE;
        sFailRename = failure == RENAME;
        ++gRand;
        const u32 before = SlotChecksum(&sSlots[0]);
        assert(!Port_CoopSnapshot_SaveBeforeQuit());
        assert(strstr(Port_CoopSnapshot_LastSaveError(), "Write failed"));
        assert(SlotChecksum(&sSlots[0]) == before && !Port_CoopSnapshot_IsMemoryOnly(0));
        assert(!Port_CoopSnapshot_SaveSlot(0));
        assert(Port_CoopSnapshot_IsMemoryOnly(0) && strstr(Port_CoopSnapshot_LastSaveError(), "F6 loads from memory only"));
        assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
        sFailFlush = sFailSync = sFailClose = sFailRename = 0;
        struct stat now;
        assert(stat(TEST_QUICK, &now) == 0 && now.st_size == old.st_size);
        f = fopen(TEST_QUICK, "rb");
        assert(f && fread(actual, 1, old.st_size, f) == (size_t)old.st_size);
        assert(fclose(f) == 0);
        assert(memcmp(original, actual, old.st_size) == 0);
        assert(access(TEST_QUICK ".tmp", F_OK) != 0);
        free(sSlots[0].snapshot);
        memset(&sSlots[0], 0, sizeof(sSlots[0]));
        assert(ReadSlotFromDisk(0));
    }
    assert(signal(SIGXFSZ, oldSignal) != SIG_ERR);
    assert(Port_CoopSnapshot_SaveSlot(0));
    free(original);
    free(actual);
}

static void DropCache(Slot* slot) {
    free(slot->snapshot);
    *slot = (Slot){0};
}

static void AssertNoMutation(const Slot* live, int prepared, int backedUp) {
    const char* region;
    size_t offset;
    u8 expected, actual;
    assert(Snapshot_MatchesCurrent(live, &region, &offset, &expected, &actual));
    assert(prepareCount == prepared && backupCount == backedUp);
}

static void CheckTileRewind(void) {
    BgSettings original = {0}, reloaded = {0};
    gMapBottom.bgSettings = gMapTop.bgSettings = &original;
    gRoomVars.flags[0] = 0x40;
    gRoomVars.tileEntityCount = MAX_SPECIAL_TILES;
    gTilesForSpecialTiles[MAX_SPECIAL_TILES - 1] = (SpecialTileEntry){0x1142, 90};
    gUpdateVisibleTiles = 1;
    gMapBottom.mapData[322] = 90;
    gMapBottom.collisionData[322] = 0;
    gMapTop.mapDataOriginal[77] = 66;
    gMapTop.actTiles[77] = 9;
    gMapDataTopSpecial[16383] = 0x9fe0;
    gMapDataBottomSpecial[0] = 0xc3;
    assert(Port_CoopSnapshot_SaveSlot(0));
    for (int disk = 0; disk <= 1; ++disk) {
        if (disk)
            DropCache(&sSlots[0]);
        gMapBottom.bgSettings = gMapTop.bgSettings = &reloaded;
        gRoomVars.flags[0] = 0;
        gRoomVars.tileEntityCount = 0;
        gTilesForSpecialTiles[MAX_SPECIAL_TILES - 1] = (SpecialTileEntry){0};
        gUpdateVisibleTiles = 0;
        gMapBottom.mapData[322] = 11;
        gMapBottom.collisionData[322] = 255;
        gMapTop.mapDataOriginal[77] = 1;
        gMapTop.actTiles[77] = 0;
        gMapDataTopSpecial[16383] = 7;
        gMapDataBottomSpecial[0] = 5;
        assert(Port_CoopSnapshot_LoadSlot(0));
        assert(gMapBottom.bgSettings == &reloaded && gMapTop.bgSettings == &reloaded);
        assert(gRoomVars.flags[0] == 0x40);
        assert(gRoomVars.tileEntityCount == MAX_SPECIAL_TILES && gUpdateVisibleTiles == 1);
        assert(gTilesForSpecialTiles[MAX_SPECIAL_TILES - 1].tileIndex == 90);
        assert(gTilesForSpecialTiles[MAX_SPECIAL_TILES - 1].tilePosAndLayer == 0x1142);
        assert(gMapBottom.mapData[322] == 90 && gMapBottom.collisionData[322] == 0);
        assert(gMapTop.mapDataOriginal[77] == 66 && gMapTop.actTiles[77] == 9);
        assert(gMapDataTopSpecial[16383] == 0x9fe0 && gMapDataBottomSpecial[0] == 0xc3);
    }
    u16 invalid = MAX_SPECIAL_TILES + 1;
    gRoomVars.tileEntityCount = invalid;
    const u32 previous = SlotChecksum(&sSlots[0]);
    assert(!Port_CoopSnapshot_SaveSlot(0) && !Port_CoopSnapshot_SaveBeforeQuit() && !Port_CoopSnapshot_SavePractice());
    assert(SlotChecksum(&sSlots[0]) == previous);
    u8* stored = (u8*)StoredRegion(&sSlots[0], &gRoomVars.tileEntityCount);
    memcpy(stored, &invalid, sizeof(invalid));
    gRoomVars.tileEntityCount = 0;
    gUpdateVisibleTiles = 0;
    assert(!Port_CoopSnapshot_LoadSlot(0) && gRoomVars.tileEntityCount == 0 && !gUpdateVisibleTiles);
    assert(strstr(Port_CoopSnapshot_LastLoadError(), "special tile count"));
    DropCache(&sSlots[0]);
    gMapBottom.bgSettings = gMapTop.bgSettings = NULL;
}

static void CheckV12Fallback(void) {
    /* Write the previous layout, including its original address count
     * and checksum. No tile bytes or addresses may be read past EOF. */
    const char* old = "state_coop_v12_usa_tmc.sav_quick.bin";
    Slot s = {0};
    gRand = 1234;
    assert(Snapshot_Capture(&s));
    s.v12 = 1;
    s.bytes = TotalRegionBytes(V12_REGIONS);
    assert(VersionScope(s.scope, 12));
    u32 header[] = {MAGIC, 12, (u32)s.bytes};
    u32 sum = SlotChecksum(&s);
    FILE* f = fopen(old, "wb");
    assert(f && fwrite(header, sizeof(header), 1, f) == 1);
    assert(fwrite(&s.saved_at_unix, sizeof(u64), 1, f) == 1);
    assert(fwrite(s.saved_bases, sizeof(u64), V12_REGIONS, f) == V12_REGIONS);
    assert(fwrite(s.scope, SCOPE_SIZE, 1, f) == 1 && fwrite(&sum, sizeof(sum), 1, f) == 1);
    assert(fwrite(s.snapshot, 1, s.bytes, f) == s.bytes && fclose(f) == 0);
    assert(remove(TEST_QUICK) == 0);
    gRand = 4321;
    gMapBottom.mapData[322] = 12;
    assert(Port_CoopSnapshot_HasSlot(0) && Port_CoopSnapshot_SlotTimestamp(0) == s.saved_at_unix);
    assert(Port_CoopSnapshot_LoadSlot(0) && gRand == 1234 && gMapBottom.mapData[322] == 12);
    gRand = 55;
    assert(Port_CoopSnapshot_SaveSlot(0) && !sSlots[0].v12);
    DropCache(&sSlots[0]);
    gRand = 56;
    assert(Port_CoopSnapshot_LoadSlot(0) && gRand == 55);
    DropCache(&sSlots[0]);
    f = fopen(TEST_QUICK, "wb");
    assert(f && fclose(f) == 0);
    gRand = 88;
    assert(!Port_CoopSnapshot_HasSlot(0) && !Port_CoopSnapshot_LoadSlot(0) && gRand == 88);
    assert(remove(TEST_QUICK) == 0 && Port_CoopSnapshot_LoadSlot(0) && gRand == 1234);
    assert(SlotChecksum(&sSlots[0]) == sum);
    DropCache(&sSlots[0]);
    assert(remove(old) == 0);
    free(s.snapshot);
}

static void CheckPriorityRewind(void) {
    const char* region;
    size_t offset;
    u8 expected, actual;
    assert(Port_CoopSnapshot_SaveSlot(0));
    gPriorityHandler.event_priority = PRIO_PLAYER_EVENT;
    assert(!Snapshot_MatchesCurrent(&sSlots[0], &region, &offset, &expected, &actual));
    assert(!strcmp(region, "gPriorityHandler"));
    assert(Port_CoopSnapshot_LoadSlot(0) && !gPriorityHandler.event_priority);

    gPriorityHandler.queued_priority = PRIO_PLAYER;
    gPriorityHandler.priority_timer = 5;
    gPriorityHandler.requester = &gEntities[0].base;
    assert(!Port_CoopSnapshot_SaveSlot(0) && Port_CoopSnapshot_IsMemoryOnly(0));
    assert(strstr(Port_CoopSnapshot_LastSaveError(), "current event"));
    memset(&gPriorityHandler, 0, sizeof(gPriorityHandler));
    assert(Port_CoopSnapshot_LoadSlot(0));
    assert(gPriorityHandler.queued_priority == PRIO_PLAYER && gPriorityHandler.priority_timer == 5);
    assert(gPriorityHandler.requester == &gEntities[0].base);
    DropCache(&sSlots[0]);
    /* The previous idle slot must still be readable after a restart. */
    assert(Port_CoopSnapshot_LoadSlot(0));
    assert(!gPriorityHandler.queued_priority && !gPriorityHandler.priority_timer && !gPriorityHandler.requester);
    DropCache(&sSlots[0]);
}

static void CheckManagerRewind(void) {
    const char* region;
    size_t offset;
    u8 expected, actual;
    LinkedList* list = &gEntityLists[6];
    LinkedList original = *list;
    PortManagerSlot* manager = &gUnk_02033290[0];
    assert(Port_CoopSnapshot_SaveSlot(0));
    /* Closing the bridge removes the last manager from the shared object
     * list. Its links must come back together with the list head on F6. */
    list->first = list->last = (Entity*)manager;
    manager->prev = manager->next = list;
    assert(!Port_CoopSnapshot_SaveSlot(0) && Port_CoopSnapshot_IsMemoryOnly(0));
    memset(manager, 0, sizeof(*manager));
    assert(!Snapshot_MatchesCurrent(&sSlots[0], &region, &offset, &expected, &actual));
    assert(!strcmp(region, "managers"));
    *list = original;
    assert(Port_CoopSnapshot_LoadSlot(0));
    assert(list->first == (Entity*)manager && list->last == (Entity*)manager);
    assert(manager->prev == list && manager->next == list);
    *list = original;
    memset(manager, 0, sizeof(*manager));
    DropCache(&sSlots[0]);
    assert(Port_CoopSnapshot_LoadSlot(0));
    assert(list->first == original.first && list->last == original.last);
    DropCache(&sSlots[0]);
}

static void CheckHintRewind(void) {
    const char* region;
    size_t offset;
    u8 expected, actual;
    const struct_area_28 fight = { .textBaseIndex = 0xff, .ezloHintTexts = { 0xb0f } };
    const struct_area_28 normal = {
        .textBaseIndex = 1, .textIndexOffset = 8, .currentHint = 2, .unk2b = 12, .ezloHintTexts = { 2, 4, 3, 5, 1 },
    };
    gArea.unk28 = fight;
    assert(Port_CoopSnapshot_SaveSlot(0));
    gArea.unk28 = normal;
    assert(!Snapshot_MatchesCurrent(&sSlots[0], &region, &offset, &expected, &actual));
    assert(!strcmp(region, "areaHints"));
    assert(Port_CoopSnapshot_SavePractice());
    assert(Port_CoopSnapshot_LoadSlot(0) && !memcmp(&gArea.unk28, &fight, sizeof(fight)));
    assert(Port_CoopSnapshot_LoadPractice() && !memcmp(&gArea.unk28, &normal, sizeof(normal)));
    /* The existing disk layout has no hint table. Keep the loader's. */
    DropCache(&sSlots[0]);
    assert(Port_CoopSnapshot_LoadSlot(0) && !memcmp(&gArea.unk28, &normal, sizeof(normal)));
    DropCache(&sSlots[0]);
    DropCache(&sPracticeSlot);
    memset(&gArea.unk28, 0, sizeof(gArea.unk28));
}

static void CheckBackgroundRewind(void) {
    static const BgAnimationFrame frames[2] = {0};
    const char* region;
    size_t offset;
    u8 expected, actual;
    gBgAnimations[0].currentFrame = &frames[0];
    gBgAnimations[0].timer = 7;
    gVram[0x5403] = 0xff;
    assert(Port_CoopSnapshot_SaveSlot(0));
    gBgAnimations[0].timer = 1;
    /* A timer can diverge before any tile bytes differ. */
    assert(!Snapshot_MatchesCurrent(&sSlots[0], &region, &offset, &expected, &actual));
    assert(!strcmp(region, "gBgAnimations"));
    gBgAnimations[0].currentFrame = &frames[1];
    gVram[0x5403] = 0x4f;
    assert(Port_CoopSnapshot_SavePractice());
    assert(Port_CoopSnapshot_LoadSlot(0));
    assert(gVram[0x5403] == 0xff && gBgAnimations[0].timer == 7 && gBgAnimations[0].currentFrame == &frames[0]);
    assert(Port_CoopSnapshot_LoadPractice());
    assert(gVram[0x5403] == 0x4f && gBgAnimations[0].timer == 1 && gBgAnimations[0].currentFrame == &frames[1]);
    /* The disk payload persists tiles, but not the native table pointers or timers. */
    DropCache(&sSlots[0]);
    assert(Port_CoopSnapshot_LoadSlot(0));
    assert(gVram[0x5403] == 0xff && gBgAnimations[0].timer == 1 && gBgAnimations[0].currentFrame == &frames[1]);
    DropCache(&sSlots[0]);
    DropCache(&sPracticeSlot);
    memset(gBgAnimations, 0, sizeof(gBgAnimations));
}

static void RefuseQuit(const char* reason) {
    Slot live = {0};
    int prepared = prepareCount, backedUp = backupCount;
    assert(Snapshot_Capture(&live));
    const u32 checksum = SlotChecksum(&sSlots[0]);
    assert(!Port_CoopSnapshot_SaveBeforeQuit());
    assert(strstr(Port_CoopSnapshot_LastSaveError(), reason));
    assert(SlotChecksum(&sSlots[0]) == checksum);
    AssertNoMutation(&live, prepared, backedUp);
    DropCache(&live);
}

static void CheckQuitPreflight(void) {
    Entity* object = &gEntities[0].base;
    Hitbox hitbox = {0};
    gMain.task = TASK_GAME;
    gMain.state = GAMETASK_MAIN;
    gMain.substate = GAMEMAIN_UPDATE;
    gRoomControls.area = 0x48;
    gRoomControls.room = 0x11;
    gPortPlayerEntities[0].base.next = object;
    object->next = (Entity*)&gEntityLists[0];
    object->kind = OBJECT;
    object->id = 12;
    object->hitbox = &hitbox;
    object->spriteIndex = 42;
    object->animIndex = 1;
    object->animPtr = &animationData[0][8];
    gPortCoopState.p2Active = 1;
    gRand = 55;
    assert(Port_CoopSnapshot_SaveBeforeQuit() && !Port_CoopSnapshot_IsMemoryOnly(0));
    const u32 diskChecksum = SlotChecksum(&sSlots[0]);
    gRand = 56;
    gMain.task = TASK_TITLE;
    RefuseQuit("Return to gameplay");
    gMain.task = TASK_GAME;
    gRoomTransition.transitioningOut = 1;
    RefuseQuit("Return to gameplay");
    gRoomTransition.transitioningOut = 0;
    gPortPlayerStates[0].controlMode = CONTROL_DISABLED;
    RefuseQuit("scene");
    assert(!Port_CoopSnapshot_SaveSlot(0) && !Port_CoopSnapshot_SaveSlot(5) && !Port_CoopSnapshot_SavePractice());
    assert(SlotChecksum(&sSlots[0]) == diskChecksum && !Port_CoopSnapshot_IsMemoryOnly(0));
    assert(!Port_CoopSnapshot_LoadSlot(0) && gRand == 56 && strstr(Port_CoopSnapshot_LastLoadError(), "scene"));
    gPortPlayerStates[0].controlMode = CONTROL_ENABLED;
    /* P2 can start a conversation without locking P1's controls. */
    assert(Port_CoopSnapshot_SavePractice());
    dialogue = true;
    gRand = 57;
    RefuseQuit("dialogue");
    assert(!Port_CoopSnapshot_SaveSlot(0) && strstr(Port_CoopSnapshot_LastSaveError(), "dialogue"));
    assert(!Port_CoopSnapshot_SaveSlot(5) && !Port_CoopSnapshot_SavePractice());
    assert(!Port_CoopSnapshot_LoadSlot(0) && strstr(Port_CoopSnapshot_LastLoadError(), "dialogue"));
    assert(!Port_CoopSnapshot_LoadPractice() && gRand == 57);
    assert(SlotChecksum(&sSlots[0]) == diskChecksum && !Port_CoopSnapshot_IsMemoryOnly(0));
    dialogue = false;
    assert(Port_CoopSnapshot_LoadPractice() && gRand == 56);
    consoleParity = true;
    RefuseQuit("Console-Parity");
    consoleParity = false;
    allowJoin = false;
    RefuseQuit("Enable co-op");
    allowJoin = true;
    object->animPtr = &animationData[0][14];
    RefuseQuit("animation");
    object->animPtr = &animationData[0][8];
    object->kind = PLAYER_ITEM;
    object->id = PLAYER_ITEM_SWORD;
    object->hitbox = (Hitbox*)(gzHeap + sizeof(gzHeap) - sizeof(Hitbox3D));
    for (int coop = 0; coop <= 1; ++coop) {
        gPortCoopState.p2Active = coop;
        RefuseQuit("Finish the attack");
        assert(!Port_CoopSnapshot_LoadSlot(0) && gRand == 56 && strstr(Port_CoopSnapshot_LastLoadError(), "Finish the attack"));
        assert(object->hitbox == (Hitbox*)(gzHeap + sizeof(gzHeap) - sizeof(Hitbox3D)));
        assert(!Port_CoopSnapshot_SaveSlot(0) && !Port_CoopSnapshot_SaveSlot(5) && !Port_CoopSnapshot_SavePractice());
        assert(SlotChecksum(&sSlots[0]) == diskChecksum && !Port_CoopSnapshot_IsMemoryOnly(0));
    }
    object->hitbox = &hitbox;
    object->id = PLAYER_ITEM_BOOMERANG;
    RefuseQuit("using the item");
    object->kind = OBJECT;
    object->id = 12;
    gPortPlayerStates[1].playerInput.playerMacro = (PlayerMacroEntry*)&hitbox;
    RefuseQuit("scripted player");
    gPortPlayerStates[1].playerInput.playerMacro = NULL;
    gPortActiveItems[1][0].field_0x18 = (Entity*)&hitbox;
    RefuseQuit("active item");
    gPortActiveItems[1][0].field_0x18 = NULL;
    gEntityLists[2].first = (Entity*)&hitbox;
    RefuseQuit("objects outside");
    gEntityLists[2].first = (Entity*)&gEntityLists[2];
    object->flags = ENT_SCRIPTED;
    RefuseQuit("scripted object");
    /* A manual or automatic rewind can still use this script in RAM. */
    assert(!Port_CoopSnapshot_SaveSlot(0) && Port_CoopSnapshot_IsMemoryOnly(0));
    assert(!Port_CoopSnapshot_SaveSlot(5) && Port_CoopSnapshot_IsMemoryOnly(5));
    assert(Port_CoopSnapshot_SavePractice());
    gRand = 60;
    assert(Port_CoopSnapshot_LoadSlot(0) && gRand == 56);
    gRand = 61;
    assert(Port_CoopSnapshot_LoadSlot(5) && gRand == 56);
    gRand = 62;
    assert(Port_CoopSnapshot_LoadPractice() && gRand == 56);
    /* A lost or replaced script must not be copied back over gameplay. */
    object->next = NULL;
    gRand = 63;
    Slot live = {0};
    int prepared = prepareCount, backedUp = backupCount;
    assert(Snapshot_Capture(&live));
    assert(!Port_CoopSnapshot_LoadSlot(0) && !Port_CoopSnapshot_LoadSlot(5) && !Port_CoopSnapshot_LoadPractice());
    AssertNoMutation(&live, prepared, backedUp);
    object->next = (Entity*)&gEntityLists[0];
    gEntities[0].scriptContext = &hitbox;
    assert(!Port_CoopSnapshot_LoadSlot(0) && strstr(Port_CoopSnapshot_LastLoadError(), "replaced"));
    gEntities[0].scriptContext = NULL;
    object->flags = 0;
    object->myHeap = &hitbox;
    RefuseQuit("temporary memory");
    assert(!Port_CoopSnapshot_SaveSlot(0) && Port_CoopSnapshot_IsMemoryOnly(0));
    gRand = 64;
    assert(Port_CoopSnapshot_LoadSlot(0) && gRand == 63);
    object->myHeap = NULL;
    assert(!Port_CoopSnapshot_LoadSlot(0) && strstr(Port_CoopSnapshot_LastLoadError(), "gone"));
    DropCache(&sSlots[0]);
    DropCache(&sSlots[5]);
    DropCache(&sPracticeSlot);
    /* All failed saves, including the RAM-only overwrites, kept the
     * previous disk snapshot usable. Cold F6 must leave the game untouched
     * at title, in another room, and after losing a required object. */
    assert(ReadSlotFromDisk(0) && SlotChecksum(&sSlots[0]) == diskChecksum);
    prepared = prepareCount;
    backedUp = backupCount;
    gMain.task = TASK_TITLE;
    assert(Snapshot_Capture(&live) && !Port_CoopSnapshot_LoadSlot(0));
    AssertNoMutation(&live, prepared, backedUp);
    gMain.task = TASK_GAME;
    gRoomControls.room = 9;
    assert(Snapshot_Capture(&live) && !Port_CoopSnapshot_LoadSlot(0));
    AssertNoMutation(&live, prepared, backedUp);
    gRoomControls.room = 0x11;
    object->next = NULL;
    assert(Snapshot_Capture(&live) && !Port_CoopSnapshot_LoadSlot(0));
    AssertNoMutation(&live, prepared, backedUp);
    object->next = (Entity*)&gEntityLists[0];
    assert(Port_CoopSnapshot_LoadSlot(0) && gRand == 55 && !Port_CoopSnapshot_IsMemoryOnly(0));
    assert(Port_CoopSnapshot_SaveBeforeQuit() && !Port_CoopSnapshot_LastSaveError()[0]);
    DropCache(&live);
    DropCache(&sSlots[0]);
    object->hitbox = NULL;
}

static void CheckScopeAndLegacyFiles(void) {
    static const char* suffixes[] = {"quick", "1", "2", "3", "4", "auto_0", "auto_1", "auto_2"};
    char path[128];
    /* Every old slot must survive saving all eight new slots. */
    for (int i = 0; i < NUM_SLOTS; i++) {
        snprintf(path, sizeof(path), "state_%s.bin", suffixes[i]);
        FILE* f = fopen(path, "wb");
        const u32 legacy[] = {MAGIC, i % 2 ? 11 : 7, 0};
        assert(f && fwrite(legacy, sizeof(legacy), 1, f) == 1 && fclose(f) == 0);
        assert(!Port_CoopSnapshot_HasSlot(i) && !Port_CoopSnapshot_SlotTimestamp(i));
        assert(!Port_CoopSnapshot_LoadSlot(i));
        gRand = 100 + i;
        assert(Port_CoopSnapshot_SaveSlot(i));
        u32 actual[3];
        f = fopen(path, "rb");
        assert(f && fread(actual, sizeof(actual), 1, f) == 1 && fgetc(f) == EOF && fclose(f) == 0);
        assert(!memcmp(actual, legacy, sizeof(legacy)));
        snprintf(path, sizeof(path), "state_coop_v13_usa_tmc.sav_%s.bin", suffixes[i]);
        assert(!access(path, F_OK));
    }
    assert(Port_CoopSnapshot_SavePractice());
    profile = "tmc_B.sav";
    assert(!Port_CoopSnapshot_HasPractice() && !Port_CoopSnapshot_LoadPractice());
    for (int i = 0; i < NUM_SLOTS; ++i) {
        assert(!Port_CoopSnapshot_HasSlot(i) && !Port_CoopSnapshot_SlotTimestamp(i));
        assert(!Port_CoopSnapshot_LoadSlot(i));
        gRand = 200 + i;
        assert(Port_CoopSnapshot_SaveSlot(i));
    }
    profile = "tmc.sav";
    for (int i = 0; i < NUM_SLOTS; ++i) {
        assert(Port_CoopSnapshot_HasSlot(i) && Port_CoopSnapshot_SlotTimestamp(i));
        assert(Port_CoopSnapshot_LoadSlot(i) && gRand == 100u + i);
    }
    binding = 123;
    assert(!Port_CoopSnapshot_HasPractice() && !Port_CoopSnapshot_LoadSlot(0));
    gRand = 300;
    assert(Port_CoopSnapshot_SaveSlot(0));
    binding = 124;
    assert(!Port_CoopSnapshot_HasSlot(0) && !Port_CoopSnapshot_LoadSlot(0));
    binding = 0;
    assert(Port_CoopSnapshot_LoadSlot(0) && gRand == 100);
    binding = 123;
    assert(Port_CoopSnapshot_LoadSlot(0) && gRand == 300);
    binding = 0;

    allowJoin = true;
    assert(Port_CoopSnapshot_LoadPractice() && gRand == 107);
    for (int i = 0; i < NUM_SLOTS; ++i) {
        DropCache(&sSlots[i]);
        assert(Port_CoopSnapshot_LoadSlot(i) && gRand == 100u + i);
        DropCache(&sSlots[i]);
    }
    DropCache(&sPracticeSlot);
}

static void CheckDisabledCoop(void) {
    gPortCoopState.p2Active = 1;
    gRand = 10;
    assert(Port_CoopSnapshot_SaveSlot(0) && Port_CoopSnapshot_SavePractice());
    allowJoin = false;
    gPortCoopState.p2Active = 0;
    gRand = 12;
    int count = prepareCount;
    assert(!Port_CoopSnapshot_LoadSlot(0) && !Port_CoopSnapshot_LoadPractice());
    DropCache(&sSlots[0]);
    assert(!Port_CoopSnapshot_LoadSlot(0));
    assert(!gPortCoopState.p2Active && gRand == 12 && count == prepareCount);
    assert(Port_CoopSnapshot_SaveSlot(1));
    gRand = 15;
    assert(Port_CoopSnapshot_LoadSlot(1) && gRand == 12);
    allowJoin = true;
    assert(Port_CoopSnapshot_LoadSlot(0) && gPortCoopState.p2Active && gRand == 10);
    DropCache(&sSlots[0]);
    DropCache(&sSlots[1]);
    DropCache(&sPracticeSlot);
}

static void CheckInvalidFiles(void) {
    /* Moving a perfectly good save under a different profile name must
     * not make it compatible. */
    assert(rename(TEST_QUICK, PROFILE_B_QUICK) == 0);
    profile = "tmc_B.sav";
    assert(!Port_CoopSnapshot_HasSlot(0) && !Port_CoopSnapshot_SlotTimestamp(0) && !Port_CoopSnapshot_LoadSlot(0));
    profile = "tmc.sav";
    assert(rename(PROFILE_B_QUICK, TEST_QUICK) == 0);
    struct stat st;
    assert(!stat(TEST_QUICK, &st));
    FILE* f = fopen(TEST_QUICK, "r+b");
    assert(f && fseek(f, -1, SEEK_END) == 0);
    int last = fgetc(f);
    assert(last != EOF && fseek(f, -1, SEEK_END) == 0);
    assert(fputc(last ^ 1, f) != EOF && fclose(f) == 0);
    int count = prepareCount;
    gRand = 42;
    assert(!Port_CoopSnapshot_LoadSlot(0));
    assert(!truncate(TEST_QUICK, st.st_size - 1));
    assert(!Port_CoopSnapshot_HasSlot(0) && !Port_CoopSnapshot_SlotTimestamp(0) && !Port_CoopSnapshot_LoadSlot(0));
    assert(!truncate(TEST_QUICK, 0));
    assert(!Port_CoopSnapshot_HasSlot(0) && !Port_CoopSnapshot_LoadSlot(0));
    assert(count == prepareCount && gRand == 42);
}

static void CheckColdRoom(void) {
    Slot slot = {0};
    Hitbox oldHitbox = {0}, newHitbox = {0};
    Entity* object = &gEntities[0].base;
    gMain.task = TASK_GAME;
    gMain.state = GAMETASK_MAIN;
    gMain.substate = GAMEMAIN_UPDATE;
    gRoomControls.area = 0x48;
    gRoomControls.room = 0x11;
    gPortPlayerEntities[0].base.next = object;
    object->next = (Entity*)&gEntityLists[0];
    object->kind = OBJECT;
    object->id = 12;
    object->hitbox = &oldHitbox;
    object->spriteIndex = 42;
    object->animIndex = 1;
    object->animPtr = &animationData[0][8];
    allowJoin = true;
    gRand = 41;
    gPortPossibleInteractions[0].currentObject = (InteractableObject*)&oldHitbox;
    gPortPossibleInteractions[0].isUpdated = 1;
    gPortPossibleInteractions[0].currentIndex = 0xff;
    assert(Snapshot_Capture(&slot));
    slot.fromDisk = 1;
    assetGeneration = 1;
    object->hitbox = &newHitbox;
    object->animPtr = NULL;
    gRand = 99;
    gRoomControls.room = 9;
    int count = prepareCount;
    assert(!Snapshot_Restore(&slot) && prepareCount == count && gRand == 99);
    assert(object->hitbox == &newHitbox && !object->animPtr && gRoomControls.room == 9);
    gRoomControls.room = 0x11;
    object->id = 13;
    assert(!Snapshot_Restore(&slot) && prepareCount == count && object->id == 13);
    object->id = 12;
    assert(Snapshot_Restore(&slot) && gRand == 41);
    assert(gPortPossibleInteractions[0].currentObject == &gNoInteraction && !gPortPossibleInteractions[0].isUpdated);
    assert(object->hitbox == &newHitbox && object->animPtr == &animationData[1][8]);
    /* A cursor that cannot supply a complete frame must fail before copying. */
    object->animPtr = &animationData[1][14];
    assert(Snapshot_Capture(&slot));
    slot.fromDisk = 1;
    gRand = 99;
    assert(!Snapshot_Restore(&slot) && gRand == 99);
    /* A fired arrow uses static orientation data, independent of anything
     * that happens to occupy its pool index after restarting the game. */
    object->animPtr = &animationData[1][8];
    object->kind = PLAYER_ITEM;
    object->id = PLAYER_ITEM_BOW;
    object->type = object->action = 1;
    for (int direction = 0; direction < 8; direction += 2) {
        object->animationState = direction;
        object->hitbox = &oldHitbox;
        assert(Snapshot_Capture(&slot));
        slot.fromDisk = 1;
        object->next = NULL;
        object->hitbox = NULL;
        assert(Snapshot_Restore(&slot));
        assert(object->next && object->hitbox == &arrowHitboxes[(direction >> 1) & 1]);
    }
    object->animationState = 8;
    assert(Snapshot_Capture(&slot));
    slot.fromDisk = 1;
    object->hitbox = &newHitbox;
    assert(!Snapshot_Restore(&slot) && object->hitbox == &newHitbox);
    free(slot.snapshot);
}

int main(void) {
    /* This fixture writes synthetic legacy files too. Refuse to run in
     * a directory containing anyone's existing snapshots. */
    DIR* dir = opendir(".");
    assert(dir);
    struct dirent* entry;
    while ((entry = readdir(dir)) != NULL)
        assert(strncmp(entry->d_name, "state_", 6) != 0);
    closedir(dir);
    gMain.task = TASK_GAME;
    gMain.state = GAMETASK_MAIN;
    gMain.substate = GAMEMAIN_UPDATE;
    Slot s = {0};
    Entity* saved = &gEntities[0].base;
    for (int i = 0; i < 9; ++i)
        gEntityLists[i].first = gEntityLists[i].last = (Entity*)&gEntityLists[i];
    gEntityLists[0].first = gEntityLists[0].last = saved;
    saved->next = saved->prev = (Entity*)&gEntityLists[0];
    gEntCount = 1;
    gManagerCount = 2;
    memcpy(gEntityListsBackup, gEntityLists, sizeof(gEntityLists));
    gActiveItems[0].priority = 3;
    gPortCoopState.p2Active = 1;
    gPortCoopState.health[1] = 24;
    PortCoopItemState items = {.equip = {9, 11}, .savedP1 = {1, 2}, .slot = 1, .swapped = 1, .menuP2 = 2,
                               .menuWait = 45};
    gPortCoopItems = items;
    gPortActiveItems[1][0].priority = 4;
    gPortPlayerEntities[1].base.parent = saved;
    assert(Snapshot_Capture(&s));
    gEntityLists[0].first = gEntityLists[0].last = &gEntities[1].base;
    gEntCount = 20;
    gManagerCount = 0;
    memset(gEntityListsBackup, 0, sizeof(gEntityListsBackup));
    memset(gPortActiveItems, 0, sizeof(gPortActiveItems));
    memset(&gPortCoopState, 0, sizeof(gPortCoopState));
    gPortPlayerEntities[1].base.parent = NULL;
    assert(Snapshot_Restore(&s));
    assert(gEntityLists[0].first == saved && gEntityLists[0].last == saved);
    assert(saved->next == (Entity*)&gEntityLists[0] && saved->prev == (Entity*)&gEntityLists[0]);
    assert(gEntCount == 1 && gManagerCount == 2);
    assert(gEntityListsBackup[0].first == saved);
    assert(gActiveItems[0].priority == 3);
    assert(gPortCoopState.p2Active && gPortCoopState.health[1] == 24);
    assert(prepareCount && !memcmp(&items, &gPortCoopItems, sizeof(items)));
    assert(gPortActiveItems[1][0].priority == 4);
    assert(gPortPlayerEntities[1].base.parent == saved);
    free(s.snapshot);

    /* Simulate a previous process's addresses without ever dereferencing
     * them. Disk load must relocate nodes, sentinels and player references. */
    const uintptr_t delta = (uintptr_t)0x1000000000ULL;
#define OLD(ptr) ((Entity*)((uintptr_t)(ptr) + delta))
    for (int i = 0; i < 9; ++i)
        gEntityLists[i].first = gEntityLists[i].last = OLD(&gEntityLists[i]);
    gEntityLists[0].first = gEntityLists[0].last = OLD(saved);
    saved->next = saved->prev = OLD(&gEntityLists[0]);
    saved->parent = OLD(&gPlayerEntity);
    saved->child = OLD(&gPortPlayerEntities[1]);
    gPortPlayerEntities[1].base.parent = OLD(saved);
    gPlayerClones[0] = OLD(&gAuxPlayerEntities[0]);
    gAuxPlayerEntities[0].base.parent = OLD(saved);
    gCarriedEntity.unk_8 = OLD(saved);
    gRoomControls.camera_target = OLD(saved);
    memcpy(gEntityListsBackup, gEntityLists, sizeof(gEntityLists));
    assert(Snapshot_Capture(&sSlots[0]));
    for (size_t i = 0; i < NUM_REGIONS; ++i)
        sSlots[0].saved_bases[i] += delta;
    assert(WriteSlotToDisk(0, &sSlots[0]));
    free(sSlots[0].snapshot);
    memset(&sSlots[0], 0, sizeof(sSlots[0]));
    assert(ReadSlotFromDisk(0));
    assert(Snapshot_Restore(&sSlots[0]));
    assert(gEntityLists[0].first == saved && gEntityLists[0].last == saved);
    assert(saved->next == (Entity*)&gEntityLists[0]);
    assert(saved->prev == (Entity*)&gEntityLists[0]);
    assert(saved->parent == &gPlayerEntity.base);
    assert(hitboxesRestored == 3 && gPortCurPlayerEntity == &gPortPlayerEntities[0]);
    assert(saved->child == &gPortPlayerEntities[1].base);
    assert(gPortPlayerEntities[1].base.parent == saved);
    assert(gEntityLists[1].first == (Entity*)&gEntityLists[1]);
    assert(gEntityListsBackup[0].first == saved);
    assert(gPlayerClones[0] == &gAuxPlayerEntities[0].base);
    assert(gAuxPlayerEntities[0].base.parent == saved);
    assert(gCarriedEntity.unk_8 == saved);
    assert(gRoomControls.camera_target == saved);
    /* Re-saving a disk-loaded slot must replace its old address metadata. */
    assert(Snapshot_Capture(&sSlots[0]));
    assert(sSlots[0].saved_bases[0] == (uintptr_t)gEwram);
    assert(Snapshot_Restore(&sSlots[0]));
    assert(saved->next == (Entity*)&gEntityLists[0]);
    free(sSlots[0].snapshot);
    memset(&sSlots[0], 0, sizeof(sSlots[0]));
    CheckFailedOverwrite();
    free(sSlots[0].snapshot);
    memset(&sSlots[0], 0, sizeof(sSlots[0]));
    FILE* f = fopen(TEST_QUICK, "r+b");
    const u32 oldVersion = 6;
    assert(f && fseek(f, sizeof(u32), SEEK_SET) == 0);
    assert(fwrite(&oldVersion, sizeof(oldVersion), 1, f) == 1);
    fclose(f);
    assert(!ReadSlotFromDisk(0));
    assert(!Port_CoopSnapshot_HasSlot(0) && !Port_CoopSnapshot_SlotTimestamp(0));
    assert(!remove(TEST_QUICK));
    CheckScopeAndLegacyFiles();
    CheckDisabledCoop();
    CheckInvalidFiles();
    CheckPriorityRewind();
    CheckManagerRewind();
    CheckHintRewind();
    assert(!resumeCount);
    CheckBackgroundRewind();
    CheckTileRewind();
    CheckV12Fallback();
    CheckQuitPreflight();
    CheckColdRoom();
    return 0;
}
