/* User-editable roger beep. Licensed under the Apache License, Version 2.0. */
#ifndef APP_ROGER_H
#define APP_ROGER_H

#include "../driver/bk4819.h"

void APP_RunRogerEditor(void);
void ROGER_PlayOnAir(BK4819_FilterBandwidth_t Bandwidth);

#endif
