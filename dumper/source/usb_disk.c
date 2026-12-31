// SPDX-License-Identifier: MIT
#include "usb_disk.h"

#include "usb_drive.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TRANSFER 0x10000u    // the most one can have
#define COMMAND 0x100000u    // larger ones are faster, but not every drive takes more

static Pipes g_pipes;
static DiskInfo g_info;
static uint32_t g_tag;
static bool g_dead;  // the drive and this no longer agree on where a command starts

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

static void putLe32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> 8 * i);
}

// One command with its data, to the drive if out isn't NULL. 0 if it worked, 1 if the drive refused it, -1 if the drive is lost.
static int command(const uint8_t *cdb, uint8_t cdb_size, const uint8_t *out, uint8_t *in, uint32_t size) {
    uint8_t wrap[31] = {'U', 'S', 'B', 'C'}, status[13];
    if (g_dead) return -1;
    putLe32(wrap + 4, ++g_tag);
    putLe32(wrap + 8, size);
    wrap[12] = in ? 0x80 : 0;
    wrap[14] = cdb_size;
    memcpy(wrap + 15, cdb, cdb_size);
    g_dead = true;
    if (!g_pipes.send(wrap, sizeof wrap, sizeof wrap)) return -1;
    uint32_t moved = 0, got = 0;
    while (moved < size) {
        const uint32_t part = size - moved < g_pipes.most ? size - moved : g_pipes.most, urb = part < TRANSFER ? part : TRANSFER;
        if (out ? !g_pipes.send(out + moved, part, urb) : !g_pipes.receive(in + moved, part, urb, &got)) return -1;
        if (in && got != part) {  // the drive gave less than was asked for, which ends the data
            moved += got;
            break;
        }
        moved += part;
    }
    if (!g_pipes.receive(status, sizeof status, sizeof status, &got) || got != sizeof status) return -1;
    if (memcmp(status, "USBS", 4) || le32(status + 4) != g_tag || status[12] > 1) {
        say("command %02X: a wrong answer, status %u\n", cdb[0], status[12]);
        return -1;
    }
    g_dead = false;
    if (!status[12] && moved != size && cdb[0] != 0x12) return 1;
    return status[12];
}

static void sense(const char *what) {
    uint8_t s[18] = {0};
    const uint8_t cdb[6] = {0x03, 0, 0, 0, sizeof s};
    if (!command(cdb, sizeof cdb, NULL, s, sizeof s)) say("%s: sense %X/%02X/%02X\n", what, s[2] & 15, s[12], s[13]);
}

static bool blocks(uint8_t operation, uint64_t block, const uint8_t *out, uint8_t *in, uint32_t count) {
    const uint32_t most = COMMAND / g_info.block_size;
    if (block + count > g_info.block_count) return false;
    while (count) {
        const uint32_t n = count < most ? count : most, size = n * g_info.block_size;
        const uint8_t cdb[10] = {operation, 0, (uint8_t)(block >> 24), (uint8_t)(block >> 16), (uint8_t)(block >> 8), (uint8_t)block,
                                 0, (uint8_t)(n >> 8), (uint8_t)n};
        const int rc = command(cdb, sizeof cdb, out, in, size);
        if (rc) {
            say("%s of %u at %llu failed: %d\n", out ? "write" : "read", size, (unsigned long long)block, rc);
            if (rc > 0) sense(out ? "write" : "read");
            return false;
        }
        block += n;
        count -= n;
        if (out) out += size;
        else in += size;
    }
    return true;
}

bool diskRead(uint64_t block, void *data, uint32_t count) {
    return block + count <= g_info.volume_count && blocks(0x28, g_info.volume + block, NULL, data, count);
}

bool diskWrite(uint64_t block, const void *data, uint32_t count) {
    return block + count <= g_info.volume_count && blocks(0x2A, g_info.volume + block, data, NULL, count);
}

bool diskFlush(void) {
    const uint8_t cdb[10] = {0x35};
    const int rc = command(cdb, sizeof cdb, NULL, NULL, 0);
    if (rc > 0) sense("flush");  // some drives don't have this command, as they have no cache
    return rc >= 0;
}

static bool exFatAt(uint64_t block, uint8_t *b) {
    if (block >= g_info.block_count || !blocks(0x28, block, NULL, b, 1) || memcmp(b + 3, "EXFAT   ", 8)) return false;
    const uint64_t count = le64(b + 0x48);
    if (!count || count > g_info.block_count - block || 1u << b[0x6C] != g_info.block_size) return false;
    g_info.volume = block;
    g_info.volume_count = count;
    return true;
}

// The whole drive, or the first exFAT partition of an MBR or a GPT.
static bool findVolume(void) {
    uint8_t *b = malloc(g_info.block_size), *list = malloc(g_info.block_size);
    bool found = b && list && exFatAt(0, b);
    if (b && list && !found && blocks(0x28, 0, NULL, list, 1) && list[510] == 0x55 && list[511] == 0xAA) {
        bool gpt = false;
        for (unsigned i = 0; i < 4 && !found; i++) {
            const uint8_t *e = list + 446 + 16 * i;
            if (e[4] == 0xEE) gpt = true;
            else if (e[4]) found = exFatAt(le32(e + 8), b);
        }
        if (gpt && !found && blocks(0x28, 1, NULL, list, 1) && !memcmp(list, "EFI PART", 8)) {
            const uint64_t at = le64(list + 72);
            const uint32_t count = le32(list + 80), size = le32(list + 84);
            for (uint32_t i = 0; size >= 128 && size <= g_info.block_size && i < count && i < 128 && !found; i++) {
                const uint32_t each = g_info.block_size / size;
                if (i % each == 0 && !blocks(0x28, at + i / each, NULL, list, 1)) break;
                const uint64_t start = le64(list + i % each * size + 32);
                if (start) found = exFatAt(start, b);
            }
        }
    }
    free(b);
    free(list);
    return found;
}

static void trimmed(char *to, const uint8_t *from, unsigned n) {
    memcpy(to, from, n);
    to[n] = 0;
    for (unsigned i = 0; i < n; i++)
        if (to[i] < 0x20 || to[i] > 0x7E) to[i] = ' ';
    while (n && to[n - 1] == ' ') to[--n] = 0;
}

bool diskOpen(const Pipes *pipes, DiskInfo *out, const char **problem) {
    g_pipes = *pipes;
    g_dead = false;
    memset(&g_info, 0, sizeof g_info);
    uint8_t answer[36] = {0};
    const uint8_t inquiry[6] = {0x12, 0, 0, 0, sizeof answer}, ready[6] = {0}, capacity[10] = {0x25};
    *problem = "the drive doesn't answer";
    if (command(inquiry, sizeof inquiry, NULL, answer, sizeof answer)) return false;
    char maker[9], model[17];
    trimmed(maker, answer + 8, 8);
    trimmed(model, answer + 16, 16);
    strcpy(g_info.name, maker);
    if (maker[0] && model[0]) strcat(g_info.name, " ");
    strcat(g_info.name, model);
    int rc = 1;
    for (int i = 0; i < 40 && rc > 0; i++) {  // it can still be starting, and says once that it is new
        rc = command(ready, sizeof ready, NULL, NULL, 0);
        if (rc > 0) {
            sense("not ready");
            usleep(250000);
        }
    }
    if (rc || command(capacity, sizeof capacity, NULL, answer, 8)) return false;
    g_info.block_count = be32(answer);
    g_info.block_size = be32(answer + 4);
    *problem = "the drive is over 2 TB, which isn't supported";
    if (g_info.block_count == 0xFFFFFFFF) return false;
    g_info.block_count++;
    *problem = "the drive's block size isn't 512 or 4096";
    if (g_info.block_size != 512 && g_info.block_size != 4096) return false;
    *problem = "the drive has no exFAT volume";
    if (!findVolume()) return false;
    say("%s: %u blocks of %u, volume of %llu at %llu\n", g_info.name, g_info.block_count, g_info.block_size,
         (unsigned long long)g_info.volume_count, (unsigned long long)g_info.volume);
    *problem = NULL;
    *out = g_info;
    return true;
}
