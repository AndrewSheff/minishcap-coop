#ifndef PORT_COOP_SNAPSHOT_H
#define PORT_COOP_SNAPSHOT_H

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

#ifdef __cplusplus
}
#endif

#endif
