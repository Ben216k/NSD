// SPDX-License-Identifier: MIT
#include "stage.h"

#include <stdlib.h>
#include <string.h>

#define PIECE (4u << 20)

bool stageOpen(Stage *s, bool (*write)(void *ctx, uint64_t offset, const void *data, size_t n), void *ctx) {
    *s = (Stage){.write = write, .ctx = ctx, .buffer = aligned_alloc(0x1000, PIECE)};
    return s->buffer != NULL;
}

bool stageFlush(Stage *s) {
    const size_t n = s->have;
    s->have = 0;
    return !n || s->write(s->ctx, s->at, s->buffer + s->at % PIECE, n);
}

bool stageWrite(Stage *s, uint64_t offset, const void *data, size_t n) {
    const uint8_t *from = data;
    while (n) {
        if (s->have && offset != s->at + s->have && !stageFlush(s)) return false;
        if (!s->have) s->at = offset;
        const size_t inside = (size_t)(offset % PIECE), part = PIECE - inside < n ? PIECE - inside : n;
        memcpy(s->buffer + inside, from, part);
        s->have += part;
        if (inside + part == PIECE && !stageFlush(s)) return false;
        from += part;
        offset += part;
        n -= part;
    }
    return true;
}

void stageClose(Stage *s) {
    free(s->buffer);
    s->buffer = NULL;
}
