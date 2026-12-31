// SPDX-License-Identifier: MIT
// nsd-sigs: writes the code info of every installed program to sdmc:/switch/nsd-sigs/signatures.bin, for `nsdtool legacy add-sig`. That
// is for dumps from before nsd-dump kept them. What it did is in log.txt, next to it.
#include "../../dumper/source/dump.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define OUT "sdmc:/switch/nsd-sigs"
#define FILE_PATH OUT "/signatures.bin"
#define PARTIAL_PATH OUT "/signatures.partial"
#define MAGIC "NSDSIGS1"
#define MOST_GAMES 2048
#define MOST_SIGNATURES 8192

typedef struct {
    NsdId id;
    u8 info[NSD_CODE_INFO_SIZE];
} Signature;

u64 g_program;
static FILE *g_log;
static PadState g_pad;
static Signature *g_list;
static uint32_t g_count;

static void vsay(bool screen, const char *fmt, va_list ap) {
    va_list again;
    va_copy(again, ap);
    if (g_log) {
        vfprintf(g_log, fmt, ap);
        fflush(g_log);
    }
    if (screen) {
        vprintf(fmt, again);
        consoleUpdate(NULL);
    }
    va_end(again);
}

void say(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsay(false, fmt, ap);
    va_end(ap);
}

void show(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsay(true, fmt, ap);
    va_end(ap);
}

bool wantsStop(void) {
    padUpdate(&g_pad);
    return !appletMainLoop() || (padGetButtons(&g_pad) & HidNpadButton_B);
}

// Keeps what earlier runs found, as cartridges come one at a time.
static bool load(void) {
    char magic[8];
    FILE *f = fopen(FILE_PATH, "rb");
    if (!f) return true;
    const bool ok = fread(magic, 1, 8, f) == 8 && !memcmp(magic, MAGIC, 8);
    if (ok) g_count = (uint32_t)fread(g_list, sizeof *g_list, MOST_SIGNATURES, f);
    fclose(f);
    return ok;
}

static bool save(void) {
    FILE *f = fopen(PARTIAL_PATH, "wb");
    bool ok = f && fwrite(MAGIC, 1, 8, f) == 8 && fwrite(g_list, sizeof *g_list, g_count, f) == g_count;
    if (f && fclose(f)) ok = false;
    if (!ok) return false;
    remove(FILE_PATH);
    return !rename(PARTIAL_PATH, FILE_PATH);
}

static bool keep(const Content *c) {
    uint32_t i = 0;
    while (i < g_count && memcmp(&g_list[i].id, &c->id, sizeof c->id)) i++;
    if (i == MOST_SIGNATURES) return false;
    g_list[i].id = c->id;
    memcpy(g_list[i].info, c->code_info, NSD_CODE_INFO_SIZE);
    if (i == g_count) g_count++;
    return true;
}

static bool have(const NsdId *id) {
    for (uint32_t i = 0; i < g_count; i++)
        if (!memcmp(&g_list[i].id, id, sizeof *id)) return true;
    return false;
}

static void run(void) {
    static u64 games[MOST_GAMES];
    if (!consoleOpen()) {
        show("The console's services can't be opened. The log says which.\n");
        return;
    }
    if (!load()) {
        show("/switch/nsd-sigs/signatures.bin isn't a signature file. Move it away first.\n");
        return;
    }
    const uint32_t before = g_count, count = findApplications(games, MOST_GAMES);
    static char again[MOST_GAMES][128];
    uint32_t failed = 0, done = 0;
    show("%u games are installed. Hold B to stop.\n\n", (unsigned)count);
    for (uint32_t g = 0; g < count && !wantsStop(); g++) {
        g_program = games[g];
        contentsForget();
        say("\n");
        if (!findContents()) continue;
        bool missing = false;
        for (uint32_t i = 0; i < g_content_count; i++) missing |= g_contents[i].type == NsdContent_Program && !have(&g_contents[i].id);
        if (!missing) {
            done++;
            continue;
        }
        char name[128], version[32];
        gameName(name, version);
        if (!name[0]) snprintf(name, sizeof name, "%016llx", (unsigned long long)games[g]);
        uint32_t good = 0, all = 0, bad = 0;
        for (uint32_t i = 0; i < g_content_count; i++) {
            Content *c = &g_contents[i];
            char problem[128] = "";
            if (c->type != NsdContent_Program) continue;
            const CodeInfoResult result = have(&c->id) ? CodeInfo_Read : codeInfoRead(c, problem);
            if (result != CodeInfo_NotNeeded) all++;
            if (result == CodeInfo_Read && (!c->code_info || keep(c))) {
                good++;
                continue;
            }
            bad += result != CodeInfo_NotNeeded;
            say("  %s v%u, program %u: %s\n", recordName(g_records[c->record].key.type), g_records[c->record].key.version, c->id_offset, problem);
        }
        if (all) show("%s: %u of %u\n", name, (unsigned)good, (unsigned)all);
        else show("%s: skipped, as a homebrew installer made it\n", name);
        if (bad) strcpy(again[failed++], name);
    }
    contentsForget();
    if (!save()) {
        show("\nThe signature file can't be written.\n");
        return;
    }
    show("\n%u signatures, %u of them new, are in /switch/nsd-sigs/signatures.bin.\n", (unsigned)g_count, (unsigned)(g_count - before));
    if (done) show("%u games were done before.\n", (unsigned)done);
    if (failed) show("\nThese can only be read while they run. Open hbmenu over each one, and nsd-sigs there:\n");
    for (uint32_t i = 0; i < failed; i++) show("  %s\n", again[i]);
    show("\nFor cartridges, put in the next one and open nsd-sigs again. It adds to the same file.\n");
}

int main(void) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeAny(&g_pad);
    mkdir("sdmc:/switch", 0777);
    mkdir(OUT, 0777);
    g_log = fopen(OUT "/log.txt", "w");
    show("nsd-sigs %s\n\n", APP_VERSION);
    g_list = malloc(MOST_SIGNATURES * sizeof *g_list);
    if (g_list) run();
    consoleClose();
    say("end\n");
    if (g_log) fclose(g_log);
    printf("\nPress + to go back to hbmenu.\n");
    while (appletMainLoop()) {
        padUpdate(&g_pad);
        if (padGetButtonsDown(&g_pad) & HidNpadButton_Plus) break;
        consoleUpdate(NULL);
    }
    consoleExit(NULL);
    return 0;
}
