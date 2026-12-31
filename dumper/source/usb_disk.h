// SPDX-License-Identifier: MIT
// Reads and writes blocks of a USB drive with SCSI commands, and finds its exFAT volume.
#pragma once

#include <stdbool.h>
#include <stdint.h>

// The two pipes of the drive. On the console they are hsSend and hsReceive.
typedef struct {
    bool (*send)(const void *data, uint32_t size, uint32_t urb);
    bool (*receive)(void *data, uint32_t size, uint32_t urb, uint32_t *got);
    uint32_t most;  // the largest size either takes
} Pipes;

typedef struct {
    char name[32];
    uint32_t block_size, block_count;
    uint64_t volume, volume_count;  // the exFAT volume, in blocks
} DiskInfo;

// Says why in problem if it fails.
bool diskOpen(const Pipes *pipes, DiskInfo *out, const char **problem);
// Block numbers are the volume's, and nothing outside of the volume is ever written.
bool diskRead(uint64_t block, void *data, uint32_t count);
bool diskWrite(uint64_t block, const void *data, uint32_t count);
// Has the drive write what it still has in its cache.
bool diskFlush(void);
