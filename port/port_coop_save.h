#ifndef PORT_COOP_SAVE_H
#define PORT_COOP_SAVE_H

#include "save.h"

enum { PORT_COOP_CLEAR = -2, PORT_COOP_GAME = -1 };

void Port_CoopItems_ActivateSlot(void);
int Port_CoopItems_PrepareSave(unsigned index, int source, const SaveFile* in, SaveFile* out);
void Port_CoopItems_FinishSave(int ok, int fileOperation);
SaveResult Port_HandleFileSave(int source);

#endif
