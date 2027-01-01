// SPDX-License-Identifier: MIT
// Builds a RomFS from files, as nsd-dump does with a manual, and checks that its entries have the order the console's have.
#include "../lib/nsd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int memoryRead(void *ctx, uint64_t offset, void *out, size_t n) { return memcpy(out, (const uint8_t *)ctx + offset, n), 0; }

// The names in the folder or file table, each followed by a space. header is where the image's header has the table's offset.
static void names(const uint8_t *image, size_t header, size_t fixed, size_t length_at, char *out) {
    uint64_t table[2];
    memcpy(table, image + header, sizeof table);
    for (uint64_t at = 0; at < table[1];) {
        uint32_t length;
        memcpy(&length, image + table[0] + at + length_at, 4);
        out += snprintf(out, 64, "%.*s ", (int)length, (const char *)image + table[0] + at + fixed);
        at += fixed + ((length + 3) & ~3u);
    }
}

int main(void) {
    // A folder sorts as if its path ended in a slash, so "es-419" is before "es". A file doesn't.
    NsdTreeEntry entries[] = {
        {"/es", NULL, 0, true},         {"/es/b.html", "bb", 2, false}, {"/es-419", NULL, 0, true},    {"/es-419/c.html", "ccc", 3, false},
        {"/es/a", NULL, 0, true},       {"/en", NULL, 0, true},         {"/es/a/d.html", "d", 1, false}, {"/x-1", "1", 1, false},
        {"/x", "2", 1, false},          {"/en-US", NULL, 0, true},
    };
    char folders[256] = "", files[256] = "";
    uint8_t *image;
    uint64_t size;
    int rc = nsdRomFsBuild(entries, sizeof entries / sizeof *entries, &image, &size);
    if (!rc) {
        rc = nsdRomFsCheck(&(NsdSource){memoryRead, image, size});
        names(image, 0x18, 0x18, 0x14, folders);
        names(image, 0x38, 0x20, 0x1C, files);
        free(image);
    }
    const int ok = !rc && !strcmp(folders, " en-US en es-419 es a ") && !strcmp(files, "c.html d.html b.html x x-1 ");
    printf("RomFS order: %s\n", ok ? "OK" : "wrong");
    if (!ok) printf("%s\nfolders:%s\nfiles: %s\n", nsdError(rc), folders, files);
    return !ok;
}
