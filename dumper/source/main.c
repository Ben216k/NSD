// SPDX-License-Identifier: MIT
// nsd-dump: writes the game hbmenu was opened over to <name> [<program ID>][v<version>].nsd, in sdmc:/switch/nsd-dump or in the
// nsd-dump folder of a USB drive. Nothing else on the console stays changed. What it did is in sdmc:/switch/nsd-dump/<program ID>.txt.
#include "copied.h"
#include "dump.h"
#include "restart.h"
#include "server_write.h"
#include "stage.h"
#include "usb_drive.h"
#include "usb_service.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <switch/applets/swkbd.h>

#define GROW (1ull << 30)

u64 g_program;
extern u32 __nx_applet_exit_mode;  // 1 closes the game through the system. 0 goes back to hbloader

static const char *g_self;      // this program's own file
static bool g_resumed;          // the game was restarted for this run
static Restart g_restart;
static Start g_start;  // the program to restart the game as, or none
static FILE *g_log;
static PadState g_pad;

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

static u64 waitFor(u64 buttons) {
    while (appletMainLoop()) {
        padUpdate(&g_pad);
        const u64 down = padGetButtonsDown(&g_pad) & buttons;
        if (down) return down;
        consoleUpdate(NULL);
    }
    return 0;
}

// The file -----------------------------------------------------------------------------------------------------------

typedef struct {
    bool usb;
    bool server;
    Stage stage;
    FsFileSystem *fs;
    FsFile file;
    char partial[FS_MAX_PATH], path[FS_MAX_PATH];
    char server_url[256];
    u64 room, end;  // the size it has on the card, and where the data ends
    u64 ticks;
    Result rc;
} Out;

static Result outRoom(Out *o, u64 size) {
    if (size <= o->room) return 0;
    Result rc = fsFileSetSize(&o->file, size > o->room + GROW ? size : o->room + GROW);
    if (R_SUCCEEDED(rc)) {
        o->room = size > o->room + GROW ? size : o->room + GROW;
        return rc;
    }
    rc = fsFileSetSize(&o->file, size);  // the card may be almost full
    if (R_SUCCEEDED(rc)) o->room = size;
    return rc;
}

static bool outPiece(void *ctx, uint64_t offset, const void *data, size_t n) {
    Out *o = ctx;
    Result rc;
    if (o->server) {
        rc = serverWrite(offset, data, n) ? 0 : MAKERESULT(Module_Libnx, LibnxError_IoError);
    } else if (o->usb) {
        rc = driveWrite(offset, data, n) ? 0 : MAKERESULT(Module_Libnx, LibnxError_IoError);
    } else {
        rc = outRoom(o, offset + n);
        if (R_SUCCEEDED(rc)) rc = fsFileWrite(&o->file, offset, data, n, FsWriteOption_None);
    }
    if (R_FAILED(rc)) {
        o->rc = rc;
        say("  write of %#zx at %#llx: %08X\n", n, (unsigned long long)offset, rc);
    }
    return R_SUCCEEDED(rc);
}

static int outWrite(void *ctx, uint64_t offset, const void *data, size_t n) {
    Out *o = ctx;
    const u64 start = armGetSystemTick();
    const bool ok = stageWrite(&o->stage, offset, data, n);
    if (offset + n > o->end) o->end = offset + n;
    o->ticks += armGetSystemTick() - start;
    return !ok;
}

static int outRead(void *ctx, uint64_t offset, void *out, size_t n) {
    Out *o = ctx;
    if (o->usb) return !driveRead(offset, out, n);
    u64 got = 0;
    return R_FAILED(fsFileRead(&o->file, offset, out, n, FsReadOption_None, &got)) || got != n;
}

static Result outOpen(Out *o, const char *name, u64 most, bool usb, const char *server_url) {
    if (!stageOpen(&o->stage, outPiece, o)) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    o->usb = usb;
    o->server = server_url && strlen(server_url) > 0;
    if (o->server) {
        snprintf(o->server_url, sizeof o->server_url, "%s", server_url);
        if (!serverOpen(o->server_url, name)) return MAKERESULT(Module_Libnx, LibnxError_IoError);
        snprintf(o->path, sizeof o->path, "%s on server", name);
        return 0;
    }
    if (usb) {
        snprintf(o->path, sizeof o->path, "nsd-dump/%s on the USB drive", name);
        return driveCreate(name, most) ? 0 : MAKERESULT(Module_Libnx, LibnxError_IoError);
    }
    o->fs = fsdevGetDeviceFileSystem("sdmc");
    if (!o->fs) return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    snprintf(o->path, sizeof o->path, "/switch/nsd-dump/%s", name);
    snprintf(o->partial, sizeof o->partial, "/switch/nsd-dump/%s.partial", name);
    fsFsDeleteFile(o->fs, o->partial);
    // FAT32 can't hold a file of 4 GiB. There, HOS splits it into parts in a folder that it shows as one file.
    const u64 limit = 1ull << 32;
    u32 option = 0;
    if (most >= limit) {
        if (R_SUCCEEDED(fsFsCreateFile(o->fs, o->partial, limit, 0))) fsFsDeleteFile(o->fs, o->partial);
        else option = FsCreateOption_BigFile;
    }
    Result rc = fsFsCreateFile(o->fs, o->partial, 0, option);
    say("create, option %u: %08X\n", option, rc);
    if (R_SUCCEEDED(rc)) rc = fsFsOpenFile(o->fs, o->partial, FsOpenMode_Read | FsOpenMode_Write | FsOpenMode_Append, &o->file);
    return rc;
}

static u64 cardSpace(void) {
    s64 space = 0;
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    return sd && R_SUCCEEDED(fsFsGetFreeSpace(sd, "/", &space)) && space > 0 ? (u64)space : 0;
}

// Gives the file its size and its name, or deletes it if keep is false.
static Result outClose(Out *o, bool keep) {
    Result rc = 0;
    stageClose(&o->stage);
    if (o->server) {
        if (keep && !serverFinish(o->end)) rc = MAKERESULT(Module_Libnx, LibnxError_IoError);
        serverClose();
        return rc;
    }
    if (o->usb) {
        if (keep && !driveFinish(o->end)) rc = MAKERESULT(Module_Libnx, LibnxError_IoError);
        driveClose();
        return rc;
    }
    fsFileClose(&o->file);
    if (keep) {
        fsFsDeleteFile(o->fs, o->path);
        rc = fsFsRenameFile(o->fs, o->partial, o->path);
        if (R_SUCCEEDED(rc)) rc = fsFsCommit(o->fs);
    }
    if (!keep || R_FAILED(rc)) fsFsDeleteFile(o->fs, o->partial);
    return rc;
}

// Dumping ------------------------------------------------------------------------------------------------------------

typedef struct {
    const NsdWriter *writer;
    u64 shown;
} Meter;

static bool progress(void *ctx, uint64_t done, uint64_t total) {
    Meter *m = ctx;
    const u64 now = armGetSystemTick();
    if (m->shown && armTicksToNs(now - m->shown) < 500000000ULL) return true;
    m->shown = now;
    appletReportUserIsActive();  // so that the console doesn't dim or sleep
    char line[64];
    snprintf(line, sizeof line, "%s, %llu%%. Hold B to stop.", m->writer->matching ? "comparing with the base" : "writing",
             (unsigned long long)(total ? done * 100 / total : 0));
    printf("\r  %-54s", line);  // as wide as the longest, to cover the last one
    consoleUpdate(NULL);
    return !wantsStop();
}

static bool copyStep(uint64_t done, uint64_t total) {
    static u64 shown;
    const u64 now = armGetSystemTick();
    if (shown && armTicksToNs(now - shown) < 500000000ULL) return true;
    shown = now;
    printf("\r  reading, %llu%%. Hold B to stop.  ", (unsigned long long)(total ? done * 100 / total : 0));
    consoleUpdate(NULL);
    return !wantsStop();
}

// The contents to store, in the order SPEC.md gives.
static uint32_t fileOrder(const Content *order[MAX_CONTENTS]) {
    static NsdRecord records[MAX_RECORDS];
    static NsdId ids[MAX_CONTENTS];
    uint32_t record_count = 0, count = 0;
    for (uint32_t i = 0; i < g_record_count; i++)
        if (!g_records[i].left_out) records[record_count++] = g_records[i].record;
    for (uint32_t i = 0; i < g_content_count; i++) {
        bool there = g_records[g_contents[i].record].left_out;  // several records can list the same content
        for (uint32_t k = 0; !there && k < count; k++) there = !memcmp(&ids[k], &g_contents[i].id, sizeof ids[k]);
        if (!there) ids[count++] = g_contents[i].id;
    }
    nsdFileOrder(records, record_count, ids, count);
    for (uint32_t i = 0; i < count; i++)
        for (uint32_t k = 0; k < g_content_count; k++)
            if (!g_records[g_contents[k].record].left_out && !memcmp(&g_contents[k].id, &ids[i], sizeof ids[i])) order[i] = &g_contents[k];
    return count;
}

// The base that a content can be a patch over, or NULL.
static const Content *baseOf(const Content *c) {
    static NsdRecord kept[MAX_RECORDS];
    uint32_t count = 0;
    for (uint32_t i = 0; i < g_record_count; i++)
        if (!g_records[i].left_out) kept[count++] = g_records[i].record;
    NsdContent want = {.id = c->id, .type = c->type, .id_offset = c->id_offset};
    const NsdContent *base = c->type == NsdContent_Meta ? NULL : nsdBaseOf(kept, count, &g_records[c->record].record, &want);
    for (uint32_t i = 0; base && i < g_content_count; i++)
        if (!memcmp(&g_contents[i].id, &base->id, sizeof base->id)) return &g_contents[i];
    return NULL;
}

// left are the contents that are stored after it.
static int addContent(NsdWriter *w, const Content *c, const Content *const *left, uint32_t left_count) {
    static Opened o, base;
    char problem[128];
    if (!contentOpen(c, &o, problem)) {
        show("  %s\n", problem);
        return NSD_IO;
    }
    const Content *of = baseOf(c);
    const bool patch = of && contentOpen(of, &base, problem);
    for (uint32_t i = 0; patch && i < o.input.section_count; i++) {
        NsdSectionInput *in = &o.input.sections[i];
        for (uint32_t k = 0; in->kind == NsdKind_RomFs && k < base.input.section_count; k++) {
            const NsdSectionInput *b = &base.input.sections[k];
            if (b->kind != NsdKind_RomFs || b->index != in->index) continue;
            in->kind = NsdKind_Patch;
            in->base_id = of->id;
            in->base_index = b->index;
            in->base = b->image;
        }
    }
    uint32_t patches = 0;
    for (uint32_t i = 0; i < left_count; i++) patches += !left[i]->part && baseOf(left[i]) == c;
    for (uint32_t i = 0; i < o.input.section_count; i++)
        if (o.input.sections[i].kind == NsdKind_RomFs) o.input.sections[i].later_patches = patches;
    const int rc = nsdWriterAdd(w, &o.input);
    if (patch) contentClose(&base);
    contentClose(&o);
    return rc;
}

static int threads(void) {
    u64 mask = 0;
    return R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && mask ? __builtin_popcountll(mask) : 3;
}

// The console gives an add-on without its update if it couldn't apply it.
static bool addOnsUpdated(const Nsd *nsd, char problem[256]) {
    for (uint32_t i = 0; i < nsd->record_count; i++) {
        const NsdRecord *r = &nsd->records[i];
        for (uint32_t k = 0; r->type == NsdMeta_DataPatch && k < r->count; k++) {
            const NsdContent *c = &r->contents[k], *b = nsdBaseOf(nsd->records, nsd->record_count, r, c);
            const NsdEntry *update = nsdFind(nsd, &c->id), *base = b ? nsdFind(nsd, &b->id) : NULL;
            if (!update || !base || memcmp(update->ncd.sections[0].sha256, base->ncd.sections[0].sha256, 32)) continue;
            say("add-on update %016llx changes nothing, %llu bytes\n", (unsigned long long)r->id, (unsigned long long)c->size);
            if (c->size == EMPTY_PATCH) continue;
            snprintf(problem, 256, "the console gave an add-on without its update");
            return false;
        }
    }
    return true;
}

static void logHashes(const Nsd *nsd) {
    for (uint32_t i = 0; i < nsd->record_count; i++) {
        const NsdRecord *r = &nsd->records[i];
        char *text, hex[65];
        u8 sha256[32];
        if (nsdRecordText(nsd, r, &text)) continue;
        sha256CalculateHash(sha256, text, strlen(text));
        for (unsigned b = 0; b < 32; b++) snprintf(hex + 2 * b, 3, "%02x", sha256[b]);
        say("dump hash: %016llx v%u %s: %s\n", (unsigned long long)r->id, r->version, recordName(r->type), hex);
        free(text);
    }
}

static void getServerUrl(char *buf, size_t size) {
    buf[0] = '\0';
    
    show("\nEnter server URL (e.g. 192.168.0.12:8080): ");
    consoleUpdate(NULL);

    SwkbdConfig config;
    if (R_FAILED(swkbdCreate(&config, 0))) {
        return;
    }

    swkbdConfigMakePresetDefault(&config);
    swkbdConfigSetInitialCursorPos(&config, 1);
    swkbdConfigSetReturnButtonFlag(&config, 1);
    swkbdConfigSetBlurBackground(&config, 1);
    swkbdConfigSetGuideText(&config, "192.168.0.12:8080");

    Result rc = swkbdShow(&config, buf, size);
    swkbdClose(&config);

    if (R_FAILED(rc)) {
        buf[0] = '\0';
    } else {
        say("Server URL: %s\n", buf);
    }
}

static bool initServer(const char *url) {
    if (!url || url[0] == '\0') {
        say("Server URL is empty.\n");
        return false;
    }
    if (!socketInit()) {
        say("Socket init failed.\n");
        return false;
    }
    if (!serverPing(url)) {
        say("Could not reach server at %s.\n", url);
        return false;
    }
    say("Server connected: %s\n", url);
    return true;
}

static bool dump(const char *name, u64 most, bool usb, const char *server_url) {
    static const Content *order[MAX_CONTENTS];
    static char texts[2 * MAX_CONTENTS][48];
    static const char *names[2 * MAX_CONTENTS];
    const uint32_t count = fileOrder(order);
    for (uint32_t i = 0; i < count; i++) {
        const Content *c = order[i];
        nsdIdText(&c->id, texts[i]);
        strcat(texts[i], c->type == NsdContent_Meta ? ".cnmt.ncd" : ".ncd");
        names[i] = texts[i];
    }
    uint32_t total = count;
    for (uint32_t i = 0; i < count; i++) {
        if (!order[i]->code_info) continue;
        nsdIdText(&order[i]->id, texts[total]);
        strcat(texts[total], ".codeinfo");
        names[total] = texts[total];
        total++;
    }

    static Out out;
    memset(&out, 0, sizeof out);
    Result rc = outOpen(&out, name, most, usb, server_url);
    if (R_FAILED(rc)) {
        show("The file can't be created (%08X).\n", rc);
        stageClose(&out.stage);
        if (out.server) serverClose();
        else if (usb) driveClose();
        return false;
    }
    const u64 start = armGetSystemTick();
    NsdWriter w;
    const int workers = threads();
    int error = nsdWriterOpen(&w, (NsdSink){outWrite, &out}, names, total, NSD_DEFAULT_EXPONENT, NSD_DEFAULT_LEVEL, workers);
    Meter meter = {.writer = &w};
    w.progress = progress;
    w.progress_ctx = &meter;
    say("%d threads\n", workers);
    for (uint32_t i = 0; !error && i < count; i++) {
        const Content *c = order[i];
        const u64 from = armGetSystemTick(), read = g_read_ticks, bytes = g_read_bytes, written = out.ticks, at = out.end;
        show("[%u/%u] %s, %s\n", (unsigned)i + 1, (unsigned)count, recordName(g_records[c->record].key.type), contentName(c->type));
        error = c->part ? nsdWriterCopy(&w, &c->part->entry) : addContent(&w, c, &order[i + 1], count - i - 1);
        printf("\r                                                        \r");
        say("  %.1f s: %.2f GB read in %.1f s, %.2f GB written in %.1f s\n", armTicksToNs(armGetSystemTick() - from) / 1e9,
            (g_read_bytes - bytes) / 1e9, armTicksToNs(g_read_ticks - read) / 1e9, (out.end - at) / 1e9, armTicksToNs(out.ticks - written) / 1e9);
    }
    for (uint32_t i = 0; !error && i < count; i++)
        if (order[i]->code_info) error = nsdWriterAddCodeInfo(&w, order[i]->code_info);
    if (!error) error = nsdWriterClose(&w);
    if (!error && !stageFlush(&out.stage)) error = NSD_IO;
    nsdWriterFree(&w);

    // Opening it checks that it is complete, before it gets its name.
    char problem[256] = "";
    if (!error && (usb || (R_SUCCEEDED(rc = fsFileSetSize(&out.file, out.end)) && R_SUCCEEDED(rc = fsFileFlush(&out.file))))) {
        Nsd nsd;
        error = nsdOpen(&nsd, (NsdSource){outRead, &out, out.end}, problem);
        if (!error) {
            logHashes(&nsd);
            if (!addOnsUpdated(&nsd, problem)) error = NSD_INPUT;
            nsdClose(&nsd);
        }
    }
    if (R_FAILED(out.rc)) rc = out.rc;
    const Result closed = outClose(&out, !error && R_SUCCEEDED(rc));
    if (R_SUCCEEDED(rc)) rc = closed;
    if (error || R_FAILED(rc)) {
        if (error == NSD_CANCELLED) show("\nStopped. Nothing was kept.\n");
        else if (modIsRunning()) show("\nThis game was started with a mod on. Close the game and start it again. Nothing was kept.\n");
        else if (usb && (R_FAILED(out.rc) || !error)) show("\nThe dump failed: the USB drive is full or was unplugged. If its nsd-dump folder has a .partial file, delete it.\n");
        else show("\nThe dump failed: %s (%08X). Nothing was kept.\n", problem[0] ? problem : nsdError(error), rc);
        return false;
    }
    const double seconds = armTicksToNs(armGetSystemTick() - start) / 1e9;
    show("\nDone: %.2f GB in %.0f min %.0f s.\n%s\n", out.end / 1e9, (double)(int)(seconds / 60), seconds - 60 * (int)(seconds / 60), out.path);
    return true;
}

// Parts --------------------------------------------------------------------------------------------------------------

static int partRead(void *ctx, uint64_t offset, void *out, size_t n) {
    u64 got = 0;
    return R_FAILED(fsFileRead(ctx, offset, out, n, FsReadOption_None, &got)) || got != n;
}

static void partName(const Content *c, char name[48]) {
    nsdIdText(&c->id, name);
    strcat(name, ".part");
}

// Opens a content's part, which stays open until nsd-dump closes.
static bool partFind(Content *c) {
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    char name[48], path[FS_MAX_PATH] = {0}, problem[128] = "";
    partName(c, name);
    snprintf(path, sizeof path, "/switch/nsd-dump/%s", name);
    FsFile *file = calloc(1, sizeof *file);
    Part *p = calloc(1, sizeof *p);
    uint8_t *prefix = calloc(1, NSD_PREFIX_SIZE);
    s64 size = 0;
    int error = NSD_IO;
    if (sd && file && p && prefix && R_SUCCEEDED(fsFsOpenFile(sd, path, FsOpenMode_Read, file))) {
        if (R_SUCCEEDED(fsFileGetSize(file, &size)) && contentPrefix(c, prefix, problem))
            error = partOpen(p, (NsdSource){partRead, file, (u64)size}, &c->id, c->size, prefix);
        say("  %s: %s\n", name, error ? problem[0] ? problem : nsdError(error) : "opened");
        if (error) fsFileClose(file);
    }
    free(prefix);
    if (!error && p->has_code_info && (c->code_info = malloc(NSD_CODE_INFO_SIZE))) memcpy(c->code_info, p->code_info, NSD_CODE_INFO_SIZE);
    if (error || (p->has_code_info && !c->code_info)) {
        free(p);
        free(file);
        return false;
    }
    for (uint32_t i = 0; i < p->ncd.section_count; i++) c->sections |= 1u << p->ncd.sections[i].index;
    memcpy(c->build, p->build, sizeof c->build);
    c->part = p;
    return true;
}

static void partsClose(void) {
    for (uint32_t i = 0; i < g_content_count; i++) {
        Content *c = &g_contents[i];
        if (!c->part) continue;
        FsFile *file = c->part->file.ctx;
        partClose(c->part);
        fsFileClose(file);
        free(c->part);
        free(file);
        c->part = NULL;
    }
}

static void partDelete(const Content *c) {
    FsFileSystem *sd = fsdevGetDeviceFileSystem("sdmc");
    char name[48], path[FS_MAX_PATH] = {0};
    partName(c, name);
    snprintf(path, sizeof path, "/switch/nsd-dump/%s", name);
    if (sd && R_SUCCEEDED(fsFsDeleteFile(sd, path))) say("%s deleted\n", name);
}

static bool partSave(const Content *c) {
    static Out out;
    memset(&out, 0, sizeof out);
    char name[48], ncd[48], info[48], problem[128] = "";
    partName(c, name);
    nsdIdText(&c->id, ncd);
    nsdIdText(&c->id, info);
    strcat(ncd, ".ncd");
    strcat(info, ".codeinfo");
    const char *names[] = {ncd, info};
    Result rc = outOpen(&out, name, c->size, false, NULL);
    if (R_FAILED(rc)) {
        show("The file can't be created (%08X).\n", rc);
        stageClose(&out.stage);
        return false;
    }
    NsdWriter w;
    int error = nsdWriterOpen(&w, (NsdSink){outWrite, &out}, names, c->code_info ? 2 : 1, NSD_DEFAULT_EXPONENT, NSD_DEFAULT_LEVEL, threads());
    Meter meter = {.writer = &w};
    w.progress = progress;
    w.progress_ctx = &meter;
    if (!error) error = addContent(&w, c, NULL, 0);
    printf("\r                                                        \r");
    if (!error && c->code_info) error = nsdWriterAddCodeInfo(&w, c->code_info);
    if (!error) error = nsdWriterClose(&w);
    if (!error && !stageFlush(&out.stage)) error = NSD_IO;
    nsdWriterFree(&w);
    if (!error && R_SUCCEEDED(rc = fsFileSetSize(&out.file, out.end)) && R_SUCCEEDED(rc = fsFileFlush(&out.file))) {
        static Part part;
        uint8_t *prefix = calloc(1, NSD_PREFIX_SIZE);
        error = !prefix ? NSD_MEMORY : !contentPrefix(c, prefix, problem) ? NSD_IO : partOpen(&part, (NsdSource){outRead, &out, out.end}, &c->id, c->size, prefix);
        if (!error) partClose(&part);
        free(prefix);
    }
    if (R_FAILED(out.rc)) rc = out.rc;
    if (!error && modIsRunning()) error = NSD_INPUT;
    const Result closed = outClose(&out, !error && R_SUCCEEDED(rc));
    if (R_SUCCEEDED(rc)) rc = closed;
    if (error == NSD_CANCELLED) show("\nStopped. Nothing was kept.\n");
    else if (modIsRunning()) show("\nThis game was started with a mod on. Close the game and start it again. Nothing was kept.\n");
    else if (error || R_FAILED(rc)) show("\nIt couldn't be saved: %s (%08X). Nothing was kept.\n", problem[0] ? problem : nsdError(error), rc);
    else say("%s, %llu bytes\n", out.path, (unsigned long long)out.end);
    return !error && R_SUCCEEDED(rc);
}

// Jamboree -----------------------------------------------------------------------------------------------------------
//
// The original game can't open Jamboree TV's program as the game does. If it can't be opened by its path either, the dump takes two runs:
// the one over Jamboree TV saves its program as part 1, and the one over the original game then dumps everything with it.

// Jamboree TV's program. NULL for every other game, and for Jamboree without its Switch 2 Edition.
static Content *jamboreeTv(void) {
    for (uint32_t i = 0; i < g_content_count; i++) {
        Content *c = &g_contents[i];
        if (c->type == NsdContent_Program && c->program == JAMBOREE_TV && !olderUpdate(c->record)) return c;
    }
    return NULL;
}

// Whether all of it can be read from the original game.
static bool tvOpens(const Content *tv) {
    static Opened o;
    char problem[128];
    bool romfs = false;
    say("Jamboree TV from the original game:\n");
    const bool ok = contentOpen(tv, &o, problem);
    for (uint32_t i = 0; ok && i < o.input.section_count; i++) romfs |= o.input.sections[i].index == 1;
    say("  %s\n", !ok ? problem : romfs ? "opened" : "it has no RomFS");
    if (ok) contentClose(&o);
    return ok && romfs;
}

static void sayPartOne(void) {
    show("\nGood morning, Mario Party! This game is special, so the process for dumping it\n"
         "is unique.\n\n"
         "Please close Jamboree to the HOME Menu, then launch it WITHOUT HOLDING R.\n"
         "Navigate to Jamboree TV, start holding R, and press A. Keep holding R until\n"
         "hbmenu opens.\n\n"
         "This will launch hbmenu over Jamboree TV specifically, so you can launch\n"
         "nsd-dump and start PART 1 of the dump.\n");
}

// False if the player chose to go back.
static bool savePart(const Content *tv) {
    char name[48], path[96];
    struct stat st;
    partName(tv, name);
    snprintf(path, sizeof path, OUT "/%s", name);
    show("\nHello from Jamboree TV! Today we are live from the cursed game!\n\n"
         "You will need to dump this game twice, once over Jamboree TV and once over\n"
         "the original game. Once this dump is finished, YOU WILL NOT HAVE THE COMPLETE\n"
         "DUMP. But you can start here! Once this is done, you will need to relaunch\n"
         "hbmenu over the original game from the HOME Menu.\n");
    if (!stat(path, &st)) show("\nPart 1 is already saved, so you can go straight to the original game. Saving it\n"
                                 "again replaces it.\n");
    show("\nPress A to save the first part, or + to go back.\n\n");
    if (!(waitFor(HidNpadButton_A | HidNpadButton_Plus) & HidNpadButton_A)) return false;
    if (!partSave(tv)) return true;
    show("Part 1 is saved.\n\n"
         "YOU ARE NOT DONE YET.\n\n"
         "Close this game, then from the HOME Menu, start hbmenu over Jamboree with R\n"
         "like you normally do (not from within the game this time). You will be given\n"
         "the next step there to complete the dump.\n");
    return true;
}

// Restarting ---------------------------------------------------------------------------------------------------------
//
// A program whose main.npdm doesn't list the game's other ones can't read their updates. Then nsd-dump runs over each of them. Every run
// saves what only it can read, and the last one dumps everything. HOME doesn't start them all, but a program can have the system restart
// the game as another one that the game's control.nacp allows.

#define COPY_SPARE (100ull << 20)  // to leave free next to copy32's copy

static bool ofRunning(const Content *c) { return (c->program & 0xF) == (g_program & 0xF); }

static bool needsProgram(const Content *c) {
    return (c->type == NsdContent_Program || c->type == NsdContent_HtmlDocument) && g_records[c->record].key.type == NcmContentMetaType_Patch &&
           !olderUpdate(c->record);
}

// Opens what the runs over the other programs saved.
static void partsFind(void) {
    for (uint32_t i = 0; i < g_content_count; i++)
        if (needsProgram(&g_contents[i]) && !ofRunning(&g_contents[i])) partFind(&g_contents[i]);
}

// hbloader is 64-bit, so it can't run in a 32-bit program.
static bool is32Bit(u64 program) {
    for (uint32_t i = 0; i < g_content_count; i++)
        if (g_contents[i].type == NsdContent_Program && g_contents[i].program == program && g_contents[i].is_32bit) return true;
    return false;
}

// How many programs still have to run. This one counts.
static unsigned programsLeft(void) {
    u32 seen = 1u << (g_program & 0xF);
    for (uint32_t i = 0; i < g_content_count; i++)
        if (g_contents[i].denied) seen |= 1u << (g_contents[i].program & 0xF);
    return (unsigned)__builtin_popcount(seen);
}

// The first other program that still has to run and is 32-bit or not, or 0.
static u64 programLeft(bool bits32) {
    for (uint32_t i = 0; i < g_content_count; i++)
        if (g_contents[i].denied && !ofRunning(&g_contents[i]) && is32Bit(g_contents[i].program) == bits32) return g_contents[i].program;
    return 0;
}

// What copy32's copy of a program takes on the SD card.
static u64 copySize(u64 program) {
    u64 need = 0;
    for (uint32_t i = 0; i < g_content_count; i++)
        if (needsProgram(&g_contents[i]) && g_contents[i].program == program) need += contentImageSize(&g_contents[i]);
    return need;
}

// The most that the parts and the dump should take. A stored content is rarely bigger than it is on the console.
static void dumpRoom(u64 copied, u64 *parts, u64 *whole) {
    *parts = *whole = 0;
    for (uint32_t i = 0; i < g_content_count; i++) {
        const Content *c = &g_contents[i];
        if (g_records[c->record].left_out) continue;
        *whole += c->size;
        if (needsProgram(c) && c->program != copied) *parts += c->size;
    }
}

static void dumpName(char name[256]) {
    char title[128], version[32];
    const u64 id = gameName(title, version);
    snprintf(name, 256, "%s%s[%016llX][v%s].nsd", title, title[0] ? " " : "", (unsigned long long)id, version[0] ? version : "0");
}

static void sayPart(void) {
    const unsigned part = (unsigned)__builtin_popcount(g_restart.visited) + 1;
    show("Part %u of %u: program %u\n\n", part < g_restart.parts ? part : g_restart.parts, g_restart.parts, (unsigned)(g_program & 0xF));
}

static void stayAwake(bool on) {
    const Result awake = appletSetAutoSleepDisabled(on), playing = appletSetMediaPlaybackState(on);
    say("kept awake, %d: %08X, %08X, %08X\n", on, awake, playing, appletReportUserIsActive());
}

// Saves what only this program can read, and has the game restarted as the next one. False if there is nothing left to read on the
// screen.
static bool restart(void) {
    // copy32 can't show or save anything but its copy, so it runs before the others. Then nsd-dump opens over the next one.
    const u64 copy = programLeft(true), other = programLeft(false), next = copy ? copy : other, then = other ? other : g_program;
    const unsigned left = programsLeft();
    if (!next || then >> 56 != 1) {
        show("\nThis game can't be dumped yet: its programs can't read each other's updates.\n");
        return true;
    }
    if (g_restart.visited >> (next & 0xF) & 1) {
        show("\nThis game can't be dumped yet: what nsd-dump saved over program %u can't be used.\n", (unsigned)(next & 0xF));
        return true;
    }
    for (uint32_t i = 0; i < g_content_count; i++) {
        const Content *c = &g_contents[i];
        const bool second32 = copy && is32Bit(c->program) && c->program != copy;
        if (!c->denied || (c->program >> 56 == 1 && !second32 && gameStarts((u8)(c->program & 0xF)))) continue;
        show("\nThis game can't be dumped yet. Program %u's update can only be read while that\n"
             "program runs. %s\n", (unsigned)(c->program & 0xF),
             c->program >> 56 != 1 ? "nsd-dump can only start Switch programs so far."
             : second32            ? "nsd-dump can only copy one 32-bit program so far."
                                   : "The game doesn't let the console start it.");
        return true;
    }
    const u64 space = cardSpace(), copied = copy ? copySize(copy) : 0;
    u64 parts, whole;
    dumpRoom(copy, &parts, &whole);
    say("needs %llu bytes for copies, %llu for parts and %llu for the dump, of %llu\n", (unsigned long long)copied, (unsigned long long)parts,
        (unsigned long long)whole, (unsigned long long)space);
    if (copy && space < copied + COPY_SPARE) {
        show("\nThe SD card needs %.1f GB of free space for a copy that is deleted again. It has\n%.1f GB.\n", (copied + COPY_SPARE) / 1e9, space / 1e9);
        return true;
    }
    if (!g_resumed) {
        char name[256], path[320];
        struct stat st;
        dumpName(name);
        snprintf(path, sizeof path, OUT "/%s", name);
        show("\n%s\n\n"
             "This game has %u programs. Each one's update can only be read while that program\n"
             "runs. nsd-dump will restart the game as each of them. You don't have to press\n"
             "anything in between.\n\n"
             "Don't close the game until it is done. You can hold B to stop it.\n\n"
             "This needs up to %.1f GB on the SD card while it runs. A dump to a USB drive\n"
             "still needs up to %.1f GB there. The SD card has %.1f GB free.\n",
             name, left, (copied + parts + whole) / 1e9, (copied + parts) / 1e9, space / 1e9);
        if (!stat(path, &st)) show("\nThis game is already dumped to the SD card. Dumping it there again replaces that\nfile.\n");
        show("\nPress A to dump it to the SD card, X for a USB drive, or + to go back.\n\n");
        const u64 down = waitFor(HidNpadButton_A | HidNpadButton_X | HidNpadButton_Plus);
        if (!(down & (HidNpadButton_A | HidNpadButton_X))) return false;
        g_restart.usb = !(down & HidNpadButton_A);
        g_restart.parts = left;
        sayPart();
    }
    stayAwake(true);
    bool saved = true;
    for (uint32_t i = 0; saved && i < g_content_count; i++) {
        Content *c = &g_contents[i];
        if (!needsProgram(c) || !ofRunning(c) || g_records[c->record].left_out) continue;
        show("Saving program %u's %s\n", (unsigned)(c->program & 0xF), c->type == NsdContent_Program ? "update" : "manual");
        saved = partFind(c) || partSave(c);
    }
    stayAwake(false);
    if (!saved) return true;
    g_restart.visited |= 1u << (g_program & 0xF);
    g_restart.next = (uint8_t)((copy ? then : next) & 0xF);
    g_start = (Start){.program = next, .copy = copy != 0};
    if (copy) {
        g_restart.visited |= 1u << (copy & 0xF);
        g_restart.copied = true;
        for (uint32_t i = 0; i < g_content_count; i++)
            if (needsProgram(&g_contents[i]) && g_contents[i].type == NsdContent_HtmlDocument && g_contents[i].program == copy) g_start.manual = true;
    }
    show("\nRestarting the game as program %u.\n", (unsigned)(next & 0xF));
    if (copy) show("Copying %.1f GB of its files (this may take a while).\n", copied / 1e9);  // this stays on the screen during the copy
    return true;
}

// Checking -----------------------------------------------------------------------------------------------------------

// A content that isn't an update is at least as big as its sections and their hashes, which take 32 bytes for each 16 KiB. What is left
// over is small, so anything bigger is a section that wasn't found. Compressed contents are smaller than their sections.
#define MOST_LEFT_OVER (512u << 10)

static bool accountedFor(const Content *c, u64 found) {
    const uint8_t record = g_records[c->record].key.type;
    if (record != NcmContentMetaType_Application && record != NcmContentMetaType_AddOnContent) return true;
    const u64 known = found + found / 512;
    if (c->size > known) say("  %llu bytes left over\n", (unsigned long long)(c->size - known));
    return c->size <= known + MOST_LEFT_OVER;
}

// An update's program has the RomFS its base has, with or without changes.
static uint32_t programsWithoutRomFs(void) {
    uint32_t bad = 0;
    for (uint32_t i = 0; i < g_content_count; i++) {
        const Content *c = &g_contents[i], *base = c->type == NsdContent_Program ? baseOf(c) : NULL;
        if (!base || !(base->sections & 2) || c->sections & 2 || g_records[c->record].left_out || c->denied) continue;
        show("  %s, Program: its RomFS wasn't found\n", recordName(g_records[c->record].key.type));
        bad++;
    }
    return bad;
}

// Each program's code is opened by its ID, so two with the same ID could give the same code by mistake.
static uint32_t programsWithSameCode(void) {
    uint32_t bad = 0;
    for (uint32_t i = 0; i < g_content_count; i++) {
        const Content *a = &g_contents[i];
        for (uint32_t k = 0; k < i; k++) {
            const Content *b = &g_contents[k];
            if (a->type != NsdContent_Program || b->type != NsdContent_Program || a->program != b->program || !(a->sections & b->sections & 1) ||
                g_records[a->record].left_out || g_records[b->record].left_out || memcmp(a->build, b->build, sizeof a->build)) continue;
            show("  %s v%u, Program: its code is the same as v%u's\n", recordName(g_records[a->record].key.type), g_records[a->record].key.version,
                 g_records[b->record].key.version);
            bad++;
        }
    }
    return bad;
}

typedef enum { Check_Failed, Check_Denied, Check_Whole } CheckResult;

// Opens everything once, so that a game that can't be dumped is known before anything is written.
static CheckResult check(u64 *most) {
    static Opened o;
    uint32_t bad = 0, repacked = 0, denied = 0;
    // The records first, as they say what updates what.
    for (int meta = 1; meta >= 0; meta--) {
        for (uint32_t i = 0; i < g_content_count; i++) {
            Content *c = &g_contents[i];
            Record *r = &g_records[c->record];
            if ((c->type == NsdContent_Meta) != meta) continue;
            char problem[128], id[33];
            nsdIdText(&c->id, id);
            say("%s %s\n", contentName(c->type), id);
            if (meta && !contentOriginal(c)) {
                show("  %s %016llx isn't an original install\n", recordName(r->key.type), (unsigned long long)r->key.id);
                repacked++;
            }
            if (c->part) {
                say("  from its part, %llu bytes\n", (unsigned long long)c->part->entry.size);
                *most += c->part->entry.size;
                continue;
            }
            bool ok = contentOpen(c, &o, problem);
            if (ok && meta && nsdRecordRead(&o.input.sections[0].image, &r->record)) {
                snprintf(problem, sizeof problem, "it doesn't hold a content record");
                ok = false;
                contentClose(&o);
            }
            if (ok && meta) r->record.meta = c->id;
            if (ok) {
                u64 body = 0, found = 0;
                for (uint32_t s = 0; s < o.input.section_count; s++) {
                    say("  %u: %llu bytes\n", (unsigned)o.input.sections[s].index, (unsigned long long)o.input.sections[s].image.size);
                    body += o.input.sections[s].image.size + 0x200;
                    found += o.input.sections[s].image.size;
                    c->sections |= 1u << o.input.sections[s].index;
                }
                if (!accountedFor(c, found)) {
                    show("  %s, %s: part of it wasn't found\n", recordName(r->key.type), contentName(c->type));
                    bad++;
                }
                if (c->type == NsdContent_Program && !(c->sections & 2)) show("  %s, Program %u: no RomFS\n", recordName(r->key.type), c->id_offset);
                if (c->type == NsdContent_Program && !(c->sections & 4)) show("  %s, Program %u: no logo\n", recordName(r->key.type), c->id_offset);
                if (c->type == NsdContent_Program && !c->code_info) show("  %s, Program %u: no code signature\n", recordName(r->key.type), c->id_offset);
                *most += body + (body >> 16) + 2 * NSD_PREFIX_SIZE;
                contentClose(&o);
            } else if (o.denied) {
                say("  %s\n", problem);
                c->denied = true;
                denied++;
            } else if (o.holes || olderUpdate(c->record)) {
                say("  %s\n", problem);
                r->left_out = true;
            } else {
                show("  %s, %s: %s\n", recordName(r->key.type), contentName(c->type), problem);
                bad++;
            }
        }
    }
    for (uint32_t i = 0; i < g_content_count; i++)
        if (g_contents[i].type == NsdContent_Program) modFolder(g_contents[i].program);
    bad += programsWithoutRomFs() + programsWithSameCode();
    // What else can't be read may be readable from another program too. Part 1 of Jamboree has to be all there is to do from this one.
    if (denied && (!bad || g_program != JAMBOREE_TV) && !repacked && !modCount() && !modIsRunning()) return Check_Denied;
    if (bad) show("\nThis game can't be dumped yet: %u of its contents can't be read.\n", (unsigned)bad);
    if (repacked) show("\nThis game can't be dumped. A homebrew installer made it from another dump, and may have changed it.\n");
    if (modCount()) show("\nTurn these off, then close the game and start it again.\n");
    else if (modIsRunning()) show("\nThis game was started with a mod on. Close the game and start it again.\n");
    return bad || denied || repacked || modCount() || modIsRunning() ? Check_Failed : Check_Whole;
}

// The USB drive ------------------------------------------------------------------------------------------------------

static enum { USB_NEW, USB_WAITING, USB_READY, USB_FAILED } g_usb;

// Finds the drive, which is only taken once. False if there is none to dump to.
static bool usbFind(void) {
    const Pipes pipes = {hsSend, hsReceive, HS_DATA_SIZE};
    const char *problem = "the console can't use it";
    HsDrive drive;
    if (g_usb == USB_NEW) {
        const Result rc = hsOpen();
        if (rc == 0x615) show("Another program is using USB, such as a plugin for controllers. Stop it first, then press X again.\n");
        else if (R_FAILED(rc)) show("The console's USB service can't be opened (%08X).\n", rc);
        if (R_FAILED(rc)) return false;
        g_usb = USB_WAITING;
    }
    if (g_usb == USB_WAITING) {
        int taken;
        show("Plug in an exFAT USB drive, or press B to go back.\n");
        while (!(taken = hsTake(&drive))) {
            padUpdate(&g_pad);
            if (!appletMainLoop() || (padGetButtonsDown(&g_pad) & HidNpadButton_B)) return false;
            consoleUpdate(NULL);
        }
        if (taken > 0 && driveOpen(&pipes, &problem)) {
            g_usb = USB_READY;
        } else {
            g_usb = USB_FAILED;
            show("This drive can't be used: %s.\n", problem);
        }
    }
    if (g_usb == USB_FAILED) show("Open nsd-dump again to use another drive.\n");
    return g_usb == USB_READY;
}

// Whether the player wants the dump on the USB drive, once it is there.
static bool usbChosen(const char *name) {
    if (!usbFind()) return false;
    show("\n%s has %.1f GB free.\n", driveName(), driveSpace() / 1e9);
    if (driveHas(name)) show("This game is already dumped there. Dumping it again replaces that file.\n");
    show("\nPress A to dump it to this drive, or B to go back. Don't unplug it during the dump.\n\n");
    return waitFor(HidNpadButton_A | HidNpadButton_B) & HidNpadButton_A;
}

// False if the player chose to go back, so there is nothing left to read on the screen.
static bool run(void) {
    if (!consoleOpen()) {
        show("The console's services can't be opened. The log says which.\n");
        return true;
    }
    if (!findContents()) return true;
    Content *tv = jamboreeTv();
    const bool final = tv && g_program == JAMBOREE && !tvOpens(tv);
    if (final && !partFind(tv)) {
        sayPartOne();
        return true;
    }
    if (!tv) partsFind();
    if (g_resumed) sayPart();
    if (g_restart.copied) {
        copiedLog();
        if (!copiedOpen()) {
            show("This game can't be dumped yet: its 32-bit program couldn't be copied. The log says\nmore.\n");
            return true;
        }
    }
    if (final) show("\nGood afternoon, Mario Party! This is the second and final step! This dump will\nbe the real dump.\n\n");
    show("Checking %u contents...\n", (unsigned)g_content_count);
    u64 most = 0;
    const CheckResult checked = check(&most);
    if (checked == Check_Denied) return tv && g_program == JAMBOREE_TV ? savePart(tv) : restart();
    if (checked != Check_Whole) return true;
    for (uint32_t i = 0; i < g_record_count; i++) {
        const Record *r = &g_records[i];
        show("  %s %016llx v%u for %s%s\n", recordName(r->key.type), (unsigned long long)r->key.id, r->key.version,
             r->record.platform ? "Switch 2" : "Switch",
             !r->left_out     ? ""
             : olderUpdate(i) ? ": left out. The console can't read it next to the newer one."
                              : ": left out. The console only keeps what its update doesn't replace.");
    }
    char name[256], path[320];
    struct stat st;
    dumpName(name);
    show("\n%s\n", name);
    snprintf(path, sizeof path, OUT "/%s", name);
    show("The dump takes %.1f GB at most. The SD card has %.1f GB free.\n", most / 1e9, cardSpace() / 1e9);
    if (!stat(path, &st)) show("This game is already dumped there. Dumping it again replaces that file.\n");
    const bool chosen = g_resumed && !g_restart.usb;  // before the first restart
    bool usb = g_resumed && g_restart.usb && usbChosen(name);
    bool server = false;
    char server_url[256] = {0};
    while (!usb && !chosen) {
        show("\nPress A to dump it to the SD card, X for a USB drive, Y for a server, or + to go back.\n\n");
        const u64 down = waitFor(HidNpadButton_A | HidNpadButton_X | HidNpadButton_Y | HidNpadButton_Plus);
        if (!down || (down & HidNpadButton_Plus)) return false;
        if (down & HidNpadButton_A) break;
        if (down & HidNpadButton_X) {
            usb = usbChosen(name);
        } else if (down & HidNpadButton_Y) {
            server = true;
            getServerUrl(server_url, sizeof server_url);
            if (!initServer(server_url)) {
                show("Could not connect to server.\n");
                continue;
            }
            break;
        }
    }
    stayAwake(true);
    if (copiedProgram()) {
        show("Checking program %u's copy\n", (unsigned)(copiedProgram() & 0xF));
        const bool intact = copiedIntact(copyStep);
        printf("\r                                                        \r");
        if (!intact) {
            show("\nIt was stopped or the copy is damaged. Nothing was kept.\n");
            stayAwake(false);
            return true;
        }
    }
    const bool dumped = dump(name, most, usb, server ? server_url : NULL);
    if (dumped && usb) show("You can unplug the drive.\n");
    if (dumped && server) show("You can now exit the program.\n");
    if (dumped && final) show("\nCongrats!! Now the real party can start! This is the only game we know of that\nis this way.\n");
    bool parts = false;
    for (uint32_t i = 0; i < g_content_count; i++) parts |= g_contents[i].part != NULL;
    if (!dumped && parts) show("What the other programs saved is still in /switch/nsd-dump. The next try uses it.\n");
    partsClose();
    for (uint32_t i = 0; dumped && i < g_content_count; i++)
        if (&g_contents[i] == tv || (!tv && needsProgram(&g_contents[i]))) partDelete(&g_contents[i]);
    stayAwake(false);
    return true;
}

int main(int argc, char **argv) {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeAny(&g_pad);
    svcGetInfo(&g_program, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
    mkdir("sdmc:/switch", 0777);
    mkdir(OUT, 0777);
    char path[64];
    snprintf(path, sizeof path, OUT "/%016llx.txt", (unsigned long long)g_program);
    g_log = fopen(path, "w");
    show("nsd-dump %s\n\n", APP_VERSION);
    say("program %016llx\n", (unsigned long long)g_program);

    g_self = argc > 0 ? argv[0] : NULL;
    say("run from %s\n", g_self ? g_self : "an unknown path");
    const bool clean = restartClean(g_program);
    g_resumed = restartResumed(g_self, g_program, &g_restart);
    if (!clean) show("nsd-dump's loader can't be deleted from the game's folder in /kaihen/contents.\nDelete that folder before you play this game.\n");
    const bool wait = clean ? run() : true;
    partsClose();
    copiedClose();
    driveClose();
    hsClose();
    consoleClose();
    say("end\n");
    if (g_log) fclose(g_log);
    g_log = NULL;
    if (g_start.program) {
        g_log = fopen(path, "a");
        char problem[128];
        const bool placed = restartPlace(g_self, &g_start, &g_restart, problem);
        if (!placed) show("The game can't be restarted: %s.\n", problem);
        else say("restarting the game as its program %u\n", (unsigned)(g_start.program & 0xF));
        if (g_log) fclose(g_log);
        g_log = NULL;
        if (placed) {
            const Result rc = appletExecuteProgram((s32)(g_start.program & 0xF), NULL, 0);  // it only returns if it fails
            g_log = fopen(path, "a");
            show("The game couldn't be restarted (%08X).\n", rc);
            restartClean(g_program);
            if (g_log) fclose(g_log);
            g_log = NULL;
        }
    }
    restartDone();
    const bool alone = g_self && !strcmp(g_self, RESTART_COPY);  // without hbmenu to go back to
    if (wait) {
        printf(alone ? "\nPress + to close the game.\n" : "\nPress + to go back to hbmenu.\n");
        waitFor(HidNpadButton_Plus);
    }
    if (alone) __nx_applet_exit_mode = 1;
    consoleExit(NULL);
    return 0;
}
