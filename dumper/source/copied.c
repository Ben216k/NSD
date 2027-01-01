// SPDX-License-Identifier: MIT
#include "copied.h"

#include "../copy32/copy32.h"
#include "dump.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CARD "sdmc:"
#define MOST_MANUAL (256u << 20)

static Copy32Out g_out;
static FsFile g_romfs;
static uint8_t *g_manual;
static bool g_open;

static int romfsRead(void *ctx, uint64_t offset, void *out, size_t n) {
    u64 got = 0;
    return R_FAILED(fsFileRead(ctx, offset, out, n, FsReadOption_None, &got)) || got != n;
}

static bool readAll(const char *path, void *out, size_t size) {
    FILE *f = fopen(path, "rb");
    const bool ok = f && fread(out, 1, size, f) == size && fgetc(f) == EOF;
    if (f) fclose(f);
    return ok;
}

bool copiedOpen(void) {
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    static const char path[FS_MAX_PATH] = COPY32_ROMFS;
    s64 size = 0;
    if (!sd || !readAll(CARD COPY32_OUT, &g_out, sizeof g_out) || g_out.magic != COPY32_MAGIC) return false;
    if (R_FAILED(fsFsOpenFile(sd, path, FsOpenMode_Read, &g_romfs))) return false;
    bool ok = R_SUCCEEDED(fsFileGetSize(&g_romfs, &size)) && (u64)size == g_out.romfs_size && g_out.manual_size <= MOST_MANUAL;
    if (ok && g_out.manual) {
        uint32_t sum[2] = {0, 0};
        g_manual = malloc((size_t)g_out.manual_size + 1);
        ok = g_manual && readAll(CARD COPY32_MANUAL, g_manual, (size_t)g_out.manual_size);
        if (ok) copy32Sum(sum, g_manual, (uint32_t)g_out.manual_size);
        ok = ok && !memcmp(sum, g_out.manual_sum, sizeof sum);
    }
    say("copied from %016llx: RomFS of %llu bytes, manual of %llu, %s\n", (unsigned long long)g_out.program, (unsigned long long)g_out.romfs_size,
        (unsigned long long)g_out.manual_size, ok ? "opened" : "not as it was copied");
    g_open = true;
    if (!ok) copiedClose();
    return ok;
}

void copiedClose(void) {
    if (g_open) fsFileClose(&g_romfs);
    free(g_manual);
    g_manual = NULL;
    g_open = false;
}

uint64_t copiedProgram(void) { return g_open ? g_out.program : 0; }

bool copiedRomFs(NsdSource *image) {
    *image = (NsdSource){romfsRead, &g_romfs, g_out.romfs_size};
    return g_open;
}

bool copiedManual(uint8_t **image, uint64_t *size) {
    if (!g_open || !g_manual) return false;
    NsdTreeEntry *entries = NULL;
    uint32_t count = 0;
    bool ok = true;
    for (uint64_t at = 0; ok && at < g_out.manual_size;) {
        const Copy32Entry *e = (const Copy32Entry *)(g_manual + at);
        ok = g_out.manual_size - at >= sizeof *e && e->path[0] == '/' && memchr(e->path, 0, sizeof e->path);
        if (!ok) break;
        const bool folder = e->size == COPY32_FOLDER;
        const uint64_t room = folder ? 0 : ((uint64_t)e->size + 3) & ~3ull;
        at += sizeof *e;
        NsdTreeEntry *more = room <= g_out.manual_size - at ? realloc(entries, (count + 1) * sizeof *more) : NULL;
        ok = more != NULL;
        if (!ok) break;
        entries = more;
        entries[count++] = (NsdTreeEntry){.path = e->path, .data = folder ? NULL : g_manual + at, .size = folder ? 0 : e->size, .folder = folder};
        at += room;
    }
    ok = ok && !nsdRomFsBuild(entries, count, image, size);
    say("    image from %u copied files and folders: %s\n", (unsigned)count, ok ? "built" : "failed");
    free(entries);
    return ok;
}

bool copiedIntact(bool (*step)(uint64_t done, uint64_t total)) {
    const size_t room = 4u << 20;
    uint8_t *buffer = malloc(room);
    uint32_t sum[2] = {0, 0};
    bool ok = buffer && g_open;
    for (uint64_t at = 0; ok && at < g_out.romfs_size;) {
        const size_t n = g_out.romfs_size - at < room ? (size_t)(g_out.romfs_size - at) : room;
        ok = !romfsRead(&g_romfs, at, buffer, n) && step(at, g_out.romfs_size);
        if (ok) copy32Sum(sum, buffer, (uint32_t)n);
        at += n;
    }
    free(buffer);
    ok = ok && !memcmp(sum, g_out.romfs_sum, sizeof sum);
    say("copied RomFS: %s\n", ok ? "as it was read" : "stopped or not as it was read");
    return ok;
}

void copiedLog(void) {
    char line[128];
    FILE *f = fopen(CARD COPY32_LOG, "r");
    say("copy32:%s\n", f ? "" : " no log");
    while (f && fgets(line, sizeof line, f)) say("  %s", line);
    if (f) fclose(f);
}

void copiedDelete(void) {
    static const char *const names[] = {COPY32_IN, COPY32_LOG, COPY32_OUT, COPY32_LOADER, COPY32_ROMFS, COPY32_MANUAL};
    for (unsigned i = 0; i < sizeof names / sizeof *names; i++) {
        char path[64];
        snprintf(path, sizeof path, CARD "%s", names[i]);
        remove(path);
    }
}
