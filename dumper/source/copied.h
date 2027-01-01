// SPDX-License-Identifier: MIT
// What copy32 copied to the SD card in a 32-bit program: its updated RomFS and its updated manual.
#pragma once

#include "../../lib/nsd.h"

// Opens it and checks the manual's checksum. False if copy32 didn't finish.
bool copiedOpen(void);
void copiedClose(void);
// The program it is of, or 0 if none is open.
uint64_t copiedProgram(void);
bool copiedRomFs(NsdSource *image);
// Builds the manual's image, which the caller frees.
bool copiedManual(uint8_t **image, uint64_t *size);
// Reads all of the RomFS and compares its checksum. step is called often, and false from it stops.
bool copiedIntact(bool (*step)(uint64_t done, uint64_t total));
// Writes copy32's log to this program's.
void copiedLog(void);
void copiedDelete(void);
