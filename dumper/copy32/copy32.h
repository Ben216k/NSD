// SPDX-License-Identifier: MIT
// What nsd-dump and copy32 tell each other. hbloader is 64-bit and can't run in a 32-bit program. copy32 runs there as the program's rtld.
// It copies what only that program can read to the SD card and restarts the game as another program.
#pragma once

#include <stdint.h>

#define COPY32_IN "/switch/nsd-dump/copy.in"          // a Copy32In
#define COPY32_LOG "/switch/nsd-dump/copy.txt"        // a line for each step
#define COPY32_OUT "/switch/nsd-dump/copy.out"        // a Copy32Out. Its file is written after the others
#define COPY32_LOADER "/switch/nsd-dump/copy.loader"  // the hbloader that copy32 puts in its own place
#define COPY32_ROMFS "/switch/nsd-dump/copy.romfs"    // the updated RomFS
#define COPY32_MANUAL "/switch/nsd-dump/copy.manual"  // the updated manual's files: a Copy32Entry and the data for each

#define COPY32_MAGIC 0x3233504Fu

typedef struct {
    uint32_t magic;
    uint32_t next;     // the index of the program to restart the game as
    uint64_t program;  // the program copy32 runs in
    uint32_t manual;   // whether it has an updated manual
    char rtld[108];    // the path of copy32 on the SD card
} Copy32In;

typedef struct {
    uint32_t magic;
    uint32_t manual;  // whether the manual was copied
    uint64_t program, romfs_size, manual_size;
    uint32_t romfs_sum[2], manual_sum[2];
} Copy32Out;

#define COPY32_FOLDER 0xFFFFFFFFu

typedef struct {
    char path[0x308];
    uint32_t size;  // or COPY32_FOLDER
    uint32_t unused;
} Copy32Entry;

// A checksum of data in order. Every piece but the last has to be a multiple of 4 bytes.
static inline void copy32Sum(uint32_t sum[2], const void *data, uint32_t size) {
    const uint32_t *word = (const uint32_t *)data;
    uint32_t a = sum[0], b = sum[1];
    for (; size >= 4; size -= 4, word++) {
        a = (a ^ *word) * 0x01000193u;
        b = ((b << 5 | b >> 27) + *word) ^ a;
    }
    const uint8_t *rest = (const uint8_t *)word;
    for (; size; size--, rest++) {
        a = (a ^ *rest) * 0x01000193u;
        b = ((b << 5 | b >> 27) + *rest) ^ a;
    }
    sum[0] = a;
    sum[1] = b;
}
