// SPDX-License-Identifier: MIT
// Finds the running game's contents and opens each one decrypted.
#include "copied.h"
#include "dump.h"
#include "name.h"
#include "restart.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAMILY 0x00FFFFFFFFFFE000ULL  // the ID bits an application shares with its updates, programs and add-ons
#define MAX_KEYS 8192
#define MAX_INFOS 128
#define VALUE(rc) ((rc) & 0x3FFFFF)
#define NO_KEY 0x7D802u      // FS has no key for the content
#define NOT_LOCATED 0x408u   // lr has no path for the program
#define NO_CODE 0x244802u    // a base with holes has none
#define NO_SECTION 0x7D202u  // the content doesn't have that section
#define NOT_ALLOWED 0x320002u  // the running program can't open another one of its game

// The file system types FS takes. libnx has no name for 1.
enum { TYPE_ROM = 1, TYPE_LOGO = 2, TYPE_CONTROL = 3, TYPE_MANUAL = 4, TYPE_META = 5, TYPE_DATA = 6 };

Record g_records[MAX_RECORDS];
Content g_contents[MAX_CONTENTS];
uint32_t g_record_count, g_content_count;
u64 g_read_ticks, g_read_bytes;

static Service g_fs;   // a session of FS's own that knows this process as the game
static Service g_aoc;  // aoc:u, which prepares add-ons
static Service g_es;
static Service g_rights[2];  // es contexts, which hold keys for as long as they are open

const char *contentName(uint8_t type) {
    static const char *names[] = {"Meta", "Program", "Data", "Control", "HtmlDocument", "LegalInformation", "DeltaFragment"};
    return type < sizeof names / sizeof *names ? names[type] : "unknown";
}

const char *recordName(uint8_t type) {
    switch (type) {
        case NsdMeta_Application: return "Application";
        case NsdMeta_Patch: return "Update";
        case NsdMeta_AddOnContent: return "Add-on";
        case NsdMeta_DataPatch: return "Add-on update";
        default: return "Record";
    }
}

// Sources ------------------------------------------------------------------------------------------------------------

static int storageRead(void *ctx, uint64_t offset, void *out, size_t n) {
    const u64 start = armGetSystemTick();
    Result rc = 0;
    for (size_t have = 0; have < n && R_SUCCEEDED(rc);) {
        const size_t part = n - have < 8u << 20 ? n - have : 8u << 20;
        rc = fsStorageRead(ctx, offset + have, (u8 *)out + have, part);
        have += part;
    }
    g_read_ticks += armGetSystemTick() - start;
    g_read_bytes += n;
    if (VALUE(rc) == 0x202) modRunning();  // a mod's file, which kaiHEN opens for each read, isn't there anymore
    if (R_FAILED(rc)) say("  read of %#zx at %#llx: %08X\n", n, (unsigned long long)offset, rc);
    return R_FAILED(rc);
}

static int memoryRead(void *ctx, uint64_t offset, void *out, size_t n) {
    memcpy(out, (const u8 *)ctx + offset, n);
    return 0;
}

static bool storageSource(FsStorage *s, NsdSource *out) {
    s64 size = 0;
    if (R_FAILED(fsStorageGetSize(s, &size)) || size <= 0) return false;
    *out = (NsdSource){storageRead, s, (u64)size};
    return true;
}

// Services -----------------------------------------------------------------------------------------------------------

bool consoleOpen(void) {
    // It must not be the session homebrew shares: that one's owner isn't this game, and changing it would change it for everyone.
    Handle session;
    Result rc = smGetServiceOriginal(&session, smEncodeName("fsp-srv"));
    if (R_SUCCEEDED(rc)) {
        serviceCreate(&g_fs, session);
        const u64 pid = 0;
        rc = serviceDispatchIn(&g_fs, 1, pid, .in_send_pid = true);
    }
    say("fsp-srv as the game: %08X\n", rc);
    const Result aoc = smGetService(&g_aoc, "aoc:u"), es = smGetService(&g_es, "es");
    say("aoc:u: %08X, es: %08X\n", aoc, es);
    const Result ldr = fsldrInitialize(), ncm = ncmInitialize(), lr = lrInitialize();
    say("fsp-ldr: %08X, ncm: %08X, lr: %08X\n", ldr, ncm, lr);
    return R_SUCCEEDED(rc) && R_SUCCEEDED(ldr) && R_SUCCEEDED(ncm);
}

void consoleClose(void) {
    for (unsigned i = 0; i < 2; i++) serviceClose(&g_rights[i]);
    serviceClose(&g_es);
    serviceClose(&g_aoc);
    serviceClose(&g_fs);
    lrExit();
    fsldrExit();
    ncmExit();
}

// Keys ---------------------------------------------------------------------------------------------------------------

static Result loadKey(const NcmRightsId *rights) {
    const u32 generation = rights->key_generation;
    return serviceDispatch(&g_es, 503,
                           .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                           .buffers = {{&rights->rights_id, sizeof rights->rights_id}, {&generation, sizeof generation}});
}

// Selects a title's licenses in a context, as the system does when it starts one.
static Result openRights(Service *context, u64 title) {
    Result rc = serviceIsActive(context) ? 0 : serviceDispatch(&g_es, 2001, .out_num_objects = 1, .out_objects = context);
    say("    es context for %016llx: %08X", (unsigned long long)title, rc);
    if (R_SUCCEEDED(rc)) {
        rc = serviceDispatch(context, 2, .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In}, .buffers = {{&title, sizeof title}});
        say(", select %08X", rc);
    }
    if (R_SUCCEEDED(rc)) {
        const u8 every_account = 1;
        const u64 account = 0;
        rc = serviceDispatchIn(context, 17, every_account,
                               .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In, SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
                               .buffers = {{&title, sizeof title}, {&account, sizeof account}});
        say(", accounts %08X", rc);
    }
    if (R_SUCCEEDED(rc)) {
        rc = serviceDispatch(context, 3);
        say(", evaluate %08X", rc);
    }
    say("\n");
    return rc;
}

// Has the key of a content's license loaded into FS. True if it may be there now.
static bool prepareKey(const Content *c) {
    NcmContentStorage cs;
    NcmRightsId rights = {0};
    Result rc = ncmOpenContentStorage(&cs, g_records[c->record].storage);
    if (R_SUCCEEDED(rc)) {
        rc = ncmContentStorageGetRightsIdFromContentId(&cs, &rights, (const NcmContentId *)&c->id, (FsContentAttributes)c->attributes);
        ncmContentStorageClose(&cs);
    }
    if (R_FAILED(rc)) {
        say("    rights ID: %08X\n", rc);
        return false;
    }
    u64 title = 0;
    for (unsigned i = 0; i < 8; i++) title = title << 8 | rights.rights_id.c[i];
    rc = loadKey(&rights);
    say("    key of %016llx, generation %u: %08X\n", (unsigned long long)title, rights.key_generation, rc);
    const u64 titles[] = {title, g_records[0].key.id & ~0x1FFFULL};
    for (unsigned i = 0; i < 2 && R_FAILED(rc); i++) {
        if ((i && titles[1] == titles[0]) || R_FAILED(openRights(&g_rights[i], titles[i]))) continue;
        rc = loadKey(&rights);
        say("    key again: %08X\n", rc);
        if (R_SUCCEEDED(rc)) say("    activate: %08X\n", serviceDispatch(&g_rights[i], 102));
    }
    return R_SUCCEEDED(rc);
}

// Opening ------------------------------------------------------------------------------------------------------------

static bool contentPath(const Content *c, char path[FS_MAX_PATH]) {
    memset(path, 0, FS_MAX_PATH);
    NcmContentStorage cs;
    Result rc = ncmOpenContentStorage(&cs, g_records[c->record].storage);
    if (R_FAILED(rc)) return false;
    rc = ncmContentStorageGetPath(&cs, path, FS_MAX_PATH, (const NcmContentId *)&c->id);
    ncmContentStorageClose(&cs);
    return R_SUCCEEDED(rc);
}

// fsp-srv 206: a content's RomFS as one image.
static Result imageByPath(Service *fs, FsStorage *out, const char *path, u8 attributes, u32 type) {
    const struct {
        u8 attributes;
        u8 pad[3];
        u32 type;
    } in = {attributes, {0}, type};
    return serviceDispatchIn(fs, 206, in, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In}, .buffers = {{path, FS_MAX_PATH}},
                             .out_num_objects = 1, .out_objects = &out->s);
}

static Result openImage(const Content *c, u32 type, FsStorage *out) {
    char path[FS_MAX_PATH];
    if (!contentPath(c, path)) return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    Service *shared = fsGetServiceSession();
    serviceAssumeDomain(shared);
    Result rc = imageByPath(shared, out, path, c->attributes, type);
    if (VALUE(rc) != NO_KEY) return rc;
    if (prepareKey(c)) rc = imageByPath(shared, out, path, c->attributes, type);
    if (VALUE(rc) == NO_KEY) {
        const Result own = imageByPath(&g_fs, out, path, c->attributes, type);
        say("    as the game: %08X\n", own);
        if (R_SUCCEEDED(own)) rc = own;
    }
    return rc;
}

// Reads the files at the root of a file system, and makes them a section.
static bool addFiles(Opened *o, FsFileSystem *fs, uint32_t index, Content *code, char problem[128]) {
    static FsDirectoryEntry entries[MAX_FILES + 1];
    FsDir dir;
    s64 n = 0;
    static const char root[FS_MAX_PATH] = "/";
    Result rc = fsFsOpenDirectory(fs, root, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &dir);
    if (R_SUCCEEDED(rc)) {
        rc = fsDirRead(&dir, &n, MAX_FILES + 1, entries);
        fsDirClose(&dir);
    }
    if (R_FAILED(rc) || !n || o->file_count + n > MAX_FILES) {
        snprintf(problem, 128, "section %u can't be listed (%08X, %lld files)", (unsigned)index, rc, (long long)n);
        return false;
    }
    const char *names[MAX_FILES];
    NsdSource files[MAX_FILES];
    uint32_t count = 0;
    char last = 0, added = '9' + 1;  // the highest subsdk that stays, and the lowest that kaiHEN added
    for (s64 i = 0; i < n; i++) {
        const char *name = entries[i].name;
        const size_t size = (size_t)entries[i].file_size;
        char path[FS_MAX_PATH] = {0};
        snprintf(path, sizeof path, "/%.700s", name);
        FsFile file;
        rc = entries[i].type == FsDirEntryType_File ? fsFsOpenFile(fs, path, FsOpenMode_Read, &file) : MAKERESULT(Module_Libnx, LibnxError_BadInput);
        u8 *data = NULL;
        if (R_SUCCEEDED(rc)) {
            data = malloc(size + 1);
            for (size_t have = 0; data && have < size && R_SUCCEEDED(rc);) {
                u64 got = 0;
                rc = fsFileRead(&file, have, data + have, size - have, FsReadOption_None, &got);
                if (R_SUCCEEDED(rc) && !got) rc = MAKERESULT(Module_Libnx, LibnxError_IoError);
                have += got;
            }
            fsFileClose(&file);
        }
        if (R_FAILED(rc) || !data) {
            free(data);
            snprintf(problem, 128, "%.64s in section %u can't be read (%08X)", name, (unsigned)index, rc);
            return false;
        }
        o->files[o->file_count++] = data;
        if (code && isLoader(data, size)) {
            snprintf(problem, 128, "its %.64s was replaced with a homebrew loader", name);
            return false;
        }
        if (code && !strcmp(name, "main.npdm") && size > 0xC) code->is_32bit = !(data[0xC] & 1);
        const bool module = code && size >= 0x60 && !memcmp(data, "NSO", 3);
        const char slot = code && !strncmp(name, "subsdk", 6) ? name[6] : 0;
        if (slot && addedByKaihen(data, size)) {
            say("    %s is kaiHEN's\n", name);
            if (slot < added) added = slot;
            continue;
        }
        const char *plugin = slot ? addedByPlugin(data, size) : NULL;
        if (plugin) {
            say("    %s is a plugin's, %s\n", name, plugin);
            continue;
        }
        if (slot > last) last = slot;
        if (module) {
            char build[41];
            for (unsigned b = 0; b < 20; b++) snprintf(build + 2 * b, 3, "%02x", data[0x40 + b]);
            say("    %s, %zu bytes, build ID %s\n", name, size, build);
            modPatches(name, data + 0x40);
        }
        if (module && !strcmp(name, "main")) memcpy(code->build, data + 0x40, sizeof code->build);
        names[count] = name;
        files[count++] = (NsdSource){memoryRead, data, size};
    }
    if (last > added) modFound("subsdk%c, which a kaiHEN plugin added. Stop that plugin", last);
    if (last && !attachIsThere()) {
        snprintf(problem, 128, "/kaihen/bin/attach/subsdk is missing, so modules kaiHEN added can't be told from the game's");
        return false;
    }
    NsdPfs0Builder *b = &o->pfs0[o->input.section_count];
    if (nsdPfs0Build(names, files, count, b)) {
        snprintf(problem, 128, "out of memory");
        return false;
    }
    o->input.sections[o->input.section_count++] = (NsdSectionInput){.kind = NsdKind_Pfs0, .index = index, .image = b->source};
    return true;
}

static bool addFilesByType(Opened *o, const Content *c, u32 type, uint32_t index, char problem[128]) {
    char path[FS_MAX_PATH];
    FsFileSystem fs;
    if (!contentPath(c, path)) return snprintf(problem, 128, "it has no path"), false;
    const Result rc = fsOpenFileSystemWithId(&fs, c->program, (FsFileSystemType)type, path, (FsContentAttributes)c->attributes);
    if (VALUE(rc) == NO_SECTION && type == TYPE_LOGO) return true;
    if (R_FAILED(rc)) return snprintf(problem, 128, "section %u can't be opened (%08X)", (unsigned)index, rc), false;
    const bool ok = addFiles(o, &fs, index, NULL, problem);
    fsFsClose(&fs);
    return ok;
}

// Code locations -----------------------------------------------------------------------------------------------------
//
// FS opens a program's code, and the update of its RomFS, by its ID. lr says which content that is: the update's, when there is one. To
// read another content's, such as the base's code, lr is told for a moment that the program is that one.

typedef struct {
    LrRegisteredLocationResolver lr;
    u64 program, owner;
    char before[FS_MAX_PATH];
    u8 attributes[16];
    u32 first;        // the first of lr's three commands: 0 for programs, 4 for manuals
    bool registered;  // whether the program had a location before
    bool changed;
} Location;

static Result locationGet(Location *l, char path[FS_MAX_PATH], u8 attributes[16]) {
    struct {
        u8 attributes[16];
    } out = {0};
    const Result rc = serviceDispatchInOut(&l->lr.s, l->first, l->program, out,
                                           .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_Out | SfBufferAttr_FixedSize},
                                           .buffers = {{path, FS_MAX_PATH}});
    memcpy(attributes, out.attributes, sizeof out.attributes);
    return rc;
}

static Result locationSet(Location *l, const char path[FS_MAX_PATH], const u8 attributes[16]) {
    struct {
        u64 program, owner;
        u8 attributes[16];
    } in = {l->program, l->owner, {0}};
    memcpy(in.attributes, attributes, sizeof in.attributes);
    return serviceDispatchIn(&l->lr.s, l->first + 1, in, .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In}, .buffers = {{path, FS_MAX_PATH}});
}

static Result locationRestore(Location *l) {
    Result rc = 0;
    for (int tries = 0; l->changed && tries < 3; tries++) {
        rc = l->registered ? locationSet(l, l->before, l->attributes) : serviceDispatchIn(&l->lr.s, l->first + 2, l->program);
        if (R_SUCCEEDED(rc)) break;
    }
    if (l->changed) say("    location put back: %08X\n", rc);
    if (R_FAILED(rc)) show("  The game's update couldn't be selected again (%08X). Close the game before you play it.\n", rc);
    serviceClose(&l->lr.s);
    return rc;
}

static uint32_t applicationRecord(void) {
    for (uint32_t i = 0; i < g_record_count; i++)
        if (g_records[i].key.type == NcmContentMetaType_Application) return i;
    return 0;
}

static Result locationUse(Location *l, u64 program, const Content *c) {
    memset(l, 0, sizeof *l);
    l->program = program;
    l->first = c->type == NsdContent_HtmlDocument ? 4 : 0;
    l->owner = g_records[applicationRecord()].key.id;
    char path[FS_MAX_PATH];
    if (!contentPath(c, path)) return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    Result rc = lrOpenRegisteredLocationResolver(&l->lr);
    if (R_FAILED(rc)) return rc;
    rc = locationGet(l, l->before, l->attributes);
    say("    location before: %08X, %s\n", rc, R_SUCCEEDED(rc) ? l->before : "none");
    l->registered = R_SUCCEEDED(rc);
    if (R_FAILED(rc) && VALUE(rc) != 0x408 && VALUE(rc) != 0xA08 && VALUE(rc) != 0xC08 && VALUE(rc) != 0x1408) {  // anything but having none
        serviceClose(&l->lr.s);
        return rc;
    }
    if (l->registered && !strcmp(l->before, path)) return 0;
    const u8 attributes[16] = {c->attributes};
    l->changed = true;
    rc = locationSet(l, path, attributes);
    say("    location set: %08X, %s\n", rc, path);
    if (R_FAILED(rc)) locationRestore(l);
    return rc;
}

// Whether another content that isn't an add-on has the same program ID.
static bool sharesProgram(const Content *c) {
    for (uint32_t i = 0; i < g_content_count; i++)
        if (&g_contents[i] != c && g_contents[i].type == NsdContent_Program && g_contents[i].program == c->program) return true;
    return false;
}

// Keeps a program's code info if it is of this code.
static void keepCodeInfo(Content *c, const NsdSource *exefs, FsCodeInfo *info) {
    _Static_assert(sizeof *info == NSD_CODE_INFO_SIZE, "a code info");
    if (c->code_info) return;
    const char *why = !info->is_signed ? "it isn't signed" : codeInfoReplaced(c->program) ? "it is another game's" : NULL;
    memset(info->reserved, 0, sizeof info->reserved);
    if (!why && nsdCodeInfoCheck(exefs, (const uint8_t *)info)) {
        memset(info->signature + 0x100, 0, 0x80);  // a 2048-bit one doesn't use this part
        if (nsdCodeInfoCheck(exefs, (const uint8_t *)info)) why = "it isn't of this code";
    }
    if (!why && (c->code_info = malloc(sizeof *info))) memcpy(c->code_info, info, sizeof *info);
    say("    code info: %s\n", why ? why : c->code_info ? "signed" : "out of memory");
}

static bool addCode(Opened *o, const Content *c, char problem[128]) {
    // An update runs from where its base is, which can be a cartridge while the update is on the console.
    const NcmStorageId storage = g_records[applicationRecord()].storage;
    const bool locate = sharesProgram(c) || g_records[c->record].key.type == NcmContentMetaType_Patch;
    Location l;
    Result rc = locate ? locationUse(&l, c->program, c) : 0;
    if (R_FAILED(rc)) return snprintf(problem, 128, "its code can't be located (%08X)", rc), false;
    FsCodeInfo info = {0};
    FsFileSystem fs;
    rc = fsldrOpenCodeFileSystem(&info, c->program, storage, "", (FsContentAttributes)c->attributes, &fs);
    if (locate) locationRestore(&l);
    if (R_FAILED(rc)) return snprintf(problem, 128, "its code can't be opened (%08X)", rc), false;
    Content *own = &g_contents[c - g_contents];
    const bool ok = addFiles(o, &fs, 0, own, problem);
    if (ok) keepCodeInfo(own, &o->input.sections[o->input.section_count - 1].image, &info);
    fsFsClose(&fs);
    return ok;
}

// Tells FS which application a program is of, as the system does when it starts a game. Without it, FS doesn't find a program that isn't
// running and has another ID than its application, such as the Switch 2 one of a Switch game.
static Result programIndexSet(const Content *c) {
    typedef struct {
        u64 program, application;
        u8 index, pad[15];
    } Entry;
    const u64 application = g_records[applicationRecord()].key.id;
    const Entry map[] = {{application, application, 0, {0}}, {c->program, application, c->id_offset, {0}}};
    const s32 count = 2;
    Service *fs = fsGetServiceSession();
    serviceAssumeDomain(fs);
    const Result rc = serviceDispatchIn(fs, 810, count, .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In}, .buffers = {{map, sizeof map}});
    say("    program index %u of %016llx: %08X\n", c->id_offset, (unsigned long long)application, rc);
    return rc;
}

static Result openCode(const Content *c, NcmStorageId storage, FsCodeInfo *info, FsFileSystem *fs, const char *how) {
    for (bool keyed = false;; keyed = true) {
        const Result rc = fsldrOpenCodeFileSystem(info, c->program, storage, "", (FsContentAttributes)c->attributes, fs);
        say("    code, %s: %08X\n", how, rc);
        if (VALUE(rc) != NO_KEY || keyed || !prepareKey(c)) return rc;
    }
}

// Leaves the program's location as it was.
static Result openCodeStopped(const Content *c, FsCodeInfo *info, FsFileSystem *fs) {
    const NcmStorageId storage = g_records[applicationRecord()].storage;
    Location l;
    Result rc = locationUse(&l, c->program, c);
    if (R_FAILED(rc)) return rc;
    rc = openCode(c, storage, info, fs, "located");
    if (VALUE(rc) == NOT_LOCATED && R_SUCCEEDED(programIndexSet(c))) rc = openCode(c, storage, info, fs, "with its index");
    locationRestore(&l);
    return rc;
}

CodeInfoResult codeInfoRead(Content *c, char problem[128]) {
    FsCodeInfo info = {0};
    FsFileSystem fs;
    FsFile file;
    s64 size = 0;
    if (codeInfoReplaced(c->program)) return snprintf(problem, 128, "a homebrew installer made it"), CodeInfo_NotNeeded;
    Result rc = openCodeStopped(c, &info, &fs);
    if (R_FAILED(rc)) {
        snprintf(problem, 128, "it can't be opened (%08X)", rc);
        const bool holes = VALUE(rc) == NO_CODE && g_records[c->record].key.type == NcmContentMetaType_Application;
        return holes ? CodeInfo_NotNeeded : CodeInfo_Failed;  // a dump has no base with holes
    }
    static const char path[FS_MAX_PATH] = "/main.npdm";
    u8 *npdm = NULL;
    u64 got = 0;
    rc = fsFsOpenFile(&fs, path, FsOpenMode_Read, &file);
    if (R_SUCCEEDED(rc)) {
        rc = fsFileGetSize(&file, &size);
        if (R_SUCCEEDED(rc) && size > 0 && size <= 1 << 20) npdm = malloc((size_t)size);
        if (npdm) rc = fsFileRead(&file, 0, npdm, (u64)size, FsReadOption_None, &got);
        fsFileClose(&file);
    }
    fsFsClose(&fs);
    const char *const name = "main.npdm";
    const NsdSource source = {memoryRead, npdm, (u64)size};
    NsdPfs0Builder exefs;
    if (R_FAILED(rc) || !npdm || got != (u64)size || nsdPfs0Build(&name, &source, 1, &exefs)) {
        free(npdm);
        return snprintf(problem, 128, "its main.npdm can't be read (%08X)", rc), CodeInfo_Failed;
    }
    keepCodeInfo(c, &exefs.source, &info);
    nsdPfs0BuilderFree(&exefs);
    free(npdm);
    if (!c->code_info) snprintf(problem, 128, "the console's isn't valid");
    return c->code_info ? CodeInfo_Read : CodeInfo_Failed;
}

// The update the game runs with, which is the newest, or -1.
static int runningUpdate(void) {
    int best = -1;
    for (uint32_t i = 0; i < g_record_count; i++)
        if (g_records[i].key.type == NcmContentMetaType_Patch && (best < 0 || g_records[i].key.version > g_records[best].key.version)) best = (int)i;
    return best;
}

bool olderUpdate(uint32_t record) { return g_records[record].key.type == NcmContentMetaType_Patch && (int)record != runningUpdate(); }

// An update's RomFS comes from the running game, as only the console can put it together. Its size says whether a mod
// changed it, or its layout if the console doesn't give the key to open the update by itself.
static Result openRunning(const Content *c, FsStorage *out) {
    const u8 index = c->program & 0xF;
    const Result rc = index == (g_program & 0xF)
                          ? serviceDispatch(&g_fs, 200, .out_num_objects = 1, .out_objects = &out->s)
                          : serviceDispatchIn(&g_fs, 205, index, .out_num_objects = 1, .out_objects = &out->s);
    if (R_FAILED(rc)) return rc;
    FsStorage alone;
    s64 a = 0, b = 0;
    NsdSource image;
    if (R_SUCCEEDED(openImage(c, TYPE_ROM, &alone))) {
        if (R_SUCCEEDED(fsStorageGetSize(&alone, &a)) && R_SUCCEEDED(fsStorageGetSize(out, &b)) && a != b) {
            say("    the RomFS is %lld bytes instead of %lld\n", (long long)b, (long long)a);
            modRunning();
        }
        fsStorageClose(&alone);
    } else if (storageSource(out, &image) && !nsdRomFsCheck(&image) && modLayout(&image)) {
        modRunning();
    }
    return rc;
}

// The RomFS of an update the game doesn't run with. FS puts it over the base when it is the running program's location. It only does this
// for an update of the program that runs, so a Switch update can't be read while the game has a Switch 2 one.
static Result openOlder(const Content *c, FsStorage *out) {
    if (c->program != g_program) return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    FsStorage alone;
    s64 want = 0, size = 0;
    Result rc = openImage(c, TYPE_ROM, &alone);
    if (R_FAILED(rc)) return rc;
    fsStorageGetSize(&alone, &want);
    fsStorageClose(&alone);
    Location l;
    rc = locationUse(&l, c->program, c);
    if (R_FAILED(rc)) return rc;
    rc = serviceDispatch(&g_fs, 200, .out_num_objects = 1, .out_objects = &out->s);
    locationRestore(&l);
    if (R_SUCCEEDED(rc)) fsStorageGetSize(out, &size);
    say("    older update: %08X, %lld bytes of %lld\n", rc, (long long)size, (long long)want);
    if (R_FAILED(rc) || (want && size == want)) return rc;
    fsStorageClose(out);
    return MAKERESULT(Module_Libnx, LibnxError_NotFound);
}

static void prepareAddOn(u64 id) {
    const struct {
        u32 index;
        u32 pad;
        u64 pid;
    } in = {(u32)(id & 0xFFF), 0, 0};
    const Result rc = serviceDispatchIn(&g_aoc, 7, in, .in_send_pid = true);
    say("    add-on %u prepared: %08X\n", in.index, rc);
}

// An add-on's update, over the add-on, as the game opens it.
static Result openAddOnUpdate(const Content *c, FsStorage *out) {
    const struct {
        u8 storage;
        u64 id;
    } in = {NcmStorageId_None, g_records[c->record].record.base_id};
    prepareAddOn(in.id);
    const Result rc = serviceDispatchIn(&g_fs, 202, in, .out_num_objects = 1, .out_objects = &out->s);
    FsStorage alone;
    s64 a = 0, b = 0;
    if (R_FAILED(rc)) return rc;
    if (R_FAILED(openImage(c, TYPE_DATA, &alone))) {
        say("    its size can't be checked\n");
        return rc;
    }
    if (R_SUCCEEDED(fsStorageGetSize(&alone, &a)) && R_SUCCEEDED(fsStorageGetSize(out, &b)))
        say("    %lld bytes over the add-on, %lld by itself\n", (long long)b, (long long)a);
    fsStorageClose(&alone);
    if (a == b) return rc;
    fsStorageClose(out);
    return MAKERESULT(Module_Libnx, LibnxError_BadInput);
}

static bool addUpdatedManual(Opened *o, const Content *c, uint64_t want, char problem[128]);

static bool openUnchanged(const Content *c, uint64_t size, FsStorage *out, NsdSource *image) {
    if (c->size != EMPTY_PATCH) return false;
    for (uint32_t i = 0; i < g_content_count; i++) {
        const Content *b = &g_contents[i];
        if (g_records[b->record].key.type != NcmContentMetaType_Application || b->type != c->type || b->id_offset != c->id_offset) continue;
        if (R_FAILED(openImage(b, TYPE_MANUAL, out))) return false;
        if (storageSource(out, image) && image->size == size) {
            say("    it changes nothing, so it is the base's\n");
            return true;
        }
        fsStorageClose(out);
        return false;
    }
    return false;
}

bool contentIsNew(const Content *c) {
    for (uint32_t i = 0; i < g_content_count; i++) {
        const Content *b = &g_contents[i];
        if (g_records[b->record].key.type == NcmContentMetaType_Application && b->type == c->type && b->id_offset == c->id_offset) return false;
    }
    return true;
}

// The system only puts a running program's updated manual together.
static bool manualDenied(Opened *o, const Content *c) {
    o->denied = (c->program & 0xF) != (g_program & 0xF) && !olderUpdate(c->record);
    return false;
}

static bool buildingWorks(void);

u64 contentImageSize(const Content *c) {
    FsStorage alone;
    s64 size = 0;
    if (R_FAILED(openImage(c, c->type == NsdContent_Program ? TYPE_ROM : TYPE_MANUAL, &alone))) return 0;
    fsStorageGetSize(&alone, &size);
    fsStorageClose(&alone);
    return (u64)size;
}

// A 32-bit program's update, which copy32 copied while the program ran.
static bool addCopied(Opened *o, const Content *c, uint32_t index, char problem[128]) {
    NsdSource image;
    const u64 want = contentImageSize(c);
    if (c->type == NsdContent_Program) {
        if (!copiedRomFs(&image)) return snprintf(problem, 128, "its copy can't be opened"), false;
        if (want ? want != image.size : modLayout(&image)) modRunning();
    } else {
        uint8_t *built = NULL;
        uint64_t size = 0;
        if (!copiedManual(&built, &size)) return snprintf(problem, 128, "it wasn't copied"), false;
        o->files[o->file_count++] = built;
        image = (NsdSource){memoryRead, built, size};
        if (want && want != size) return snprintf(problem, 128, "its image has the wrong size"), false;
        if (!buildingWorks()) return snprintf(problem, 128, "its image can't be built from its files"), false;
    }
    say("    copied: %llu bytes of %llu\n", (unsigned long long)image.size, (unsigned long long)want);
    const int checked = nsdRomFsCheck(&image);
    if (checked) return snprintf(problem, 128, "its copied RomFS isn't whole: %s", nsdError(checked)), false;
    o->input.sections[o->input.section_count++] = (NsdSectionInput){.kind = NsdKind_RomFs, .index = index, .image = image};
    return true;
}

static bool addImage(Opened *o, const Content *c, uint32_t index, char problem[128]) {
    static const u32 types[] = {0, TYPE_ROM, TYPE_DATA, TYPE_CONTROL, TYPE_MANUAL, TYPE_MANUAL};
    const uint8_t record = g_records[c->record].key.type;
    Result rc;
    if (record == NcmContentMetaType_Patch && c->program == copiedProgram() && !olderUpdate(c->record) &&
        (c->type == NsdContent_Program || c->type == NsdContent_HtmlDocument)) return addCopied(o, c, index, problem);
    if (c->type == NsdContent_Program && record == NcmContentMetaType_Patch) {
        rc = olderUpdate(c->record) ? openOlder(c, &o->image) : openRunning(c, &o->image);
        // The running program can read another one as the game only if its main.npdm lists it. A program that is only in the update
        // has a whole RomFS and not a patch, so it can be opened without that. Others have to run.
        const bool denied = VALUE(rc) == NOT_ALLOWED && c->program != g_program;
        if (denied && contentIsNew(c)) {
            say("    as the game: %08X\n", rc);
            rc = openImage(c, TYPE_ROM, &o->image);
            say("    by its path: %08X\n", rc);
        }
        o->denied = denied && R_FAILED(rc);
    } else if (c->type == NsdContent_Data && record == NcmContentMetaType_DataPatch) {
        rc = openAddOnUpdate(c, &o->image);
    } else {
        if (c->type == NsdContent_Data) prepareAddOn(g_records[c->record].key.id);
        rc = openImage(c, types[c->type], &o->image);
    }
    if (VALUE(rc) == NO_SECTION && c->type == NsdContent_Program) return true;
    const bool updatedManual = c->type == NsdContent_HtmlDocument && record == NcmContentMetaType_Patch;
    if (VALUE(rc) == NO_KEY && updatedManual) return addUpdatedManual(o, c, 0, problem) || manualDenied(o, c);
    if (R_FAILED(rc)) return snprintf(problem, 128, "%s (%08X)", VALUE(rc) == NO_KEY ? "the console didn't give its key" : "its RomFS can't be opened", rc), false;
    o->has_image = true;
    NsdSource image = {0};
    int checked = storageSource(&o->image, &image) ? nsdRomFsCheck(&image) : NSD_IO;
    // An update can hold only what it changes in these too. Then it opens by itself, but the rest of it can't be read.
    uint8_t unused[32];
    if (!checked && record == NcmContentMetaType_Patch && c->type != NsdContent_Program) checked = nsdHash(&image, unused);
    if (checked == NSD_IO && updatedManual) {
        const uint64_t want = image.size;
        fsStorageClose(&o->image);
        o->has_image = openUnchanged(c, want, &o->image, &image);
        if (!o->has_image) return addUpdatedManual(o, c, want, problem) || manualDenied(o, c);
        checked = nsdRomFsCheck(&image);
    }
    if (checked) {
        o->holes = checked == NSD_DAMAGED && record == NcmContentMetaType_Application;
        return snprintf(problem, 128, "its RomFS isn't whole: %s", nsdError(checked)), false;
    }
    o->input.sections[o->input.section_count++] = (NsdSectionInput){.kind = NsdKind_RomFs, .index = index, .image = image};
    return true;
}

static int byIndex(const void *a, const void *b) {
    return (int)((const NsdSectionInput *)a)->index - (int)((const NsdSectionInput *)b)->index;
}

// Manuals ------------------------------------------------------------------------------------------------------------
//
// An update's manual can need a key the console doesn't give for a content by itself. The system opens a manual by the program's ID
// instead, with the update over the base. That gives files and not an image, so the image is built from them.

typedef struct {
    NsdTreeEntry *entries;
    uint32_t count;
} Tree;

static void treeFree(Tree *t) {
    for (uint32_t i = 0; i < t->count; i++) {
        free((void *)t->entries[i].path);
        free((void *)t->entries[i].data);
    }
    free(t->entries);
    memset(t, 0, sizeof *t);
}

static Result readTree(FsFileSystem *fs, const char *folder, Tree *t) {
    char path[FS_MAX_PATH] = "/";
    if (*folder) snprintf(path, sizeof path, "%s", folder);
    FsDir dir;
    s64 count = 0, got = 0;
    Result rc = fsFsOpenDirectory(fs, path, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &dir);
    if (R_FAILED(rc)) return rc;
    rc = fsDirGetEntryCount(&dir, &count);
    FsDirectoryEntry *list = calloc(count + 1, sizeof *list);
    if (!list) rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    if (R_SUCCEEDED(rc)) rc = fsDirRead(&dir, &got, count + 1, list);
    fsDirClose(&dir);
    if (R_SUCCEEDED(rc) && got != count) rc = MAKERESULT(Module_Libnx, LibnxError_IoError);
    for (s64 i = 0; i < got && R_SUCCEEDED(rc); i++) {
        NsdTreeEntry *more = realloc(t->entries, (t->count + 1) * sizeof *more);
        char *name = malloc(FS_MAX_PATH);
        if (more) t->entries = more;
        if (!more || !name) {
            free(name);
            rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
            break;
        }
        memset(name, 0, FS_MAX_PATH);
        const bool fits = snprintf(name, FS_MAX_PATH, "%s/%s", folder, list[i].name) < FS_MAX_PATH;
        const bool isFolder = list[i].type == FsDirEntryType_Dir;
        const u64 size = isFolder ? 0 : list[i].file_size;
        u8 *data = isFolder ? NULL : malloc(size + 1);
        t->entries[t->count++] = (NsdTreeEntry){.path = name, .data = data, .size = size, .folder = isFolder};
        if (!fits) rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
        else if (isFolder) rc = readTree(fs, name, t);
        else if (!data) rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        else {
            FsFile file;
            rc = fsFsOpenFile(fs, name, FsOpenMode_Read, &file);
            if (R_FAILED(rc)) break;
            for (u64 have = 0; have < size && R_SUCCEEDED(rc);) {
                u64 n = 0;
                rc = fsFileRead(&file, have, data + have, size - have, FsReadOption_None, &n);
                if (R_SUCCEEDED(rc) && !n) rc = MAKERESULT(Module_Libnx, LibnxError_IoError);
                have += n;
            }
            fsFileClose(&file);
        }
    }
    free(list);
    return rc;
}

static bool buildFrom(FsFileSystem *fs, uint8_t **image, uint64_t *size) {
    Tree t = {0};
    const Result rc = readTree(fs, "", &t);
    const int built = R_FAILED(rc) ? NSD_IO : nsdRomFsBuild(t.entries, t.count, image, size);
    say("    image from %u files and folders: %08X, %s\n", (unsigned)t.count, rc, nsdError(built));
    treeFree(&t);
    return !built;
}

// Whether building an image from files gives the console's own, for each of the game's manuals and legal texts that opens both ways.
static bool buildingWorks(void) {
    static int known;
    unsigned same = 0, other = 0;
    for (uint32_t i = 0; !known && i < g_content_count; i++) {
        const Content *c = &g_contents[i];
        if (c->type != NsdContent_HtmlDocument && c->type != NsdContent_LegalInformation) continue;
        char path[FS_MAX_PATH];
        FsStorage storage;
        FsFileSystem fs;
        Service *shared = fsGetServiceSession();
        serviceAssumeDomain(shared);
        if (!contentPath(c, path) || R_FAILED(imageByPath(shared, &storage, path, c->attributes, TYPE_MANUAL))) continue;
        if (R_SUCCEEDED(fsOpenFileSystemWithId(&fs, c->program, FsFileSystemType_ContentManual, path, (FsContentAttributes)c->attributes))) {
            NsdSource source;
            uint8_t *built = NULL, a[32], b[32];
            uint64_t size = 0;
            if (buildFrom(&fs, &built, &size) && storageSource(&storage, &source) && !nsdHash(&source, a)) {
                sha256CalculateHash(b, built, size);
                if (source.size == size && !memcmp(a, b, 32)) same++;
                else other++;
            }
            free(built);
            fsFsClose(&fs);
        }
        fsStorageClose(&storage);
    }
    if (!known) {
        say("    images built from files: %u the same as the console's, %u different\n", same, other);
        known = same && !other ? 1 : -1;
    }
    return known > 0;
}

// want is the size its image should have, or 0 if that isn't known.
static bool addUpdatedManual(Opened *o, const Content *c, uint64_t want, char problem[128]) {
    Result rc = nsInitialize();
    if (R_SUCCEEDED(rc)) {
        Service documents;
        rc = nsGetDocumentInterface(&documents);
        if (R_SUCCEEDED(rc)) {
            const struct {
                u8 type;
                u64 program;
            } in = {NcmContentType_HtmlDocument, c->program};
            rc = serviceDispatchIn(&documents, 23, in);  // ResolveApplicationContentPath
            serviceClose(&documents);
        }
        nsExit();
    }
    FsFileSystem fs;
    say("    manual resolved: %08X\n", rc);
    // ns resolves the manual of the newest update.
    const bool older = olderUpdate(c->record);
    Location l;
    if (older) rc = c->program == g_program ? locationUse(&l, c->program, c) : MAKERESULT(Module_Libnx, LibnxError_NotFound);
    if (R_SUCCEEDED(rc)) {
        rc = fsOpenFileSystemWithPatch(&fs, c->program, FsFileSystemType_ContentManual);
        if (older) locationRestore(&l);
        say("    manual opened: %08X\n", rc);
    }
    if (R_FAILED(rc)) return snprintf(problem, 128, "the system couldn't open it (%08X)", rc), false;
    uint8_t *image = NULL;
    uint64_t size = 0;
    const bool built = buildFrom(&fs, &image, &size);
    fsFsClose(&fs);
    if (!built) return snprintf(problem, 128, "its files can't be read"), false;
    o->files[o->file_count++] = image;
    say("    manual's image: %llu bytes of %llu\n", (unsigned long long)size, (unsigned long long)want);
    if (want && size != want) return snprintf(problem, 128, "its image has the wrong size"), false;
    if (!buildingWorks()) return snprintf(problem, 128, "its image can't be built from its files"), false;
    o->input.sections[o->input.section_count++] =
        (NsdSectionInput){.kind = NsdKind_RomFs, .index = 0, .image = {memoryRead, image, size}};
    return true;
}

// Opening a content --------------------------------------------------------------------------------------------------

bool contentPrefix(const Content *c, uint8_t prefix[NSD_PREFIX_SIZE], char problem[128]) {
    NcmContentStorage cs;
    Result rc = ncmOpenContentStorage(&cs, g_records[c->record].storage);
    if (R_SUCCEEDED(rc)) {
        const size_t n = c->size < NSD_PREFIX_SIZE ? (size_t)c->size : NSD_PREFIX_SIZE;
        rc = ncmContentStorageReadContentIdFile(&cs, prefix, n, (const NcmContentId *)&c->id, 0);
        ncmContentStorageClose(&cs);
    }
    if (R_FAILED(rc)) snprintf(problem, 128, "its raw bytes can't be read (%08X)", rc);
    return R_SUCCEEDED(rc);
}

bool contentOpen(const Content *c, Opened *o, char problem[128]) {
    memset(o, 0, sizeof *o);
    problem[0] = 0;
    o->input.raw_size = c->size;
    bool ok = contentPrefix(c, o->input.prefix, problem);
    switch (c->type) {
        case NsdContent_Meta: ok = ok && addFilesByType(o, c, TYPE_META, 0, problem); break;
        case NsdContent_Program:
            // The RomFS first, as it shows whether a base has holes. The code of such a base can't be opened.
            ok = ok && addImage(o, c, 1, problem) && addCode(o, c, problem) && addFilesByType(o, c, TYPE_LOGO, 2, problem);
            qsort(o->input.sections, o->input.section_count, sizeof *o->input.sections, byIndex);
            break;
        case NsdContent_Data:
        case NsdContent_Control:
        case NsdContent_HtmlDocument:
        case NsdContent_LegalInformation: ok = ok && addImage(o, c, 0, problem); break;
        default:
            if (ok) snprintf(problem, 128, "contents of type %u aren't known", c->type);
            ok = false;
    }
    if (!ok) {
        const bool holes = o->holes, denied = o->denied;
        contentClose(o);
        o->holes = holes;
        o->denied = denied;
    }
    return ok;
}

void contentClose(Opened *o) {
    if (o->has_image) fsStorageClose(&o->image);
    for (uint32_t i = 0; i < NSD_MAX_SECTIONS; i++) nsdPfs0BuilderFree(&o->pfs0[i]);
    for (uint32_t i = 0; i < o->file_count; i++) free(o->files[i]);
    memset(o, 0, sizeof *o);
}

bool contentOriginal(const Content *c) {
    NcmContentStorage cs;
    Result rc = ncmOpenContentStorage(&cs, g_records[c->record].storage);
    if (R_FAILED(rc)) return false;
    static u8 buffer[0x10000];
    Sha256Context sha;
    sha256ContextCreate(&sha);
    for (u64 at = 0; at < c->size && R_SUCCEEDED(rc);) {
        const size_t n = c->size - at < sizeof buffer ? (size_t)(c->size - at) : sizeof buffer;
        rc = ncmContentStorageReadContentIdFile(&cs, buffer, n, (const NcmContentId *)&c->id, at);
        if (R_SUCCEEDED(rc)) sha256ContextUpdate(&sha, buffer, n);
        at += n;
    }
    ncmContentStorageClose(&cs);
    u8 hash[SHA256_HASH_SIZE];
    sha256ContextGetHash(&sha, hash);
    const bool same = R_SUCCEEDED(rc) && !memcmp(hash, &c->id, sizeof c->id);
    say("  raw bytes read: %08X, %s its ID\n", rc, same ? "they match" : "they don't match");
    return same;
}

// Finding ------------------------------------------------------------------------------------------------------------

static bool addContent(NcmContentStorage *cs, const NcmContentInfo *info, uint32_t record) {
    if (g_content_count == MAX_CONTENTS) return false;
    Content *c = &g_contents[g_content_count];
    memcpy(&c->id, &info->content_id, sizeof c->id);
    c->size = info->size_low | (u64)info->size_high << 32;
    c->type = info->content_type;
    c->id_offset = info->id_offset;
    c->attributes = info->attr & 0xF;
    c->record = record;
    c->sections = 0;
    memset(c->build, 0, sizeof c->build);
    c->program = 0;
    ncmContentStorageGetProgramId(cs, &c->program, &info->content_id, (FsContentAttributes)c->attributes);
    if (!c->program) c->program = g_records[record].key.id + info->id_offset;
    char id[33];
    nsdIdText(&c->id, id);
    say("  %s %s, program %016llx, ID offset %u, attributes %#x, %llu bytes\n", contentName(c->type), id, (unsigned long long)c->program,
        c->id_offset, c->attributes, (unsigned long long)c->size);
    g_content_count++;
    return true;
}

static Result addRecord(NcmContentMetaDatabase *db, NcmContentStorage *cs, const NcmContentMetaKey *key, NcmStorageId storage) {
    static NcmContentInfo infos[MAX_INFOS];
    s32 n = 0;
    Result rc = ncmContentMetaDatabaseListContentInfo(db, &n, infos, MAX_INFOS, key, 0);
    if (R_FAILED(rc)) return rc;
    if (g_record_count == MAX_RECORDS || n == MAX_INFOS) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    const uint32_t record = g_record_count++;
    g_records[record] = (Record){.key = *key, .storage = storage};
    say("%s %016llx v%u, storage %u\n", recordName(key->type), (unsigned long long)key->id, key->version, storage);
    bool meta = false;
    for (s32 i = 0; i < n; i++) {
        meta |= infos[i].content_type == NcmContentType_Meta;
        if (infos[i].content_type == NcmContentType_DeltaFragment) continue;
        if (!addContent(cs, &infos[i], record)) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    }
    if (meta) return 0;
    // The list can leave out the record's own Meta content.
    NcmContentInfo own = {.content_type = NcmContentType_Meta, .attr = n ? infos[0].attr : 0};
    s64 size = 0;
    rc = ncmContentMetaDatabaseGetContentIdByType(db, &own.content_id, key, NcmContentType_Meta);
    if (R_SUCCEEDED(rc)) rc = ncmContentStorageGetSizeFromContentId(cs, &size, &own.content_id);
    if (R_FAILED(rc)) return rc;
    own.size_low = (u32)size;
    own.size_high = (u8)(size >> 32);
    return addContent(cs, &own, record) ? 0 : MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
}

static bool installed(const NcmContentMetaKey *key) {
    for (uint32_t i = 0; i < g_record_count; i++)
        if (g_records[i].key.id == key->id && g_records[i].key.type == key->type && g_records[i].key.version == key->version) return true;
    return false;
}

static Result walkStorage(NcmStorageId id) {
    NcmContentMetaDatabase db;
    NcmContentStorage cs;
    Result rc = ncmOpenContentMetaDatabase(&db, id);
    if (R_FAILED(rc)) {
        say("storage %u has no records: %08X\n", id, rc);
        // There may be no cartridge. The other two always have a list once something is installed there.
        if (id != NcmStorageId_GameCard) show("What is installed on the %s can't be listed, so it won't be in the dump.\n", id == NcmStorageId_SdCard ? "SD card" : "console");
        return 0;
    }
    rc = ncmOpenContentStorage(&cs, id);
    if (R_SUCCEEDED(rc)) {
        NcmContentMetaKey *keys = calloc(MAX_KEYS, sizeof *keys);
        s32 total = 0, n = 0;
        rc = !keys ? MAKERESULT(Module_Libnx, LibnxError_OutOfMemory)
                   : ncmContentMetaDatabaseList(&db, &total, &n, keys, MAX_KEYS, NcmContentMetaType_Unknown, 0, 0, UINT64_MAX,
                                                NcmContentInstallType_Full);
        if (R_SUCCEEDED(rc) && total > n) rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        for (s32 i = 0; i < n && R_SUCCEEDED(rc); i++)
            if (!((keys[i].id ^ g_program) & FAMILY) && !installed(&keys[i])) rc = addRecord(&db, &cs, &keys[i], id);
        free(keys);
        ncmContentStorageClose(&cs);
    }
    ncmContentMetaDatabaseClose(&db);
    say("storage %u: %08X\n", id, rc);
    return rc;
}

uint32_t findApplications(u64 *ids, uint32_t most) {
    static const NcmStorageId storages[] = {NcmStorageId_GameCard, NcmStorageId_BuiltInUser, NcmStorageId_SdCard};
    uint32_t count = 0;
    NcmContentMetaKey *keys = calloc(MAX_KEYS, sizeof *keys);
    for (unsigned i = 0; keys && i < 3; i++) {
        NcmContentMetaDatabase db;
        s32 total = 0, n = 0;
        Result rc = ncmOpenContentMetaDatabase(&db, storages[i]);
        if (R_SUCCEEDED(rc)) {
            rc = ncmContentMetaDatabaseList(&db, &total, &n, keys, MAX_KEYS, NcmContentMetaType_Application, 0, 0, UINT64_MAX, NcmContentInstallType_Full);
            ncmContentMetaDatabaseClose(&db);
        }
        say("applications in storage %u: %08X, %d of %d\n", storages[i], rc, n, total);
        for (s32 k = 0; k < n && R_SUCCEEDED(rc); k++) {
            bool there = false;
            for (uint32_t j = 0; j < count; j++) there |= ids[j] == keys[k].id;
            if (!there && count < most) ids[count++] = keys[k].id;
        }
    }
    free(keys);
    return count;
}

void contentsForget(void) {
    for (uint32_t i = 0; i < g_content_count; i++) {
        free(g_contents[i].code_info);
        g_contents[i].code_info = NULL;
    }
    g_content_count = g_record_count = 0;
    for (unsigned i = 0; i < 2; i++) {
        serviceClose(&g_rights[i]);
        g_rights[i] = (Service){0};
    }
}

bool findContents(void) {
    static const NcmStorageId storages[] = {NcmStorageId_GameCard, NcmStorageId_BuiltInUser, NcmStorageId_SdCard};
    for (unsigned i = 0; i < 3; i++) {
        const Result rc = walkStorage(storages[i]);
        if (R_FAILED(rc)) {
            show("The game's contents can't be listed (%08X).\n", rc);
            return false;
        }
    }
    uint32_t applications = 0, updates = 0;
    for (uint32_t i = 0; i < g_record_count; i++) {
        applications += g_records[i].key.type == NcmContentMetaType_Application;
        updates += g_records[i].key.type == NcmContentMetaType_Patch;
    }
    if (updates > 1) say("%u updates\n", (unsigned)updates);
    if (applications != 1) {
        show(!applications ? "Open hbmenu over a game to dump it.\n" : "This game has more than one base installed, which can't be dumped.\n");
        return false;
    }
    return true;
}

// Naming -------------------------------------------------------------------------------------------------------------

static bool readNacp(const Content *c, unsigned alternative, uint8_t nacp[NACP_SIZE]) {
    static const u32 type = TYPE_CONTROL;
    FsStorage storage;
    NsdSource image;
    char path[48] = "/control.nacp";
    uint64_t offset, size;
    if (alternative) snprintf(path, sizeof path, "/Acd_%u/control.nacp", alternative);
    if (R_FAILED(openImage(c, type, &storage))) return false;
    const bool ok = storageSource(&storage, &image) && !nsdRomFsCheck(&image) && nsdRomFsFind(&image, path, &offset, &size) &&
                    size >= NACP_SIZE && !nsdRead(&image, offset, nacp, NACP_SIZE);
    fsStorageClose(&storage);
    return ok;
}

// The control.nacp the system uses for the game, and the ID the game goes by. False if it can't be read.
static bool gameNacp(uint8_t nacp[NACP_SIZE], u64 *game) {
    // A game that runs as a Switch 2 program goes by that program's ID, as an update can make a Switch game one.
    u64 application = 0, id = 0;
    for (uint32_t i = 0; i < g_record_count; i++)
        if (g_records[i].key.type == NcmContentMetaType_Application) application = g_records[i].key.id;
    for (uint32_t i = 0; i < g_content_count; i++)
        if (g_contents[i].type == NsdContent_Program && g_contents[i].program >> 56 == 4 && (!id || g_contents[i].program < id)) id = g_contents[i].program;
    if (!id) id = application;

    const Content *control = NULL;
    int best = -1;
    for (uint32_t i = 0; i < g_content_count; i++) {
        const Content *c = &g_contents[i];
        if (c->type != NsdContent_Control) continue;
        const int score = 4 * (c->program == id) + 2 * (g_records[c->record].key.type == NcmContentMetaType_Patch) + !olderUpdate(c->record);
        if (score > best) best = score, control = c;
    }
    *game = id;
    static uint8_t other[NACP_SIZE];
    if (!control || !readNacp(control, 0, nacp)) return false;
    // Owning an add-on can give it another one. A Switch 2 Edition's upgrade does.
    for (unsigned k = 0; k < 8; k++) {
        const u32 index = nacpAlternative(nacp, k);
        bool owned = false;
        for (uint32_t i = 0; index && i < g_record_count; i++)
            owned |= g_records[i].key.type == NcmContentMetaType_AddOnContent && g_records[i].key.id == application + 0x1000 + index;
        if (!owned || !readNacp(control, k + 1, other)) continue;
        memcpy(nacp, other, NACP_SIZE);
        break;
    }
    return true;
}

bool gameStarts(uint8_t program) {
    static uint8_t nacp[NACP_SIZE];
    u64 id;
    if (!gameNacp(nacp, &id)) return false;
    const u32 programs = nacpPrograms(nacp);
    say("programs that can be started: %#x\n", programs);
    return !programs || (program < 32 && programs >> program & 1);
}

u64 gameName(char name[128], char version[32]) {
    static uint8_t nacp[NACP_SIZE];
    u64 id;
    name[0] = version[0] = 0;
    if (!gameNacp(nacp, &id)) return id;
    nameFromNacp(nacp, name, version);
    say("name: %s, version %s, %016llx\n", name, version, (unsigned long long)id);
    return id;
}
