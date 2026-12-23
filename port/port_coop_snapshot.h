#ifndef PORT_COOP_SNAPSHOT_H
#define PORT_COOP_SNAPSHOT_H

#include "port_types.h"

/* Transient equipment and pause-menu state. The cache of on-disk co-op
 * slots belongs to the active profile and must never be rewound with it. */
typedef struct {
    unsigned char equip[2], savedP1[2];
    int slot, swapped, menuP2, menuWait;
} PortCoopItemState;

#ifdef __cplusplus
extern "C" {
#endif

extern PortCoopItemState gPortCoopItems;
void Port_CoopItems_PrepareRestore(void);

/* Only the opt-in co-op backend knows the extended snapshot layout.
 * The original v7 codec keeps its own slots and file names. */
int Port_CoopSnapshot_SaveSlot(int slot);
int Port_CoopSnapshot_LoadSlot(int slot);
int Port_CoopSnapshot_HasSlot(int slot);
int Port_CoopSnapshot_SavePractice(void);
int Port_CoopSnapshot_LoadPractice(void);
int Port_CoopSnapshot_HasPractice(void);
u64 Port_CoopSnapshot_SlotTimestamp(int slot);
int Port_CoopSnapshot_SaveBeforeQuit(void);
int Port_CoopSnapshot_IsMemoryOnly(int slot);
const char* Port_CoopSnapshot_LastSaveError(void);
const char* Port_CoopSnapshot_LastLoadError(void);
int Port_CoopSnapshot_CanAutoSave(void);
int Port_CoopSnapshot_AutoSave(int slot);
const char* Port_QuickSave_LastLoadError(void);
const char* Port_QuickSave_LastSaveError(void);

/* A quit action may only proceed after a restartable disk snapshot has
 * replaced slot 0. A normal F5 can also leave a temporary rewind point. */
int Port_QuickSave_SaveBeforeQuit(void);
int Port_QuickSave_IsMemoryOnly(int slot);

/* Consume the selected floor once as the pause screen is rebuilt. */
int Port_QuickSave_TakeDungeonFloor(void);

#ifdef __cplusplus
}
#endif

#endif
