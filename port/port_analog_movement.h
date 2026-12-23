#ifndef PORT_ANALOG_MOVEMENT_H
#define PORT_ANALOG_MOVEMENT_H

#include <stdbool.h>
#include "port_types.h"

/* Poll once per Port_UpdateInput. A masked frame cancels both sticks
 * independently until each returns to neutral. */
void Port_AnalogMovement_Poll(bool masked);
/* Active-high GBA direction for menu navigation or joining. */
u16 Port_AnalogMovement_Buttons(unsigned player);
/* Apply the current player's 32-way movement in UpdatePlayerInput. */
bool Port_AnalogMovement_Apply(u32* heldInputOut, u32* directionOut);

#endif
