// SPDX-License-Identifier: MIT
// A dump on the exFAT volume of a USB drive, in its nsd-dump folder.
#pragma once

#include "usb_disk.h"

#include <stddef.h>

void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));  // to the log

// Mounts the drive behind the pipes. If it can't be used, problem says why.
bool driveOpen(const Pipes *pipes, const char **problem);
const char *driveName(void);
uint64_t driveSpace(void);
bool driveHas(const char *name);
// Makes <name>.partial. Up to most bytes of it are in the largest free piece of the drive, where writing is fastest.
bool driveCreate(const char *name, uint64_t most);
bool driveWrite(uint64_t offset, const void *data, size_t n);
bool driveRead(uint64_t offset, void *out, size_t n);
// Cuts the file to size and gives it its name, in place of an older one.
bool driveFinish(uint64_t size);
// Deletes the file if it isn't finished, and unmounts the drive.
void driveClose(void);
