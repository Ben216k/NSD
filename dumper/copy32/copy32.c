// SPDX-License-Identifier: MIT
// A 32-bit program without any library. It talks to the system's services with its own messages, as libnx does.
#include "copy32.h"

#include <stdbool.h>
#include <stddef.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef u32 Result;
typedef u32 Handle;

#define SELF 0xFFFF8001u  // this process
#define BAD_REPLY 0xFFFFFFFFu
#define PIECE (4u << 20)
#define PATH 0x301

static u8 g_buffer[PIECE] __attribute__((aligned(0x1000)));
static Handle g_sd, g_log;
static u64 g_log_at;
static char g_early[1024];  // what was said before the log was open
static u32 g_early_size;

// libgcc and the compiler need these two.
void *memcpy(void *to, const void *from, size_t n) {
    u8 *d = to;
    for (const u8 *s = from; n; n--) *d++ = *s++;
    return to;
}
void *memset(void *to, int value, size_t n) {
    for (volatile u8 *d = to; n; n--) *d++ = (u8)value;
    return to;
}

static u32 length(const char *text) {
    u32 n = 0;
    while (text[n]) n++;
    return n;
}

// The kernel ---------------------------------------------------------------------------------------------------------

static u32 *messageBuffer(void) {
    u32 *tls;
    __asm__("mrc p15, 0, %0, c13, c0, 3" : "=r"(tls));
    return tls;
}

static Result sendRequest(Handle session) {
    register u32 r0 __asm__("r0") = session;
    __asm__ volatile("svc 0x21" : "+r"(r0) : : "r1", "r2", "r3", "r12", "lr", "cc", "memory");
    return r0;
}

static Result connectToPort(const char *name, Handle *out) {
    register u32 r0 __asm__("r0") = 0;
    register u32 r1 __asm__("r1") = (u32)name;
    __asm__ volatile("svc 0x1F" : "+r"(r0), "+r"(r1) : : "r2", "r3", "r12", "lr", "cc", "memory");
    *out = r1;
    return r0;
}

static void closeHandle(Handle handle) {
    register u32 r0 __asm__("r0") = handle;
    __asm__ volatile("svc 0x16" : "+r"(r0) : : "r1", "r2", "r3", "r12", "lr", "cc", "memory");
}

static void sleepMs(u32 ms) {
    register u32 r0 __asm__("r0") = ms * 1000000u;  // up to 4 seconds
    register u32 r1 __asm__("r1") = 0;
    __asm__ volatile("svc 0x0B" : "+r"(r0), "+r"(r1) : : "r2", "r3", "r12", "lr", "cc", "memory");
}

// Services -----------------------------------------------------------------------------------------------------------

typedef struct {
    const void *in;
    u32 in_size;
    void *out;
    u32 out_size;
    bool pid;              // sends the process's ID
    Handle copy;           // sends a copy of this handle
    const char *paths[2];  // each of PATH bytes
    const void *send;      // one of these two buffers
    void *receive;
    u32 size;
    bool device;     // the buffer can be one a device reads or writes
    Handle *handle;  // gets the handle in the reply
} Call;

static Result call(Handle session, u32 command, const Call *c) {
    u32 *const m = messageBuffer();
    const u32 statics = !!c->paths[0] + !!c->paths[1];
    const bool special = c->pid || c->copy;
    u32 at = 2;
    m[0] = 4 | statics << 16 | (u32)!!c->send << 20 | (u32)!!c->receive << 24;
    m[1] = (0x10 + 0x10 + c->in_size + 3) / 4 | (u32)special << 31;
    if (special) {
        m[at++] = (u32)c->pid | (u32)!!c->copy << 1;
        if (c->pid) m[at++] = 0, m[at++] = 0;
        if (c->copy) m[at++] = c->copy;
    }
    for (u32 i = 0; i < statics; i++) {
        m[at++] = i | PATH << 16;
        m[at++] = (u32)c->paths[i];
    }
    if (c->send || c->receive) {
        m[at++] = c->size;
        m[at++] = c->send ? (u32)c->send : (u32)c->receive;
        m[at++] = c->device;
    }
    at = (at + 3) & ~3u;
    m[at] = 0x49434653;  // SFCI
    m[at + 1] = 0;
    m[at + 2] = command;
    m[at + 3] = 0;
    memcpy(&m[at + 4], c->in, c->in_size);

    const Result rc = sendRequest(session);
    if (rc) return rc;
    u32 handle = 0;
    at = 2;
    if (m[1] >> 31) {
        const u32 what = m[at++];
        if (what & 1) at += 2;
        if (what >> 1 & 0xFF) handle = m[at];
        at += (what >> 1 & 0xF) + (what >> 5 & 0xF);
    }
    at += 2 * (m[0] >> 16 & 0xF) + 3 * ((m[0] >> 20 & 0xF) + (m[0] >> 24 & 0xF));
    at = (at + 3) & ~3u;
    if (m[at] != 0x4F434653) return BAD_REPLY;  // SFCO
    if (m[at + 2]) return m[at + 2];
    if (c->out) memcpy(c->out, &m[at + 4], c->out_size);
    if (c->handle) *c->handle = handle;
    return c->handle && !handle ? BAD_REPLY : 0;
}

static Result getService(Handle sm, const char *name, Handle *out) {
    char text[8] = {0};
    memcpy(text, name, length(name));
    return call(sm, 1, &(Call){.in = text, .in_size = 8, .handle = out});
}

// The SD card --------------------------------------------------------------------------------------------------------

static const char *path(u32 which, const char *text) {
    static char paths[2][PATH + 3];
    memset(paths[which], 0, sizeof paths[which]);
    memcpy(paths[which], text, length(text));
    return paths[which];
}

static Result openFile(Handle fs, const char *name, u32 mode, Handle *out) {
    return call(fs, 8, &(Call){.in = &mode, .in_size = 4, .paths = {path(0, name)}, .handle = out});
}

static Result createFile(const char *name, u64 size, Handle *out) {
    const struct {
        u32 option, pad;
        u64 size;
    } in = {0, 0, size};
    call(g_sd, 1, &(Call){.paths = {path(0, name)}});  // DeleteFile
    const Result rc = call(g_sd, 0, &(Call){.in = &in, .in_size = sizeof in, .paths = {path(0, name)}});
    return rc ? rc : openFile(g_sd, name, 2 | 4, out);  // it can grow
}

static Result readFile(Handle file, u64 offset, void *data, u32 size, u32 *got) {
    const struct {
        u32 option, pad;
        u64 offset, size;
    } in = {0, 0, offset, size};
    u64 n = 0;
    const Result rc = call(file, 0, &(Call){.in = &in, .in_size = sizeof in, .out = &n, .out_size = 8, .receive = data, .size = size, .device = true});
    *got = (u32)n;
    return rc;
}

static Result writeFile(Handle file, u64 offset, const void *data, u32 size) {
    const struct {
        u32 option, pad;
        u64 offset, size;
    } in = {0, 0, offset, size};
    return size ? call(file, 1, &(Call){.in = &in, .in_size = sizeof in, .send = data, .size = size, .device = true}) : 0;
}

static Result finishFile(Handle file) {
    const Result rc = call(file, 2, &(Call){0});  // Flush
    closeHandle(file);
    return rc;
}

static u32 writeHex(char *out, u32 value) {
    for (u32 i = 0; i < 8; i++) out[i] = "0123456789ABCDEF"[value >> (28 - 4 * i) & 0xF];
    return 8;
}

static void logWrite(const char *text, u32 size) {
    if (!writeFile(g_log, g_log_at, text, size)) g_log_at += size;
    call(g_log, 2, &(Call){0});  // Flush
}

static Result say(const char *step, Result rc) {
    char line[80];
    const u32 n = length(step);
    memcpy(line, step, n);
    line[n] = ':';
    line[n + 1] = ' ';
    writeHex(line + n + 2, rc);
    line[n + 10] = '\n';
    if (g_log) {
        logWrite(line, n + 11);
    } else if (g_early_size + n + 11 <= sizeof g_early) {
        memcpy(g_early + g_early_size, line, n + 11);
        g_early_size += n + 11;
    }
    return rc;
}

// Copying ------------------------------------------------------------------------------------------------------------

static Result copyRomFs(Handle sm, Copy32Out *out) {
    const u64 pid = 0;
    Handle fs, storage, file;
    u64 size = 0;
    Result rc = say("fsp-srv", getService(sm, "fsp-srv", &fs));
    if (!rc) rc = say("as the game", call(fs, 1, &(Call){.in = &pid, .in_size = 8, .pid = true}));
    if (!rc) rc = say("RomFS", call(fs, 200, &(Call){.handle = &storage}));
    if (!rc) rc = say("its size", call(storage, 4, &(Call){.out = &size, .out_size = 8}));
    if (!rc) rc = say("its file", createFile(COPY32_ROMFS, size, &file));
    if (rc) return rc;
    for (u64 at = 0; at < size && !rc;) {
        const u32 n = size - at < PIECE ? (u32)(size - at) : PIECE;
        const u64 in[2] = {at, n};
        rc = call(storage, 0, &(Call){.in = in, .in_size = sizeof in, .receive = g_buffer, .size = n, .device = true});
        if (rc) {
            say("a read", rc);
            break;
        }
        copy32Sum(out->romfs_sum, g_buffer, n);
        rc = writeFile(file, at, g_buffer, n);
        if (rc) say("a write", rc);
        at += n;
    }
    const Result flushed = finishFile(file);
    out->romfs_size = size;
    return say("RomFS copied", rc ? rc : flushed);
}

typedef struct {
    u8 name[PATH], pad[3];
    int8_t type;  // 0 for a folder
    u8 pad2[3];
    u64 size;
} DirectoryEntry;
_Static_assert(sizeof(DirectoryEntry) == 0x310, "a directory entry");

static Result put(Handle file, Copy32Out *out, const void *data, u32 size) {
    const Result rc = writeFile(file, out->manual_size, data, size);
    copy32Sum(out->manual_sum, data, size);
    out->manual_size += size;
    return rc;
}

// Writes every file and folder in a folder. Sizes are padded to 4 bytes.
static Result copyFolder(Handle fs, const char *folder, Handle file, Copy32Out *out, u32 depth) {
    Handle directory, from;
    const u32 both = 3, folder_length = length(folder);
    Result rc = call(fs, 9, &(Call){.in = &both, .in_size = 4, .paths = {path(0, folder_length ? folder : "/")}, .handle = &directory});
    if (rc) return rc;
    while (!rc) {
        DirectoryEntry found;
        Copy32Entry entry;
        u64 count = 0;
        rc = call(directory, 0, &(Call){.out = &count, .out_size = 8, .receive = &found, .size = sizeof found});
        if (rc || !count) break;
        const u32 name_length = length((const char *)found.name);
        if (folder_length + 1 + name_length >= PATH || depth == 16 || found.size >= COPY32_FOLDER) {
            rc = BAD_REPLY;
            break;
        }
        memset(&entry, 0, sizeof entry);
        memcpy(entry.path, folder, folder_length);
        entry.path[folder_length] = '/';
        memcpy(entry.path + folder_length + 1, found.name, name_length);
        entry.size = found.type ? (u32)found.size : COPY32_FOLDER;
        rc = put(file, out, &entry, sizeof entry);
        if (!rc && !found.type) rc = copyFolder(fs, entry.path, file, out, depth + 1);
        if (rc || !found.type) continue;
        from = 0;
        rc = openFile(fs, entry.path, 1, &from);
        for (u32 at = 0; at < entry.size && !rc;) {
            u32 got = 0;
            const u32 n = entry.size - at < PIECE ? entry.size - at : PIECE;
            rc = readFile(from, at, g_buffer, n, &got);
            if (!rc && got != n) rc = BAD_REPLY;
            const u32 padded = (n + 3) & ~3u;
            for (u32 i = n; i < padded; i++) g_buffer[i] = 0;
            if (!rc) rc = put(file, out, g_buffer, padded);
            at += n;
        }
        if (from) closeHandle(from);
    }
    closeHandle(directory);
    return rc;
}

static Result copyManual(Handle hen, Handle root, const Copy32In *in, Copy32Out *out) {
    struct {
        u8 type, pad[7];
        u64 program;
    } resolve = {4, {0}, in->program};
    const struct {
        u32 type, pad;
        u64 program;
    } open = {4, 0, in->program};
    Handle sm, ns, documents, fs, file;
    Result rc = say("service manager", call(hen, 19, &(Call){.handle = &sm}));
    if (!rc) rc = say("ns:am2", getService(sm, "ns:am2", &ns));
    if (!rc) rc = say("documents", call(ns, 7999, &(Call){.handle = &documents}));
    if (!rc) say("manual resolved", call(documents, 23, &(Call){.in = &resolve, .in_size = sizeof resolve}));
    // The system can already know where it is, as the program runs.
    rc = say("manual", call(root, 7, &(Call){.in = &open, .in_size = sizeof open, .handle = &fs}));
    if (!rc) rc = say("its file", createFile(COPY32_MANUAL, 0, &file));
    if (rc) return rc;
    rc = copyFolder(fs, "", file, out, 0);
    const Result flushed = finishFile(file);
    return say("manual copied", rc ? rc : flushed);
}

// The game to the system --------------------------------------------------------------------------------------------

static Handle g_controller, g_functions;

static Result openApplication(Handle sm) {
    const u64 zero[2] = {0, 0};
    const u8 yes = 1;
    Handle applet, proxy;
    Result rc = say("appletOE", getService(sm, "appletOE", &applet));
    for (u32 tries = 0; !rc && tries < 1000; tries++) {
        rc = call(applet, 10, &(Call){.in = zero, .in_size = sizeof zero, .pid = true, .copy = SELF, .handle = &proxy});
        if (rc != 0x19280) break;  // busy
        sleepMs(10);
        rc = tries < 999 ? 0 : rc;
    }
    if (!say("application", rc)) rc = say("controller", call(proxy, 1, &(Call){.handle = &g_controller}));
    if (!rc) rc = say("functions", call(proxy, 20, &(Call){.handle = &g_functions}));
    if (rc) return rc;
    u8 running = 0;
    say("running", call(g_functions, 40, &(Call){.out = &running, .out_size = 1}));
    say("awake", call(g_controller, 68, &(Call){.in = &yes, .in_size = 1}));
    return 0;
}

static Result restart(u32 program) {
    const struct {
        u32 kind, pad;
        u64 program;
    } in = {0, 0, program};
    const Result rc = say("channel", call(g_functions, 121, &(Call){0}));
    return rc ? rc : say("restart", call(g_functions, 120, &(Call){.in = &in, .in_size = sizeof in}));
}

// Closes the game as a game does itself. Without this the system shows an error.
static void leave(void) {
    if (!g_controller || say("exit", call(g_controller, 0, &(Call){0}))) return;
    for (;;) sleepMs(1000);
}

static void run(Handle sm) {
    static Copy32In in;
    static Copy32Out out;
    const u64 pid = 0;
    Handle ro, hen, root, file;
    u32 got = 0;
    Result rc = getService(sm, "ldr:ro", &ro);
    if (!rc) rc = call(ro, 4, &(Call){.in = &pid, .in_size = 8, .pid = true, .copy = SELF});
    if (!rc) rc = call(ro, 65004, &(Call){.in = &pid, .in_size = 8, .pid = true, .handle = &hen});  // kaiHEN's session for homebrew
    if (!rc) rc = call(hen, 16, &(Call){.handle = &root});                                          // one of fsp-srv that can open the SD card
    if (!rc) rc = call(root, 18, &(Call){.handle = &g_sd});
    if (!rc) rc = openFile(g_sd, COPY32_IN, 1, &file);
    if (rc) return;
    rc = readFile(file, 0, &in, sizeof in, &got);
    closeHandle(file);
    if (rc || got != sizeof in || in.magic != COPY32_MAGIC || in.rtld[sizeof in.rtld - 1]) return;
    if (createFile(COPY32_LOG, 0, &g_log)) g_log = 0;
    else logWrite(g_early, g_early_size);

    // This comes first so that whatever starts next opens nsd-dump.
    say("old loader", call(g_sd, 1, &(Call){.paths = {path(0, in.rtld)}}));
    if (say("new loader", call(g_sd, 5, &(Call){.paths = {path(0, COPY32_LOADER), path(1, in.rtld)}}))) return;

    out.magic = COPY32_MAGIC;
    out.program = in.program;
    rc = copyRomFs(sm, &out);
    if (!rc && in.manual) out.manual = !copyManual(hen, root, &in, &out);
    if (!rc) rc = say("result's file", createFile(COPY32_OUT, sizeof out, &file));
    if (!rc) rc = writeFile(file, 0, &out, sizeof out);
    if (!rc) rc = finishFile(file);
    say("result", rc);
    rc = g_functions ? restart(in.next) : BAD_REPLY;
    while (!rc) sleepMs(1000);  // the system ends the program
}

__attribute__((used)) void copy32(void) {
    const u64 pid = 0;
    Handle sm;
    while (connectToPort("sm:", &sm)) sleepMs(50);
    if (call(sm, 0, &(Call){.in = &pid, .in_size = 8, .pid = true})) return;
    openApplication(sm);
    run(sm);
    leave();
}
