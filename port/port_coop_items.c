/*
 * port/port_coop_items.c — coop player 2's own A/B items.
 *
 * Both players share one inventory (gSave); each has its own A/B choice.
 * Player 1's lives in the save as always (gSave.stats.equipped). Player 2's
 * lives here and in one .coop sidecar per .sav profile — the save
 * format is untouched. While player 2's code runs (port_coop.c EnterP2 /
 * LeaveP2) its choice is swapped into gSave.stats.equipped, so every item
 * site reads player 2's items with no change in src/; ammo and bombs come
 * from the shared counts.
 *
 * Choosing: player 2 has its own Start. Pressed in play, it opens the game's
 * own pause menu in "player 2 mode": the menu is driven by player 2's buttons
 * (port_bios.c), shows and edits player 2's A/B (its choice stays in
 * gSave.stats.equipped while the menu is open) and names items from the
 * ROM. On close player 1's choice is put back. Saving from that menu writes
 * player 1's choice into the save file (Port_CoopItems_PrepareSave).
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "global.h"
#include "main.h"
#include "game.h"
#include "item.h"
#include "save.h"
#include "player.h"
#include "port_coop.h"

#include "port_coop_snapshot.h"
#include "port_coop_save.h"
#include "port_save.h"

/* v3: per save slot — was player 2 in the game when the slot was saved,
 * its A/B and its health (separate hearts). v2 lacked the health; v1 held
 * one A/B pair, read as slot 1's. */
static const char kMagic[6] = { 'T', 'M', 'C', 'O', 'P', '3' };
static const char kMagicV2[6] = { 'T', 'M', 'C', 'O', 'P', '2' };
static const char kMagicV1[6] = { 'T', 'M', 'C', 'O', 'P', '1' };
#define COOP_SLOTS 3

typedef struct {
    u8 joined;
    u8 equip[2];
    u8 health; /* 0 = full */
} CoopSlot;
typedef struct {
    char magic[6];
    CoopSlot slots[COOP_SLOTS];
} CoopFile;
_Static_assert(sizeof(CoopFile) == PORT_COOP_IMAGE_SIZE, "co-op file layout changed");
static const CoopSlot kEmpty = { 0, { 0xff, 0xff }, 0 };
static CoopSlot sSlots[COOP_SLOTS];
static CoopFile sPending;
static int sPendingSlot = -1;
static int sLoaded, sUnreadable;
static char sPath[PORT_COOP_PATH_SIZE];
PortCoopItemState gPortCoopItems = { .slot = -1 };

static int CurrentSlot(void) {
    const int slot = gSaveHeader->saveFileId;
    return slot >= 0 && slot < COOP_SLOTS ? slot : 0;
}

static int ValidSlot(const CoopSlot* slot) {
    if (slot->joined > 1 || slot->health > 160)
        return 0;
    if (slot->equip[0] == 0xff && slot->equip[1] == 0xff)
        return 1;
    return slot->equip[0] <= ITEM_BOTTLE4 && slot->equip[1] <= ITEM_BOTTLE4;
}

/* Parse into a temporary image. Preserve malformed and newer files. */
static int ReadSlots(void) {
    FILE* f = fopen(sPath, "rb");
    if (!f)
        return errno == ENOENT;
    unsigned char bytes[sizeof(CoopFile) + 1];
    size_t n = fread(bytes, 1, sizeof(bytes), f);
    int ok = !ferror(f);
    if (fclose(f) != 0 || !ok)
        return 0;
    CoopSlot decoded[COOP_SLOTS];
    memcpy(decoded, sSlots, sizeof(decoded));
    if (n == sizeof(CoopFile) && memcmp(bytes, kMagic, 6) == 0) {
        memcpy(decoded, bytes + 6, sizeof(decoded));
    } else if (n == 15 && memcmp(bytes, kMagicV2, 6) == 0) {
        for (int i = 0; i < COOP_SLOTS; ++i)
            memcpy(&decoded[i], bytes + 6 + 3 * i, 3);
    } else if (n == 8 && memcmp(bytes, kMagicV1, 6) == 0) {
        memcpy(decoded[0].equip, bytes + 6, 2);
    } else {
        return 0;
    }
    for (int i = 0; i < COOP_SLOTS; ++i)
        if (!ValidSlot(&decoded[i]))
            return 0;
    memcpy(sSlots, decoded, sizeof(decoded));
    return 1;
}

static void EnsureProfile(void) {
    char path[PORT_COOP_PATH_SIZE];
    Port_Save_CoopPath(path);
    if (sLoaded && strcmp(path, sPath) == 0)
        return;
    sLoaded = 1;
    strcpy(sPath, path);
    gPortCoopItems = (PortCoopItemState){ .slot = -1 };
    for (int i = 0; i < COOP_SLOTS; ++i)
        sSlots[i] = kEmpty;
    sUnreadable = !ReadSlots();
    if (sUnreadable)
        fprintf(stderr, "[coop] Cannot read %s. Preserving original file.\n", sPath);
}

void Port_CoopItems_PrepareRestore(void) {
    EnsureProfile();
}

void Port_CoopItems_ActivateSlot(void) {
    /* Even reloading this same slot must discard unsaved equipment edits. */
    gPortCoopItems = (PortCoopItemState){ .slot = -1 };
    sLoaded = 0;
}

/* Only shared equipment changes propagate. A lantern toggle, a bottle
 * changing contents or a manual A/B choice never changes the other pair. */
static int ReplacesEquippedItem(u8 old, unsigned item) {
    switch (old) {
        case ITEM_SMITH_SWORD:
        case ITEM_GREEN_SWORD:
        case ITEM_RED_SWORD:
        case ITEM_BLUE_SWORD:
            return item > old && item <= ITEM_FOURSWORD && item != ITEM_UNUSED_SWORD;
        case ITEM_BOMBS: return item == ITEM_REMOTE_BOMBS;
        case ITEM_REMOTE_BOMBS: return item == ITEM_BOMBS;
        case ITEM_BOOMERANG: return item == ITEM_MAGIC_BOOMERANG;
        case ITEM_MAGIC_BOOMERANG: return item == ITEM_BOOMERANG;
        case ITEM_BOW: return item == ITEM_LIGHT_ARROW;
        case ITEM_SHIELD: return item == ITEM_MIRROR_SHIELD;
        default: return 0;
    }
}

/* A solo session may have upgraded the shared inventory while preserving
 * the old .coop file. Keep the saved button, even for a reverse trade. */
static u8 RestoredItem(u8 old) {
    /* A shared inventory can contain both sides of a reversible trade. Never flip a
     * still-valid choice just because the other version is also present. */
    if ((old == ITEM_BOMBS || old == ITEM_REMOTE_BOMBS || old == ITEM_BOOMERANG || old == ITEM_MAGIC_BOOMERANG) &&
        GetInventoryValue(old) == 1)
        return old;
    for (int item = ITEM_MIRROR_SHIELD; item >= ITEM_GREEN_SWORD; --item)
        if (ReplacesEquippedItem(old, item) && GetInventoryValue(item) == 1)
            return item;
    return old;
}

/* Player 2's A/B for the save slot in play (switching files switches them). */
static void Load(void) {
    const int slot = CurrentSlot();
    EnsureProfile();
    if (slot == gPortCoopItems.slot)
        return;
    gPortCoopItems.slot = slot;
    if (sSlots[slot].equip[0] == 0xff && sSlots[slot].equip[1] == 0xff) {
        /* Never chosen for this file: start with player 1's choice. */
        gPortCoopItems.equip[0] = gSave.stats.equipped[SLOT_A];
        gPortCoopItems.equip[1] = gSave.stats.equipped[SLOT_B];
    } else {
        gPortCoopItems.equip[0] = RestoredItem(sSlots[slot].equip[0]);
        gPortCoopItems.equip[1] = RestoredItem(sSlots[slot].equip[1]);
    }
}

/* The collecting player can own either pair. Keep the existing button
 * ahead of a free one, but leave normal first-item placement to the game. */
int Port_CoopItems_ApplyUpgrade(unsigned item) {
    if (!Port_Coop_IsP2Active() || item < ITEM_GREEN_SWORD || item > ITEM_MIRROR_SHIELD)
        return 0;
    Load();
    u8* other = gPortCoopItems.swapped || gPortCoopItems.menuP2 ? gPortCoopItems.savedP1 : gPortCoopItems.equip;
    for (int i = 0; i < 2; ++i)
        if (ReplacesEquippedItem(other[i], item))
            other[i] = item;
    for (int i = 0; i < 2; ++i) {
        if (ReplacesEquippedItem(gSave.stats.equipped[i], item)) {
            ForceEquipItem(item, i);
            return 1;
        }
    }
    return 0;
}

/* Was player 2 in the game when this save slot was last saved? */
int Port_CoopItems_SlotJoined(void) {
    EnsureProfile();
    return sSlots[CurrentSlot()].joined;
}

/* Player 2's health when this save slot was last saved (0 = full). */
int Port_CoopItems_SlotHealth(void) {
    EnsureProfile();
    return sSlots[CurrentSlot()].health;
}

/* Is item (as stored in an equip slot) still owned? Bottles and the
 * lantern change id with their contents / state, so they count by kind. */
static int Owned(u8 item) {
    if (item > ITEM_BOTTLE4)
        return 0;
    if (item == ITEM_NONE)
        return 1;
    if (item == ITEM_LANTERN_ON)
        item = ITEM_LANTERN_OFF;
    return GetInventoryValue(item) == 1;
}

/* An enemy or collision can select its victim without swapping A/B.
 * Only use ResetLantern's normal equipment path when the buttons in
 * gSave belong to that victim. Leave the other player's light alone. */
int Port_CoopItems_ResetStoredLantern(void) {
    const int p2 = Port_Coop_CurrentPlayer() == 1;
    if (p2 == !!(gPortCoopItems.swapped || gPortCoopItems.menuP2))
        return 0;
    u8* stored = p2 ? gPortCoopItems.equip : gPortCoopItems.savedP1;
    for (int i = 0; i < 2; i++)
        if (stored[i] == ITEM_LANTERN_ON)
            stored[i] = ITEM_LANTERN_OFF;
    return 1;
}

void Port_CoopItems_Enter(void) {
    Load();
    if (gPortCoopItems.swapped || gPortCoopItems.menuP2)
        return;
    gPortCoopItems.swapped = 1;
    gPortCoopItems.savedP1[0] = gSave.stats.equipped[SLOT_A];
    gPortCoopItems.savedP1[1] = gSave.stats.equipped[SLOT_B];
    /* The ocarina warps the whole party (world event): player 1's. On
     * player 2's buttons it stays inert. */
    gSave.stats.equipped[SLOT_A] = Owned(gPortCoopItems.equip[0]) && gPortCoopItems.equip[0] != ITEM_OCARINA ? gPortCoopItems.equip[0] : ITEM_NONE;
    gSave.stats.equipped[SLOT_B] = Owned(gPortCoopItems.equip[1]) && gPortCoopItems.equip[1] != ITEM_OCARINA ? gPortCoopItems.equip[1] : ITEM_NONE;
}

void Port_CoopItems_Leave(void) {
    if (!gPortCoopItems.swapped || gPortCoopItems.menuP2)
        return; /* player 2's menu keeps player 2's choice in place */
    gPortCoopItems.swapped = 0;
    /* Keep what player 2's code changed (lantern on/off, emptied bottle);
     * an inert ocarina slot stays the ocarina. */
    if (gPortCoopItems.equip[0] != ITEM_OCARINA)
        gPortCoopItems.equip[0] = gSave.stats.equipped[SLOT_A];
    if (gPortCoopItems.equip[1] != ITEM_OCARINA)
        gPortCoopItems.equip[1] = gSave.stats.equipped[SLOT_B];
    gSave.stats.equipped[SLOT_A] = gPortCoopItems.savedP1[0];
    gSave.stats.equipped[SLOT_B] = gPortCoopItems.savedP1[1];
}

/* InitPauseMenu hook (src/player.c CheckInitPauseMenu): player 2 pressed its
 * Start during its own update. */
void Port_CoopItems_OnPauseMenuOpen(void) {
    if (Port_Coop_CurrentPlayer() != 1 || !gPortCoopItems.swapped)
        return;
    gPortCoopItems.menuP2 = 1;
    gPortCoopItems.menuWait = 60;
}

int Port_CoopItems_MenuIsP2(void) {
    return gPortCoopItems.menuP2 != 0;
}

/* Once per frame (Port_Coop_FrameTick, between frames): notice the menu
 * starting and closing; on close store player 2's pick, restore player 1's. */
void Port_CoopItems_FrameTick(void) {
    const int inGame = gMain.task == TASK_GAME && gMain.state == GAMETASK_MAIN && gMain.substate == GAMEMAIN_UPDATE;
    if (!gPortCoopItems.menuP2)
        return;
    if (gPortCoopItems.menuP2 == 1) {
        if (!inGame) {
            gPortCoopItems.menuP2 = 2; /* the menu took over */
        } else if (--gPortCoopItems.menuWait <= 0) {
            gPortCoopItems.menuP2 = 2; /* never opened: close it out below */
        } else {
            return;
        }
    }
    if (!inGame && gMain.task == TASK_GAME)
        return; /* still in the menu */
    gPortCoopItems.menuP2 = 0;
    gPortCoopItems.swapped = 0;
    gPortCoopItems.equip[0] = gSave.stats.equipped[SLOT_A];
    gPortCoopItems.equip[1] = gSave.stats.equipped[SLOT_B];
    gSave.stats.equipped[SLOT_A] = gPortCoopItems.savedP1[0];
    gSave.stats.equipped[SLOT_B] = gPortCoopItems.savedP1[1];
    /* Like P1, commit gear only when the actual game is saved. */
}

/* Prepare the sidecar alongside the exact EEPROM slot being written.
 * Only publish it to the cache after both files are committed. */
int Port_CoopItems_PrepareSave(unsigned index, int source, const SaveFile* in, SaveFile* out) {
    if (index >= COOP_SLOTS || source >= COOP_SLOTS)
        return 0;
    EnsureProfile();
    sPendingSlot = -1;
    CoopSlot next = sSlots[index];
    if (in)
        *out = *in;
    if (source == PORT_COOP_CLEAR) {
        next = kEmpty;
    } else if (source >= 0) {
        next = sSlots[source];
    } else if ((gMain.task == TASK_GAME || gMain.task == TASK_GAMEOVER || gMain.task == TASK_STAFFROLL) &&
               Port_Coop_IsP2Active()) {
        Load();
        next.joined = 1;
        next.health = Port_Coop_P2SavedHealth();
        if (gPortCoopItems.swapped || gPortCoopItems.menuP2) {
            memcpy(next.equip, in->stats.equipped, 2);
            memcpy(out->stats.equipped, gPortCoopItems.savedP1, 2);
        } else {
            memcpy(next.equip, gPortCoopItems.equip, 2);
        }
    } else {
        /* File options, recovery and solo sessions preserve any partner. */
        return 1;
    }
    if (sUnreadable || !ValidSlot(&next))
        return 0;
    if (memcmp(&next, &sSlots[index], sizeof(next)) == 0)
        return 1;
    memcpy(sPending.magic, kMagic, sizeof(kMagic));
    memcpy(sPending.slots, sSlots, sizeof(sSlots));
    sPending.slots[index] = next;
    if (!Port_Save_StageCoop((const unsigned char*)&sPending))
        return 0;
    sPendingSlot = (int)index;
    return 1;
}

void Port_CoopItems_FinishSave(int ok, int fileOperation) {
    if (ok && sPendingSlot >= 0) {
        sSlots[sPendingSlot] = sPending.slots[sPendingSlot];
        if (fileOperation && gPortCoopItems.slot == sPendingSlot)
            gPortCoopItems.slot = -1;
    }
    sPendingSlot = -1;
}

unsigned char Port_CoopItems_Equipped(int slot) {
    Load();
    if (slot != 0 && slot != 1)
        return 0;
    if (gPortCoopItems.swapped || gPortCoopItems.menuP2)
        return gSave.stats.equipped[slot]; /* player 2's are in place */
    return Owned(gPortCoopItems.equip[slot]) ? gPortCoopItems.equip[slot] : ITEM_NONE;
}
