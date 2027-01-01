#ifndef AVALANCHE_MTK_BLUETOOTH_H
#define AVALANCHE_MTK_BLUETOOTH_H
#include "system.h"
bool mtk_bluetooth_match(unsigned vendor, unsigned product);
bool mtk_bluetooth_start(unsigned slot);
#endif
