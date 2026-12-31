// SPDX-License-Identifier: MIT
#include "usb_drive.h"

#include "../../third_party/fatfs/ff.h"
#include "../../third_party/fatfs/diskio.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#define FOLDER "0:/nsd-dump"
#define LEAST_PIECE (16u << 20)

static FATFS g_volume;
static FIL g_file;
static DiskInfo g_info;
static char g_path[300], g_partial[300];
static uint64_t g_space, g_start, g_room;  // where the file starts in the volume in blocks, and how many bytes of it are in one piece
static bool g_mounted, g_open;

DSTATUS disk_initialize(BYTE drive) { return drive ? STA_NOINIT : 0; }
DSTATUS disk_status(BYTE drive) { return drive ? STA_NOINIT : 0; }
DRESULT disk_read(BYTE drive, BYTE *data, LBA_t block, UINT count) { return !drive && diskRead(block, data, count) ? RES_OK : RES_ERROR; }
DRESULT disk_write(BYTE drive, const BYTE *data, LBA_t block, UINT count) { return !drive && diskWrite(block, data, count) ? RES_OK : RES_ERROR; }

DRESULT disk_ioctl(BYTE drive, BYTE command, void *out) {
    if (drive) return RES_PARERR;
    switch (command) {
        case CTRL_SYNC: return diskFlush() ? RES_OK : RES_ERROR;
        case GET_SECTOR_SIZE: *(WORD *)out = (WORD)g_info.block_size; return RES_OK;
        case GET_SECTOR_COUNT: *(LBA_t *)out = (LBA_t)g_info.volume_count; return RES_OK;
        case GET_BLOCK_SIZE: *(DWORD *)out = 1; return RES_OK;
        default: return RES_PARERR;
    }
}

DWORD get_fattime(void) {
    const time_t now = time(NULL);
    const struct tm *t = localtime(&now);
    if (!t || t->tm_year < 80) return 1u << 21 | 1u << 16;  // 1980, where these dates start
    return (DWORD)(t->tm_year - 80) << 25 | (DWORD)(t->tm_mon + 1) << 21 | (DWORD)t->tm_mday << 16 | (DWORD)t->tm_hour << 11 |
           (DWORD)t->tm_min << 5 | (DWORD)t->tm_sec / 2;
}

const char *driveName(void) { return g_info.name[0] ? g_info.name : "USB drive"; }
uint64_t driveSpace(void) { return g_space; }

bool driveOpen(const Pipes *pipes, const char **problem) {
    if (!diskOpen(pipes, &g_info, problem)) return false;
    FATFS *v;
    DWORD clusters = 0;
    FRESULT rc = f_mount(&g_volume, "0:", 1);
    g_mounted = rc == FR_OK;
    if (!rc) rc = f_getfree("0:", &clusters, &v);
    if (!rc) rc = f_mkdir(FOLDER);
    if (rc == FR_EXIST) rc = FR_OK;
    say("mount: %d, type %u, clusters of %u blocks, %u free\n", rc, g_volume.fs_type, g_volume.csize, (unsigned)clusters);
    g_space = (uint64_t)clusters * g_volume.csize * g_info.block_size;
    if (rc || g_volume.fs_type != FS_EXFAT) *problem = "its exFAT volume can't be used";
    return !*problem;
}

bool driveHas(const char *name) {
    snprintf(g_path, sizeof g_path, FOLDER "/%s", name);
    return !f_stat(g_path, NULL);
}

bool driveCreate(const char *name, uint64_t most) {
    snprintf(g_path, sizeof g_path, FOLDER "/%s", name);
    snprintf(g_partial, sizeof g_partial, FOLDER "/%s.partial", name);
    FRESULT rc = f_open(&g_file, g_partial, FA_CREATE_ALWAYS | FA_WRITE | FA_READ);
    say("create: %d\n", rc);
    if (rc) return false;
    g_open = true;
    g_room = 0;
    const uint64_t cluster = (uint64_t)g_volume.csize * g_info.block_size;
    uint64_t size = most;
    do {
        size = (size + cluster - 1) / cluster * cluster;
        rc = f_expand(&g_file, size, 1);
        if (rc == FR_DENIED) size -= size / 8;
    } while (rc == FR_DENIED && size >= LEAST_PIECE);
    say("%llu of up to %llu bytes in one piece: %d\n", (unsigned long long)(rc ? 0 : size), (unsigned long long)most, rc);
    if (rc) return rc == FR_DENIED;
    g_start = g_volume.database + (uint64_t)(g_file.obj.sclust - 2) * g_volume.csize;
    g_room = size;
    return !f_sync(&g_file);
}

// Moves n bytes at offset of the file's first piece. Blocks that are only partly in it are read first.
static bool direct(uint64_t offset, const uint8_t *from, uint8_t *to, size_t n) {
    static uint8_t block[4096];
    const uint32_t size = g_info.block_size;
    if (offset > g_room || n > g_room - offset) return false;
    while (n) {
        const uint64_t at = g_start + offset / size;
        const uint32_t inside = (uint32_t)(offset % size);
        size_t part;
        if (inside || n < size) {
            part = size - inside < n ? size - inside : n;
            if (!diskRead(at, block, 1)) return false;
            if (to) memcpy(to, block + inside, part);
            else memcpy(block + inside, from, part);
            if (from && !diskWrite(at, block, 1)) return false;
        } else {
            const uint32_t count = n / size < 0x10000 ? (uint32_t)(n / size) : 0x10000;
            part = (size_t)count * size;
            if (to ? !diskRead(at, to, count) : !diskWrite(at, from, count)) return false;
        }
        offset += part;
        n -= part;
        if (to) to += part;
        else from += part;
    }
    return true;
}

bool driveWrite(uint64_t offset, const void *data, size_t n) {
    if (!g_open) return false;
    const size_t first = offset >= g_room ? 0 : g_room - offset < n ? (size_t)(g_room - offset) : n;
    if (first && !direct(offset, data, NULL, first)) return false;
    offset += first;
    data = (const uint8_t *)data + first;
    n -= first;
    UINT done = 0;
    return !n || (!f_lseek(&g_file, offset) && f_tell(&g_file) == offset && !f_write(&g_file, data, (UINT)n, &done) && done == n);
}

bool driveRead(uint64_t offset, void *out, size_t n) {
    if (!g_open) return false;
    const size_t first = offset >= g_room ? 0 : g_room - offset < n ? (size_t)(g_room - offset) : n;
    if (first && !direct(offset, NULL, out, first)) return false;
    offset += first;
    out = (uint8_t *)out + first;
    n -= first;
    UINT done = 0;
    return !n || (!f_lseek(&g_file, offset) && !f_read(&g_file, out, (UINT)n, &done) && done == n);
}

bool driveFinish(uint64_t size) {
    if (!g_open) return false;
    FRESULT rc = f_lseek(&g_file, size);
    if (!rc && f_tell(&g_file) != size) rc = FR_DENIED;
    if (!rc) rc = f_truncate(&g_file);
    const FRESULT closed = f_close(&g_file);
    if (!rc) rc = closed;
    if (!rc) {
        rc = f_unlink(g_path);
        if (rc == FR_NO_FILE) rc = FR_OK;
        if (!rc) rc = f_rename(g_partial, g_path);
    }
    if (rc) f_unlink(g_partial);
    g_open = false;
    const bool flushed = diskFlush();
    say("finish: %d, %s\n", rc, flushed ? "flushed" : "not flushed");
    return !rc && flushed;
}

void driveClose(void) {
    if (g_open) {
        const FRESULT closed = f_close(&g_file), deleted = f_unlink(g_partial);
        say("unfinished: %d, %d\n", closed, deleted);
    }
    if (g_mounted) f_unmount("0:");
    g_open = g_mounted = false;
}
