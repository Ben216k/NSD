// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NACP_SIZE 0x4000

// A game's name and version from its control.nacp, in ASCII and fit for a file name. name is empty if none of its titles can be written
// in ASCII.
void nameFromNacp(const uint8_t nacp[NACP_SIZE], char name[128], char version[32]);

// If a control.nacp has another for players who own an add-on, the add-on's index, or 0. which counts from 0; the other one is in
// /Acd_<which + 1>/. It is how a Switch 2 Edition gets its own name.
uint32_t nacpAlternative(const uint8_t nacp[NACP_SIZE], unsigned which);
