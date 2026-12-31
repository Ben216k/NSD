// SPDX-License-Identifier: MIT
// Gathers what the writer gives into pieces that start and end at multiples of 4 MiB. Storage is slower with others, as it has to
// read the blocks at both ends of a piece to change a part of them.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    bool (*write)(void *ctx, uint64_t offset, const void *data, size_t n);
    void *ctx;
    uint8_t *buffer;
    uint64_t at;  // where the gathered bytes go
    size_t have;
} Stage;

bool stageOpen(Stage *s, bool (*write)(void *ctx, uint64_t offset, const void *data, size_t n), void *ctx);
bool stageWrite(Stage *s, uint64_t offset, const void *data, size_t n);
// Writes what is still gathered.
bool stageFlush(Stage *s);
void stageClose(Stage *s);
