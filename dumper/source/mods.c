// SPDX-License-Identifier: MIT
// What kaiHEN puts over a game: mods, which can't be in a dump, and modules it adds by itself, which are left out of it.
#include "dump.h"

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

static char g_mods[32][160];
static uint32_t g_mod_count;

void modFound(const char *fmt, ...) {
    char text[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    for (uint32_t i = 0; i < g_mod_count && i < 32; i++)
        if (!strcmp(g_mods[i], text)) return;
    if (g_mod_count < 32) strcpy(g_mods[g_mod_count], text);
    g_mod_count++;
    show("  Mod: %s\n", text);
}

uint32_t modCount(void) { return g_mod_count; }

static bool g_running;

void modRunning(void) { g_running = true; }

bool modIsRunning(void) { return g_running; }

static int dataEnd(void *ctx, const char *path, uint64_t offset, uint64_t size) {
    uint64_t *end = ctx;
    (void)path;
    if (size && offset + size > *end) *end = offset + size;
    return NSD_OK;
}

// A game's RomFS ends with its four tables, one right after the other. kaiHEN puts a file that a mod adds or that has another size after
// them, and also moves tables there that get new entries.
bool modLayout(const NsdSource *romfs) {
    uint64_t h[10], data = 0;  // from the second number on, offset and size of each table
    if (nsdRead(romfs, 0, h, sizeof h) || nsdRomFsEach(romfs, dataEnd, &data)) return false;
    bool own = data <= h[1] && h[7] + h[8] == romfs->size;
    for (int i = 1; i < 7; i += 2) own &= h[i] + h[i + 1] == h[i + 2];
    say("    RomFS data ends at %llu, tables at %llu to %llu of %llu%s\n", (unsigned long long)data, (unsigned long long)h[1],
        (unsigned long long)(h[7] + h[8]), (unsigned long long)romfs->size, own ? "" : ": a mod is in it");
    return !own;
}

// A game's mods are in a folder named after the program ID it runs with, with its last three digits zero.
void modFolder(u64 program) {
    static const char *names[] = {"romfs", "romfs.bin", "exefs", "exefs.nsp"};
    for (unsigned i = 0; i < 4; i++) {
        char path[128];
        struct stat st;
        snprintf(path, sizeof path, "sdmc:/kaihen/contents/%016llx/%s", (unsigned long long)(program & ~0xFFFULL), names[i]);
        if (!stat(path, &st)) modFound("%s", path + strlen("sdmc:"));
    }
}

bool codeInfoReplaced(u64 program) {
    char path[128];
    struct stat st;
    snprintf(path, sizeof path, "sdmc:/kaihen/contents/%016llx/code_verification.bin", (unsigned long long)(program & ~0xFFFULL));
    return !stat(path, &st);
}

// Whether a patch file's name is this build ID. The name can leave out trailing zero bytes.
static bool namesBuild(const char *name, const char id[65]) {
    const char *dot = strrchr(name, '.');
    if (!dot || (strcasecmp(dot, ".ips") && strcasecmp(dot, ".ips32"))) return false;
    const size_t n = dot - name;
    return n && n <= 64 && !strncasecmp(name, id, n) && strspn(id + n, "0") == 64 - n;
}

void modPatches(const char *module, const u8 build_id[32]) {
    char id[65];
    for (unsigned i = 0; i < 32; i++) snprintf(id + 2 * i, 3, "%02x", build_id[i]);
    DIR *sets = opendir("sdmc:/kaihen/exefs_patches");
    if (!sets) return;
    for (struct dirent *set; (set = readdir(sets));) {
        char path[512];
        snprintf(path, sizeof path, "sdmc:/kaihen/exefs_patches/%s", set->d_name);
        DIR *dir = opendir(path);
        if (!dir) continue;
        for (struct dirent *e; (e = readdir(dir));)
            if (namesBuild(e->d_name, id)) modFound("/kaihen/exefs_patches/%s, on %s", set->d_name, module);
        closedir(dir);
    }
    closedir(sets);
}

static bool sameFile(const char *path, const void *data, size_t size) {
    struct stat st;
    if (stat(path, &st) || (size_t)st.st_size != size) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    void *own = malloc(size);
    const bool same = own && fread(own, 1, size, f) == size && !memcmp(own, data, size);
    free(own);
    fclose(f);
    return same;
}

bool addedByKaihen(const void *data, size_t size) {
    DIR *dir = opendir("sdmc:/kaihen/bin/attach");
    if (!dir) return false;
    bool same = false;
    for (struct dirent *e; !same && (e = readdir(dir));) {
        char path[512];
        snprintf(path, sizeof path, "sdmc:/kaihen/bin/attach/%s", e->d_name);
        same = sameFile(path, data, size);
    }
    closedir(dir);
    return same;
}

bool attachIsThere(void) {
    FILE *f = fopen("sdmc:/kaihen/bin/attach/subsdk", "rb");
    if (!f) return false;
    char magic[4];
    const bool ok = fread(magic, 1, 4, f) == 4 && !memcmp(magic, "NSO0", 4) && !fseek(f, 0, SEEK_END) && ftell(f) > 0x100;
    fclose(f);
    return ok;
}

// The files on the SD card that a plugin can have kaiHEN add to games.
static struct {
    char path[160];
    size_t size;
} g_modules[128];
static uint32_t g_module_count;

static void addModules(const char *folder, bool games) {
    DIR *dir = opendir(folder);
    if (!dir) return;
    for (struct dirent *e; (e = readdir(dir));) {
        char path[160];
        struct stat st;
        const char *dot = strrchr(e->d_name, '.');
        if (e->d_name[0] == '.' || snprintf(path, sizeof path, "%s/%s", folder, e->d_name) >= (int)sizeof path) continue;
        if (e->d_type == DT_DIR) {
            if (games && strlen(e->d_name) == 16 && strspn(e->d_name, "0123456789abcdefABCDEF") == 16) addModules(path, false);
        } else if (dot && !strcasecmp(dot, ".nso") && g_module_count < 128 && !stat(path, &st)) {
            strcpy(g_modules[g_module_count].path, path);
            g_modules[g_module_count++].size = (size_t)st.st_size;
        }
    }
    closedir(dir);
}

// A plugin's folder can be anywhere, and kaiHEN doesn't tell which are in use. It has a core.nso, a plugins folder or both.
static void findModules(const char *folder, int deeper) {
    DIR *dir = opendir(strcmp(folder, "sdmc:") ? folder : "sdmc:/");
    if (!dir) return;
    for (struct dirent *e; (e = readdir(dir));) {
        char path[160];
        struct stat st;
        if (e->d_name[0] == '.' || snprintf(path, sizeof path, "%s/%s", folder, e->d_name) >= (int)sizeof path) continue;
        if (e->d_type != DT_DIR) {
            if (strcasecmp(e->d_name, "core.nso") || g_module_count == 128 || stat(path, &st)) continue;
            strcpy(g_modules[g_module_count].path, path);
            g_modules[g_module_count++].size = (size_t)st.st_size;
            continue;
        }
        if (!strcasecmp(e->d_name, "plugins")) addModules(path, true);
        if (deeper && strcasecmp(e->d_name, "Nintendo")) findModules(path, deeper - 1);
    }
    closedir(dir);
}

const char *addedByPlugin(const void *data, size_t size) {
    static bool looked;
    if (!looked) {
        findModules("sdmc:", 3);
        findModules("sdmc:/kaihen/plugins", 3);
    }
    looked = true;
    for (uint32_t i = 0; i < g_module_count; i++)
        if (g_modules[i].size == size && sameFile(g_modules[i].path, data, size)) return g_modules[i].path + strlen("sdmc:");
    return NULL;
}
