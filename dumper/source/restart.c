// SPDX-License-Identifier: MIT
#include "restart.h"

#include "../copy32/copy32.h"
#include "copied.h"
#include "dump.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define STATE OUT "/restart.txt"
#define CONTENTS "sdmc:/kaihen/contents"

__asm__(".section .rodata.loader, \"a\"\n"
        ".balign 16\n"
        "g_loader: .incbin \"loader.nso\"\n"
        "g_loader_end: .byte 0\n"
        ".balign 16\n"
        "g_copy32: .incbin \"copy32.nso\"\n"
        "g_copy32_end: .byte 0\n"
        ".previous\n");
extern const uint8_t g_loader[] __attribute__((visibility("hidden"))), g_loader_end[] __attribute__((visibility("hidden")));
extern const uint8_t g_copy32[] __attribute__((visibility("hidden"))), g_copy32_end[] __attribute__((visibility("hidden")));

static size_t loaderSize(void) { return (size_t)(g_loader_end - g_loader); }
static size_t copy32Size(void) { return (size_t)(g_copy32_end - g_copy32); }

static void *readFile(const char *path, size_t *size) {
    struct stat st;
    if (stat(path, &st) || st.st_size <= 0 || st.st_size > 64 << 20) return NULL;
    FILE *f = fopen(path, "rb");
    void *data = f ? malloc((size_t)st.st_size) : NULL;
    const bool ok = data && fread(data, 1, (size_t)st.st_size, f) == (size_t)st.st_size;
    if (f) fclose(f);
    if (ok) return *size = (size_t)st.st_size, data;
    free(data);
    return NULL;
}

static bool sameFile(const char *path, const void *data, size_t size) {
    size_t have = 0;
    void *own = readFile(path, &have);
    const bool same = own && have == size && !memcmp(own, data, size);
    free(own);
    return same;
}

static bool writeFile(const char *path, const void *data, size_t size) {
    FILE *f = fopen(path, "wb");
    bool ok = f && fwrite(data, 1, size, f) == size;
    if (f && fclose(f)) ok = false;
    return ok && sameFile(path, data, size);
}

bool isLoader(const void *data, size_t size) {
    return (size == loaderSize() && !memcmp(data, g_loader, size)) || (size == copy32Size() && !memcmp(data, g_copy32, size)) || sameFile("sdmc:/kaihen/bin/game/main", data, size);
}

typedef struct {
    char folder[64], exefs[72], rtld[80];
} Place;

// All of a game's programs have the same folder, except that a Switch 2 program's starts with 04.
static Place placeOf(uint64_t program) {
    Place p;
    snprintf(p.folder, sizeof p.folder, CONTENTS "/%016llx", (unsigned long long)(program & ~0xFFFULL));
    snprintf(p.exefs, sizeof p.exefs, "%s/exefs", p.folder);
    snprintf(p.rtld, sizeof p.rtld, "%s/rtld", p.exefs);
    return p;
}

static bool loaderRemove(uint64_t program) {
    const Place p = placeOf(program);
    if (!sameFile(p.rtld, g_loader, loaderSize()) && !sameFile(p.rtld, g_copy32, copy32Size())) return true;  // anything else isn't nsd-dump's
    const int rc = remove(p.rtld);
    rmdir(p.exefs);  // these only go if nothing else is in them
    rmdir(p.folder);
    struct stat st;
    const bool gone = stat(p.rtld, &st) != 0;
    say("loader in %s: remove %d, %s\n", p.exefs, rc, gone ? "gone" : "still there");
    return gone;
}

bool restartClean(uint64_t program) {
    const uint64_t rest = program & ~(0xFFULL << 56);
    const bool first = loaderRemove(1ULL << 56 | rest), second = loaderRemove(4ULL << 56 | rest);
    return first && second;
}

void restartDone(void) {
    remove(STATE);
    remove(RESTART_COPY);
    copiedDelete();
}

bool restartResumed(const char *self, uint64_t program, Restart *r) {
    unsigned usb = 0, next = 0, visited = 0, parts = 0, copied = 0;
    FILE *f = fopen(STATE, "r");
    const bool read = f && fscanf(f, "%u %u %x %u %u", &usb, &next, &visited, &parts, &copied) == 5;
    if (f) fclose(f);
    remove(STATE);
    const bool resumed = read && self && !strcmp(self, RESTART_COPY) && next == (program & 0xF);
    *r = (Restart){0};
    if (resumed) *r = (Restart){usb != 0, copied != 0, (uint8_t)next, visited, parts};
    if (read) say("restarted as program %u, over %#x so far: %s\n", next, visited, resumed ? "yes" : "not this one");
    return resumed;
}

static bool layeredFsOn(void) {
    char line[32] = "";
    FILE *f = fopen("sdmc:/kaihen/layeredfs/status.txt", "r");
    if (!f) return false;
    const bool on = fgets(line, sizeof line, f) && !strncmp(line, "LayeredFS: on", 13);
    fclose(f);
    return on;
}

// Leaves copy32 what it needs.
static bool copy32Prepare(const Start *start, const Restart *r, const char *rtld) {
    Copy32In in = {.magic = COPY32_MAGIC, .next = r->next, .program = start->program, .manual = start->manual};
    snprintf(in.rtld, sizeof in.rtld, "%s", rtld + strlen("sdmc:"));
    copiedDelete();
    return writeFile("sdmc:" COPY32_LOADER, g_loader, loaderSize()) && writeFile("sdmc:" COPY32_IN, &in, sizeof in);
}

bool restartPlace(const char *self, const Start *start, const Restart *r, char problem[128]) {
    const Place p = placeOf(start->program);
    struct stat st;
    size_t size = 0;
    if (!layeredFsOn()) return snprintf(problem, 128, "kaiHEN's LayeredFS is off"), false;
    if (!stat(p.exefs, &st)) return snprintf(problem, 128, "the game has a mod in %.80s", p.exefs + strlen("sdmc:")), false;
    void *own = self ? readFile(self, &size) : NULL;
    if (!own) return snprintf(problem, 128, "nsd-dump can't read its own file"), false;
    bool ok = !strcmp(self, RESTART_COPY) || writeFile(RESTART_COPY, own, size);
    free(own);

    FILE *f = ok ? fopen(STATE, "w") : NULL;
    ok = f && fprintf(f, "%u %u %x %u %u\n", r->usb, r->next, (unsigned)r->visited, r->parts, r->copied) > 0;
    if (f && fclose(f)) ok = false;
    if (ok && start->copy) ok = copy32Prepare(start, r, p.rtld);
    if (ok) {
        mkdir(CONTENTS, 0777);
        mkdir(p.folder, 0777);
        mkdir(p.exefs, 0777);
        ok = start->copy ? writeFile(p.rtld, g_copy32, copy32Size()) : writeFile(p.rtld, g_loader, loaderSize());
    }
    say("%s in %s: %s\n", start->copy ? "copy32" : "loader", p.exefs, ok ? "placed" : "couldn't be placed");
    if (ok) return true;
    remove(p.rtld);
    rmdir(p.exefs);
    rmdir(p.folder);
    restartDone();
    return snprintf(problem, 128, "the SD card can't be written"), false;
}
