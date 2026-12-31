// SPDX-License-Identifier: MIT
// Writes a file to an exFAT image through the dumper's USB code, in the order the writer has: bodies, their heads, then the header.
//   usb_drive <image> <file> <name> <room> [n]     with n, the drive goes away after n transfers
#include "../dumper/source/stage.h"
#include "../dumper/source/usb_drive.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int g_image;
static uint64_t g_blocks, g_block;
static long g_left = -1, g_commands;
static enum { COMMAND, DATA_OUT, DATA_IN, STATUS } g_state;
static uint8_t g_data[0x100000], g_tag[4], g_failed;
static uint32_t g_size, g_at;
static unsigned g_ready;

void say(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}

static void check(bool ok, const char *what) {
    if (ok) return;
    printf("WRONG: %s\n", what);
    exit(3);
}

static bool there(uint32_t size, uint32_t urb) {
    check(size && urb && urb <= 0x10000 && (size <= urb || !(0x10000 % urb)), "a transfer crosses 64 KiB");
    check((size + urb - 1) / urb <= 4, "over 4 transfers");
    if (g_left < 0) return true;
    if (g_left) g_left--;
    return g_left;
}

static bool send(const void *data, uint32_t size, uint32_t urb) {
    if (!there(size, urb)) return false;
    const uint8_t *p = data, *c = p + 15;
    if (g_state == DATA_OUT) {
        check(size <= g_size - g_at, "data out");
        memcpy(g_data + g_at, data, size);
        g_at += size;
        if (g_at < g_size) return true;
        check(pwrite(g_image, g_data, g_size, (off_t)g_block * 512) == (ssize_t)g_size, "image");
        g_state = STATUS;
        return true;
    }
    check(g_state == COMMAND && size == 31 && !memcmp(p, "USBC", 4) && !p[13], "not a command");
    memcpy(g_tag, p + 4, 4);
    memcpy(&g_size, p + 8, 4);
    const uint32_t count = (uint32_t)c[7] << 8 | c[8];
    g_block = (uint32_t)c[2] << 24 | c[3] << 16 | c[4] << 8 | c[5];
    g_at = g_failed = 0;
    g_commands++;
    check(g_size <= sizeof g_data, "too much data");
    memset(g_data, 0, 64);
    switch (c[0]) {
        case 0x00: g_failed = g_ready++ < 2; break;
        case 0x03: g_data[0] = 0x70, g_data[2] = 6, g_data[12] = 0x29; break;
        case 0x12: memcpy(g_data + 8, "Made up Drive           ", 24); break;
        case 0x25:
            for (int i = 0; i < 4; i++) g_data[i] = (uint8_t)((g_blocks - 1) >> (24 - 8 * i));
            g_data[6] = 2;
            break;
        case 0x28:
        case 0x2A:
            check(count && g_size == count * 512 && g_block + count <= g_blocks, "blocks");
            if (c[0] == 0x28) check(pread(g_image, g_data, g_size, (off_t)g_block * 512) == (ssize_t)g_size, "image");
            break;
        case 0x35: g_failed = 1; break;
        default: check(false, "a command that isn't allowed");
    }
    check((p[12] == 0x80) == (g_size && c[0] != 0x2A), "direction");
    g_state = !g_size ? STATUS : c[0] == 0x2A ? DATA_OUT : DATA_IN;
    return true;
}

static bool receive(void *data, uint32_t size, uint32_t urb, uint32_t *got) {
    if (!there(size, urb)) return false;
    if (g_state == STATUS) {
        uint8_t s[13] = {'U', 'S', 'B', 'S'};
        check(size == 13, "status");
        memcpy(s + 4, g_tag, 4);
        s[12] = g_failed;
        memcpy(data, s, *got = 13);
        g_state = COMMAND;
        return true;
    }
    check(g_state == DATA_IN && size <= g_size - g_at, "data in");
    memcpy(data, g_data + g_at, *got = size);
    g_at += size;
    if (g_at == g_size) g_state = STATUS;
    return true;
}

static bool put(void *ctx, uint64_t offset, const void *data, size_t n) {
    (void)ctx;
    return driveWrite(offset, data, n);
}

int main(int argc, char **argv) {
    struct stat image, file;
    const int from = open(argv[2], O_RDONLY);
    g_image = open(argv[1], O_RDWR);
    if (g_image < 0 || from < 0 || fstat(g_image, &image) || fstat(from, &file)) return 2;
    g_blocks = (uint64_t)image.st_size / 512;
    if (argc > 5) g_left = atol(argv[5]);
    const Pipes pipes = {send, receive, 0x40000};
    const char *problem = "";
    Stage stage;
    if (!driveOpen(&pipes, &problem) || !driveCreate(argv[3], strtoull(argv[4], NULL, 0)) || !stageOpen(&stage, put, NULL)) {
        printf("refused: %s\n", problem ? problem : "");
        driveClose();
        return 1;
    }
    static uint8_t b[12 << 20], back[1 << 20];
    const uint64_t size = (uint64_t)file.st_size, header = 1111, entry = 97u << 20, head = 0x4123;
    bool ok = true;
#define MOVE(at, count) \
    for (uint64_t o = (at), left = (count), n; ok && left; o += n, left -= n) { \
        n = left < sizeof b - 12345 ? left : sizeof b - 12345; \
        ok = pread(from, b, n, (off_t)o) == (ssize_t)n && stageWrite(&stage, o, b, n); \
    }
    for (uint64_t at = header; ok && at < size; at += entry) {
        const uint64_t all = size - at < entry ? size - at : entry, first = all < head ? all : head;
        MOVE(at + first, all - first)
        MOVE(at, first)
    }
    MOVE(0, header < size ? header : size)
    ok = ok && stageFlush(&stage);
    srand(1);
    for (int i = 0; ok && i < 300; i++) {
        const uint64_t at = ((uint64_t)rand() << 20 ^ (uint64_t)rand()) % size;
        const size_t n = 1 + (size_t)rand() % (size - at < sizeof back ? size - at : sizeof back);
        ok = driveRead(at, back, n);
        if (ok) check(pread(from, b, n, (off_t)at) == (ssize_t)n && !memcmp(b, back, n), "the data came back changed");
    }
    ok = ok && driveFinish(size);
    stageClose(&stage);
    driveClose();
    printf("%s, %ld commands\n", ok ? "dumped" : "failed", g_commands);
    return !ok;
}
