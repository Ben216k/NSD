// SPDX-License-Identifier: MIT
// The console's USB host service, for one mass-storage drive.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HS_URB_MOST 0x10000u  // a transfer must not cross a multiple of 64 KiB
#define HS_URBS_MOST 4u
#define HS_DATA_SIZE (HS_URB_MOST * HS_URBS_MOST)

typedef struct {
    uint32_t id;
    uint16_t vid, pid;
    uint8_t speed;  // as the service gives it. 1 on a USB 3 drive
    uint8_t in, out;
    uint16_t in_packet, out_packet;  // 512 on USB 2, 1024 on USB 3
} HsDrive;

// The result is 0x615 if other programs have all of the sessions.
uint32_t hsOpen(void);
void hsClose(void);
// Takes the drive that is plugged in: 1 if it did, 0 if there is none yet, -1 if it can't be used. Only one is ever taken.
int hsTake(HsDrive *out);
// Each moves size bytes in transfers of at most urb bytes, all of them posted together. size is at most HS_DATA_SIZE.
bool hsSend(const void *data, uint32_t size, uint32_t urb);
bool hsReceive(void *data, uint32_t size, uint32_t urb, uint32_t *got);
