// SPDX-License-Identifier: MIT
// Restarts a game as another of its programs and opens nsd-dump over it. kaiHEN gives a program the files in its mods folder. hbloader
// goes there as the program's rtld, which runs first. This hbloader opens RESTART_COPY. Both are deleted again.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define OUT "sdmc:/switch/nsd-dump"
#define RESTART_COPY "sdmc:/switch/nsd-dump/restart.nro"  // dumper/Makefile builds hbloader with this path

// What the next run has to know.
typedef struct {
    bool usb;          // the dump goes to a USB drive
    bool copied;       // copy32 ran over a 32-bit program
    uint8_t next;      // the index of the program that nsd-dump opens over
    uint32_t visited;  // a bit for each program that nsd-dump already ran over
    unsigned parts;    // how many programs there are to run over
} Restart;

// Deletes what an earlier run placed. This has to come before anything of the game is read. False if the loader is still there.
bool restartClean(uint64_t program);
// Deletes this program's copy. The last run doesn't need it.
void restartDone(void);
// Whether the game was restarted for this run. r gets what the last run left for it.
bool restartResumed(const char *self, uint64_t program, Restart *r);
// What to start before nsd-dump opens again. copy32 runs in a 32-bit program and then starts the next one.
typedef struct {
    uint64_t program;
    bool copy;    // with copy32
    bool manual;  // copy32 copies its manual too
} Start;

// Places a loader and a copy of this program. If it can't, problem says why, and nothing stays.
bool restartPlace(const char *self, const Start *start, const Restart *r, char problem[128]);
// Whether a file is a homebrew loader.
bool isLoader(const void *data, size_t size);
