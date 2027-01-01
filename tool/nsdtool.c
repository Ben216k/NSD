// SPDX-License-Identifier: MIT
// The command line tool. SPEC.md describes the unpacked folder that extract writes and pack reads.
#include "../lib/internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PATH 4096

#ifdef _WIN32
#include <windows.h>

#include <direct.h>
#include <io.h>

// nsdtool.manifest makes the paths these take UTF-8.
#define mkdir(path, mode) _mkdir(path)
#define rename(from, to) (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : (errno = EACCES, -1))

static ssize_t transfer(int fd, void *data, size_t n, uint64_t offset, bool write) {
    OVERLAPPED at = {.Offset = (DWORD)offset, .OffsetHigh = (DWORD)(offset >> 32)};
    const HANDLE file = (HANDLE)_get_osfhandle(fd);
    const DWORD part = n < 1u << 30 ? (DWORD)n : 1u << 30;
    DWORD done = 0;
    const BOOL ok = write ? WriteFile(file, data, part, &done, &at) : ReadFile(file, data, part, &done, &at);
    return ok ? (ssize_t)done : -1;
}

static ssize_t pread(int fd, void *out, size_t n, off_t offset) { return transfer(fd, out, n, (uint64_t)offset, false); }
static ssize_t pwrite(int fd, const void *data, size_t n, off_t offset) { return transfer(fd, (void *)data, n, (uint64_t)offset, true); }

static int processors(void) {
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return (int)info.dwNumberOfProcessors;
}
#else
#define O_BINARY 0

static int processors(void) { return (int)sysconf(_SC_NPROCESSORS_ONLN); }
#endif

static const char *g_types[] = {"Meta", "Program", "Data", "Control", "HtmlDocument", "LegalInformation", "DeltaFragment"};
static const char *g_kinds[] = {"", "PFS0", "RomFS", "patch"};

static int complain(const char *what, const char *why) {
    fprintf(stderr, "nsdtool: %s: %s\n", what, why);
    return 1;
}

static int fileRead(void *ctx, uint64_t offset, void *out, size_t n) {
    uint8_t *to = out;
    while (n) {
        const ssize_t got = pread((int)(intptr_t)ctx, to, n, (off_t)offset);
        if (got <= 0) return -1;
        to += got;
        offset += (uint64_t)got;
        n -= (size_t)got;
    }
    return 0;
}

static int fileWrite(void *ctx, uint64_t offset, const void *data, size_t n) {
    const uint8_t *from = data;
    while (n) {
        const ssize_t done = pwrite((int)(intptr_t)ctx, from, n, (off_t)offset);
        if (done <= 0) return -1;
        from += done;
        offset += (uint64_t)done;
        n -= (size_t)done;
    }
    return 0;
}

// Files stay open until the tool exits, as everything reads from them until then.
static bool openFile(const char *path, NsdSource *out) {
    const int fd = open(path, O_RDONLY | O_BINARY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        complain(path, fd < 0 ? strerror(errno) : "isn't a file");
        if (fd >= 0) close(fd);
        return false;
    }
    *out = (NsdSource){fileRead, (void *)(intptr_t)fd, (uint64_t)st.st_size};
    return true;
}

static void hashText(const uint8_t sha256[32], char out[65]) {
    for (unsigned i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", sha256[i]);
}

static const char *recordType(uint8_t type) {
    switch (type) {
        case NsdMeta_Application: return "Application";
        case NsdMeta_Patch: return "Patch";
        case NsdMeta_AddOnContent: return "AddOnContent";
        case NsdMeta_DataPatch: return "DataPatch";
        default: return "Record";
    }
}

static const char *platform(const NsdRecord *r) { return r->platform == 0 ? "Switch" : r->platform == 1 ? "Switch 2" : "an unknown console"; }

// pack ---------------------------------------------------------------------------------------------------------------

typedef struct {
    NsdId id;
    bool meta;
    char name[48];
    NcdInput input;
    NsdRecord record;
    bool has_code_info;
    uint8_t code_info[NSD_CODE_INFO_SIZE];
} Loose;

static bool looseFolder(const char *path, NcdInput *in, uint32_t index) {
    DIR *dir = opendir(path);
    if (!dir) return complain(path, strerror(errno)), false;
    const char **names = NULL;
    NsdSource *files = NULL;
    uint32_t count = 0;
    bool ok = true;
    for (struct dirent *e; ok && (e = readdir(dir));) {
        if (e->d_name[0] == '.') continue;
        char file[PATH];
        snprintf(file, sizeof file, "%s/%s", path, e->d_name);
        names = realloc(names, (count + 1) * sizeof *names);
        files = realloc(files, (count + 1) * sizeof *files);
        ok = openFile(file, &files[count]);
        names[count++] = strdup(e->d_name);
    }
    closedir(dir);
    if (ok && !count) ok = !complain(path, "is empty");
    NsdPfs0Builder *builder = malloc(sizeof *builder);  // lives until the tool exits
    if (ok && nsdPfs0Build(names, files, count, builder)) ok = !complain(path, "can't be made into a PFS0");
    if (ok) in->sections[in->section_count++] = (NsdSectionInput){.kind = NsdKind_Pfs0, .index = index, .image = builder->source};
    return ok;
}

static int byIndex(const void *a, const void *b) {
    return (int)((const NsdSectionInput *)a)->index - (int)((const NsdSectionInput *)b)->index;
}

static bool looseContent(const char *folder, const char *name, Loose *out) {
    char path[PATH];
    snprintf(path, sizeof path, "%s/%s", folder, name);
    DIR *dir = opendir(path);
    if (!dir) return complain(path, strerror(errno)), false;
    bool ok = true, raw = false;
    for (struct dirent *e; ok && (e = readdir(dir));) {
        if (e->d_name[0] == '.') continue;
        char file[PATH], *end;
        if (snprintf(file, sizeof file, "%s/%s", path, e->d_name) >= (int)sizeof file) return complain(path, "is too long"), false;
        unsigned long long size;
        NsdSource source;
        if (sscanf(e->d_name, "raw.%llu.bin", &size) == 1) {
            const uint64_t want = size < NSD_PREFIX_SIZE ? size : NSD_PREFIX_SIZE;
            char name[48];
            snprintf(name, sizeof name, "raw.%llu.bin", size);
            if (raw || strcmp(name, e->d_name)) {
                ok = !complain(file, raw ? "is a second raw file" : "isn't part of an unpacked content");
                continue;
            }
            ok = openFile(file, &source);
            if (ok && (source.size != want || nsdRead(&source, 0, out->input.prefix, want))) ok = !complain(file, "has the wrong size");
            out->input.raw_size = size;
            raw = true;
            continue;
        }
        if (!strcmp(e->d_name, "codeinfo.bin")) {
            ok = openFile(file, &source);
            if (ok && (source.size != NSD_CODE_INFO_SIZE || nsdRead(&source, 0, out->code_info, NSD_CODE_INFO_SIZE))) ok = !complain(file, "has the wrong size");
            out->has_code_info = true;
            continue;
        }
        const unsigned long index = strtoul(e->d_name, &end, 10);
        const bool romfs = !strcmp(end, ".romfs");
        char digits[24];
        snprintf(digits, sizeof digits, "%lu", index);
        const bool plain = !strncmp(e->d_name, digits, strlen(digits)) && end == e->d_name + strlen(digits);
        if (!plain || (*end && !romfs && strcmp(end, ".pfs0")) || index >= NSD_MAX_SECTIONS ||
            out->input.section_count == NSD_MAX_SECTIONS) {
            ok = !complain(file, "isn't part of an unpacked content");
        } else if (!*end) {
            ok = looseFolder(file, &out->input, (uint32_t)index);
        } else if ((ok = openFile(file, &source))) {
            out->input.sections[out->input.section_count++] =
                (NsdSectionInput){.kind = romfs ? NsdKind_RomFs : NsdKind_Pfs0, .index = (uint32_t)index, .image = source};
        }
    }
    closedir(dir);
    if (ok && (!raw || !out->input.section_count)) ok = !complain(path, raw ? "has no sections" : "has no raw.<size>.bin");
    if (!ok) return false;
    qsort(out->input.sections, out->input.section_count, sizeof *out->input.sections, byIndex);
    if (out->has_code_info && nsdCodeInfoCheck(&out->input.sections[0].image, out->code_info)) return complain(path, "has a codeinfo.bin that isn't of its code"), false;
    if (out->meta && nsdRecordRead(&out->input.sections[0].image, &out->record)) return complain(path, "doesn't hold a content record"), false;
    return true;
}

static Loose *looseFind(Loose *list, uint32_t count, const NsdId *id) {
    for (uint32_t i = 0; i < count; i++)
        if (!memcmp(&list[i].id, id, sizeof *id)) return &list[i];
    return NULL;
}

// Puts the contents in the order SPEC.md gives.
static bool looseOrder(Loose *list, uint32_t count, NsdRecord *records, uint32_t record_count) {
    NsdId *ids = malloc((count + 1) * sizeof *ids);
    if (!ids) return false;
    for (uint32_t i = 0; i < count; i++) ids[i] = list[i].id;
    nsdFileOrder(records, record_count, ids, count);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t j = i;
        while (memcmp(&list[j].id, &ids[i], sizeof *ids)) j++;
        const Loose l = list[i];
        list[i] = list[j];
        list[j] = l;
    }
    free(ids);
    return true;
}

typedef struct {
    unsigned exponent;
    int level;
    int threads;
    bool patches;
    uint8_t codec;
    unsigned min_savings;
    bool write_manifest;
    bool write_chash;
    const char *file_order_path;
} PackOpts;

typedef struct {
    char **paths;
    size_t count;
} OrderList;

static bool loadOrderList(const char *path, OrderList *out) {
    memset(out, 0, sizeof *out);
    FILE *f = fopen(path, "r");
    if (!f) return complain(path, strerror(errno)), false;
    char line[PATH];
    while (fgets(line, sizeof line, f)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        if (!n || line[0] == '#') continue;
        out->paths = realloc(out->paths, (out->count + 1) * sizeof *out->paths);
        out->paths[out->count++] = strdup(line);
    }
    fclose(f);
    return true;
}

typedef struct {
    const NsdSource *src;
    NsdTreeEntry *entries;
    uint32_t count, cap;
    bool oom;
} RomFsCollector;

static void addTreeEntry(RomFsCollector *c, const char *path, const void *data, uint64_t size, bool folder) {
    if (c->oom) return;
    if (c->count == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 64;
        NsdTreeEntry *next = realloc(c->entries, c->cap * sizeof *next);
        if (!next) { c->oom = true; return; }
        c->entries = next;
    }
    c->entries[c->count++] = (NsdTreeEntry){strdup(path), data, size, folder};
}

static bool hasFolder(const RomFsCollector *c, const char *path) {
    for (uint32_t i = 0; i < c->count; i++)
        if (c->entries[i].folder && !strcmp(c->entries[i].path, path)) return true;
    return false;
}

static int collectRomFsFile(void *ctx, const char *path, uint64_t offset, uint64_t size) {
    RomFsCollector *c = ctx;
    // Ensure parent folder entries exist.
    char parent[PATH];
    snprintf(parent, sizeof parent, "%s", path);
    for (char *p = parent + 1; (p = strchr(p, '/')); p++) {
        *p = 0;
        if (!hasFolder(c, parent)) addTreeEntry(c, parent, NULL, 0, true);
        *p = '/';
    }
    uint8_t *buf = size ? malloc((size_t)size) : NULL;
    if (size && (!buf || nsdRead(c->src, offset, buf, (size_t)size))) {
        free(buf);
        return NSD_IO;
    }
    addTreeEntry(c, path, buf, size, false);
    return c->oom ? NSD_MEMORY : NSD_OK;
}

typedef struct {
    uint8_t *data;
    size_t size;
} MemBuf;

static int memRead(void *ctx, uint64_t offset, void *out, size_t n) {
    const MemBuf *m = ctx;
    if (offset > m->size || n > m->size - offset) return -1;
    memcpy(out, m->data + offset, n);
    return 0;
}

static bool reorderRomFsSection(NsdSectionInput *sec, const OrderList *order) {
    if (!order || !order->count || sec->kind != NsdKind_RomFs) return true;
    if (nsdRomFsCheck(&sec->image)) return true; // not a valid RomFS (e.g., synthetic test data)
    RomFsCollector c = {.src = &sec->image};
    if (nsdRomFsEach(&sec->image, collectRomFsFile, &c)) return false;
    uint8_t *img = NULL;
    uint64_t sz = 0;
    const int rc = nsdRomFsBuildOrdered(c.entries, c.count, (const char *const *)order->paths, order->count, &img, &sz);
    for (uint32_t i = 0; i < c.count; i++) {
        free((void *)c.entries[i].path);
        free((void *)c.entries[i].data);
    }
    free(c.entries);
    if (rc) return false;
    MemBuf *mb = malloc(sizeof *mb); // lives until tool exits
    mb->data = img;
    mb->size = (size_t)sz;
    sec->image = (NsdSource){memRead, mb, sz};
    return true;
}

static uint8_t *buildManifest(const NsdRecord *records, uint32_t record_count, size_t *out_size) {
    const size_t total = 0x28 + 0x20ULL * record_count;
    uint8_t *buf = calloc(1, total);
    if (!buf) return NULL;
    // Choose primary playable record: Switch 2 Patch > Switch 1 Patch > Application.
    const NsdRecord *best = &records[0];
    uint8_t flags = 0;
    for (uint32_t i = 0; i < record_count; i++) {
        const NsdRecord *r = &records[i];
        if (r->platform == 1 || (r->id >> 56) == 0x04) flags |= 1u;
        if (r->type == NsdMeta_AddOnContent || r->type == NsdMeta_DataPatch) flags |= 2u;
        if (r->type != NsdMeta_Application && r->type != NsdMeta_Patch) continue;
        const bool b_play = best->type == NsdMeta_Application || best->type == NsdMeta_Patch;
        if (!b_play ||
            (r->type == NsdMeta_Patch && best->type != NsdMeta_Patch) ||
            (r->type == best->type && r->platform > best->platform) ||
            (r->type == best->type && r->platform == best->platform && r->version > best->version))
            best = r;
    }
    memcpy(buf, NSD_MANIFEST_MAGIC, 8);
    put32(buf + 0x08, NSD_MANIFEST_VERSION);
    put32(buf + 0x0C, record_count);
    put64(buf + 0x10, best->base_id ? best->base_id : best->id);
    put32(buf + 0x18, best->version);
    put32(buf + 0x1C, 0);
    buf[0x20] = best->platform;
    buf[0x21] = flags;
    for (uint32_t i = 0; i < record_count; i++) {
        uint8_t *e = buf + 0x28 + 0x20ULL * i;
        const NsdRecord *r = &records[i];
        put64(e + 0x00, r->id);
        put64(e + 0x08, r->base_id ? r->base_id : r->id);
        put32(e + 0x10, r->version);
        e[0x14] = r->type;
        e[0x15] = r->platform;
        uint64_t mask = 0;
        for (uint32_t c = 0; c < r->count; c++)
            if (r->contents[c].type < 64) mask |= 1ULL << r->contents[c].type;
        put64(e + 0x18, mask);
    }
    *out_size = total;
    return buf;
}

static uint8_t *buildChash(const NsdSource *image, uint32_t section_index, uint32_t chunk_size, size_t *out_size) {
    const uint64_t chunks = image->size == 0 ? 0 : (image->size - 1) / chunk_size + 1;
    const size_t total = 0x40 + (size_t)chunks * 32u;
    uint8_t *buf = calloc(1, total);
    uint8_t *tmp = malloc(chunk_size);
    if (!buf || !tmp) {
        free(buf);
        free(tmp);
        return NULL;
    }
    memcpy(buf, NSD_CHASH_MAGIC, 8);
    put32(buf + 0x08, NSD_CHASH_VERSION);
    put32(buf + 0x0C, section_index);
    put32(buf + 0x10, chunk_size);
    put32(buf + 0x14, (uint32_t)chunks);
    put64(buf + 0x18, image->size);
    for (uint64_t c = 0; c < chunks; c++) {
        const uint64_t off = c * chunk_size;
        const size_t n = image->size - off < chunk_size ? (size_t)(image->size - off) : chunk_size;
        if (nsdRead(image, off, tmp, n)) {
            free(buf);
            free(tmp);
            return NULL;
        }
        Sha sha;
        shaInit(&sha);
        shaUpdate(&sha, tmp, n);
        shaFinal(&sha, buf + 0x40 + (size_t)c * 32u);
    }
    Sha root;
    shaInit(&root);
    if (chunks) shaUpdate(&root, buf + 0x40, (size_t)chunks * 32u);
    shaFinal(&root, buf + 0x20);
    free(tmp);
    *out_size = total;
    return buf;
}

static int pack(const char *folder, const char *to, const PackOpts *opts) {
    OrderList order = {0};
    if (opts->file_order_path && !loadOrderList(opts->file_order_path, &order)) return 1;

    DIR *dir = opendir(folder);
    if (!dir) return complain(folder, strerror(errno));
    Loose *list = NULL;
    uint32_t count = 0, records = 0, infos = 0;
    for (struct dirent *e; (e = readdir(dir));) {
        if (e->d_name[0] == '.') continue;
        list = realloc(list, (count + 1) * sizeof *list);
        Loose *l = &list[count++];
        memset(l, 0, sizeof *l);
        l->meta = strlen(e->d_name) == 37 && !strcmp(e->d_name + 32, ".cnmt");
        if ((!l->meta && strlen(e->d_name) != 32) || !nsdIdParse(e->d_name, &l->id)) return complain(e->d_name, "isn't a content ID");
        snprintf(l->name, sizeof l->name, "%s.ncd", e->d_name);
        if (!looseContent(folder, e->d_name, l)) return 1;
        if (order.count) {
            for (uint32_t s = 0; s < l->input.section_count; s++)
                if (!reorderRomFsSection(&l->input.sections[s], &order))
                    return complain(l->name, "couldn't reorder RomFS");
        }
        records += l->meta;
        infos += l->has_code_info;
    }
    closedir(dir);
    if (!records) return complain(folder, "has no content record");

    NsdRecord *all = calloc(records, sizeof *all);
    for (uint32_t i = 0, r = 0; i < count; i++) {
        if (!list[i].meta) continue;
        all[r] = list[i].record;
        all[r++].meta = list[i].id;
    }
    if (!looseOrder(list, count, all, records)) return complain(folder, nsdError(NSD_MEMORY));
    for (uint32_t r = 0; opts->patches && r < records; r++) {
        for (uint32_t i = 0; i < all[r].count; i++) {
            const NsdContent *c = &all[r].contents[i], *b = nsdBaseOf(all, records, &all[r], c);
            Loose *update = looseFind(list, count, &c->id), *base = b ? looseFind(list, count, &b->id) : NULL;
            if (!update || !base || update == base) continue;
            for (uint32_t s = 0; s < update->input.section_count; s++) {
                NsdSectionInput *in = &update->input.sections[s];
                for (uint32_t k = 0; in->kind == NsdKind_RomFs && k < base->input.section_count; k++) {
                    NsdSectionInput *of = &base->input.sections[k];
                    if (of->index != in->index || of->kind != NsdKind_RomFs) continue;
                    in->kind = NsdKind_Patch;
                    in->base_id = base->id;
                    in->base_index = of->index;
                    in->base = of->image;
                    of->later_patches++;
                }
            }
        }
    }

    // Count optional chash sidecars and manifest.
    uint32_t chash_count = 0;
    if (opts->write_chash) {
        for (uint32_t i = 0; i < count; i++) {
            if (list[i].meta) continue;
            for (uint32_t s = 0; s < list[i].input.section_count; s++)
                if (list[i].input.sections[s].image.size >= NSD_CHASH_DEFAULT_CHUNK)
                    chash_count++;
        }
    }
    const uint32_t manifest_entries = opts->write_manifest ? 1u : 0u;
    const uint32_t total_entries = count + infos + chash_count + manifest_entries;

    char partial[PATH];
    snprintf(partial, sizeof partial, "%s.partial", to);
    const int fd = open(partial, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0644);
    if (fd < 0) return complain(partial, strerror(errno));
    const char **names = malloc(total_entries * sizeof *names);
    uint32_t at = 0;
    for (uint32_t i = 0; i < count; i++) names[at++] = list[i].name;
    for (uint32_t i = 0; i < count; i++) {
        if (!list[i].has_code_info) continue;
        char *name = malloc(48);
        snprintf(name, 48, "%.32s.codeinfo", list[i].name);
        names[at++] = name;
    }
    if (opts->write_chash) {
        for (uint32_t i = 0; i < count; i++) {
            if (list[i].meta) continue;
            for (uint32_t s = 0; s < list[i].input.section_count; s++) {
                if (list[i].input.sections[s].image.size < NSD_CHASH_DEFAULT_CHUNK) continue;
                char *name = malloc(48);
                snprintf(name, 48, "%.32s_s%u.chash", list[i].name, list[i].input.sections[s].index);
                names[at++] = name;
            }
        }
    }
    if (opts->write_manifest) names[at++] = NSD_MANIFEST_NAME;

    NsdWriter w;
    int rc = nsdWriterOpen(&w, (NsdSink){fileWrite, (void *)(intptr_t)fd}, names, total_entries,
                           opts->exponent, opts->level, opts->threads);
    if (!rc) rc = nsdWriterSetOptions(&w, opts->codec, opts->min_savings);
    for (uint32_t i = 0; !rc && i < count; i++) {
        fprintf(stderr, "[%u/%u] %s\n", i + 1, count, list[i].name);
        rc = nsdWriterAdd(&w, &list[i].input);
    }
    for (uint32_t i = 0; !rc && i < count; i++)
        if (list[i].has_code_info) rc = nsdWriterAddCodeInfo(&w, list[i].code_info);
    if (opts->write_chash) {
        for (uint32_t i = 0; !rc && i < count; i++) {
            if (list[i].meta) continue;
            for (uint32_t s = 0; !rc && s < list[i].input.section_count; s++) {
                const NsdSectionInput *sec = &list[i].input.sections[s];
                if (sec->image.size < NSD_CHASH_DEFAULT_CHUNK) continue;
                size_t csz = 0;
                uint8_t *cbuf = buildChash(&sec->image, sec->index, NSD_CHASH_DEFAULT_CHUNK, &csz);
                rc = cbuf ? nsdWriterAddRawEntry(&w, cbuf, csz) : NSD_MEMORY;
                free(cbuf);
            }
        }
    }
    if (!rc && opts->write_manifest) {
        size_t msz = 0;
        uint8_t *mbuf = buildManifest(all, records, &msz);
        rc = mbuf ? nsdWriterAddRawEntry(&w, mbuf, msz) : NSD_MEMORY;
        free(mbuf);
    }
    if (!rc) rc = nsdWriterClose(&w);
    if (close(fd) && !rc) rc = NSD_IO;

    // Opening it checks that it is complete, before it gets its name.
    if (!rc) {
        Nsd nsd;
        NsdSource source;
        char problem[256] = "";
        const bool open = openFile(partial, &source), whole = open && !nsdOpen(&nsd, source, problem);
        if (whole) nsdClose(&nsd);
        if (open) close((int)(intptr_t)source.ctx);
        if (!whole) {
            unlink(partial);
            return open ? complain(folder, problem) : 1;
        }
        if (rename(partial, to)) return complain(to, strerror(errno));
        return 0;
    }
    unlink(partial);
    return complain(to, nsdError(rc));
}

// Everything else ----------------------------------------------------------------------------------------------------

static const char *codecName(uint8_t ver, uint8_t type) {
    if (ver == NSD_NCZBLOCK_VER_ZSTD) return "zstd";
    if (type == NSD_NCZBLOCK_TYPE_LZ4) return "v3-lz4";
    if (type == NSD_NCZBLOCK_TYPE_HYBRID) return "v3-hybrid";
    return "v3-zstd";
}

static int info(const Nsd *nsd) {
    printf("%llu bytes, %u contents", (unsigned long long)nsd->source.size, nsd->count);
    if (nsd->has_manifest) printf(", manifest");
    if (nsd->chash_count) printf(", %u chunk-hash table(s)", nsd->chash_count);
    printf("\n");
    for (uint32_t i = 0; i < nsd->record_count; i++) {
        const NsdRecord *r = &nsd->records[i];
        printf("\n%s %016llx v%u for %s\n", recordType(r->type), (unsigned long long)r->id, r->version,
               platform(r));
        for (int c = -1; c < (int)r->count; c++) {
            const NsdEntry *e = c < 0 ? nsdFind(nsd, &r->meta) : nsdFind(nsd, &r->contents[c].id);
            if (!e) continue;
            char id[33];
            nsdIdText(&e->id, id);
            printf("  %s %s", id, c < 0 ? g_types[0] : r->contents[c].type < 7 ? g_types[r->contents[c].type] : "unknown");
            if (c >= 0 && r->contents[c].id_offset) printf(", ID offset %u", r->contents[c].id_offset);
            printf(", %llu bytes from %llu (%s, 2^%u)\n",
                   (unsigned long long)e->ncd.source.size, (unsigned long long)e->ncd.raw_size,
                   codecName(e->ncd.block_version, e->ncd.block_type), e->ncd.exponent);
            for (uint32_t s = 0; s < e->ncd.section_count; s++) {
                const NcdSection *section = &e->ncd.sections[s];
                printf("    %u %s, %llu bytes", section->index, g_kinds[section->kind], (unsigned long long)section->image.size);
                if (section->kind == NsdKind_Patch) {
                    nsdIdText(&section->base_id, id);
                    printf(", %llu of them not in %s, %zu ranges", (unsigned long long)section->patch_size, id, section->range_count);
                }
                printf("\n");
            }
            if (e->has_code_info) printf("    code info\n");
        }
    }
    return 0;
}

// Lists each section's hash, which is what two dumps of the same content share.
static int verify(const Nsd *nsd) {
    int bad = 0;
    for (uint32_t i = 0; i < nsd->count; i++) {
        const NsdEntry *e = &nsd->entries[i];
        char id[33], want[65], got[65] = "";
        nsdIdText(&e->id, id);
        for (uint32_t s = 0; s < e->ncd.section_count; s++) {
            const NcdSection *section = &e->ncd.sections[s];
            uint8_t sha256[32];
            hashText(section->sha256, want);
            const int rc = nsdHash(&section->image, sha256);
            if (!rc) hashText(sha256, got);
            const bool ok = !rc && !strcmp(want, got);
            bad += !ok;
            printf("%s %u %s%s%s\n", id, section->index, want, ok ? "" : " BAD: ", ok ? "" : rc ? nsdError(rc) : got);
        }
        NsdSlice slice;
        const NsdSource prefix = nsdSlice(&slice, e->ncd.source, 0, NSD_PREFIX_SIZE);
        uint8_t raw_sha256[32];
        if (nsdHash(&prefix, raw_sha256) || memcmp(raw_sha256, e->ncd.prefix_sha256, 32)) {
            printf("%s BAD: its raw prefix is damaged\n", id);
            bad++;
        }
        if (e->has_code_info && nsdCodeInfoCheck(&e->ncd.sections[0].image, e->code_info)) {
            printf("%s BAD: its code info is damaged\n", id);
            bad++;
        }
        if (!ncdIsClean(&e->ncd)) {
            printf("%s BAD: it has bytes that don't belong to it\n", id);
            bad++;
        }
        if (e->meta && e->ncd.raw_size <= NSD_PREFIX_SIZE) {
            const NsdSource raw = nsdSlice(&slice, e->ncd.source, 0, e->ncd.raw_size);
            uint8_t sha256[32];
            if (nsdHash(&raw, sha256) || memcmp(sha256, &e->id, 16)) {
                printf("%s BAD: its raw bytes don't match its ID\n", id);
                bad++;
            }
        }
    }
    // Verify optional <cid>_s<idx>.chash sidecars if present.
    for (uint32_t i = 0; i < nsd->pfs0.count; i++) {
        const NsdFile *f = &nsd->pfs0.files[i];
        const size_t n = strlen(f->name);
        if (n < 41 || n > 42 || f->name[32] != '_' || f->name[33] != 's' || strcmp(f->name + n - 6, ".chash"))
            continue;
        NsdId cid;
        if (!nsdIdParse(f->name, &cid)) continue;
        const uint32_t sec_idx = (uint32_t)strtoul(f->name + 34, NULL, 10);
        const NsdEntry *e = nsdFind(nsd, &cid);
        const NcdSection *section = NULL;
        for (uint32_t s = 0; e && s < e->ncd.section_count; s++)
            if (e->ncd.sections[s].index == sec_idx) section = &e->ncd.sections[s];
        if (!section) continue;

        uint8_t *cbuf = malloc((size_t)f->size);
        bool ok = cbuf && !nsdRead(&nsd->source, f->offset, cbuf, (size_t)f->size);
        if (ok) {
            const uint32_t chunk_sz = get32(cbuf + 0x10), chunks = get32(cbuf + 0x14);
            Sha root;
            uint8_t root_got[32];
            shaInit(&root);
            if (chunks) shaUpdate(&root, cbuf + 0x40, (size_t)chunks * 32u);
            shaFinal(&root, root_got);
            if (memcmp(root_got, cbuf + 0x20, 32) != 0) ok = false;
            uint8_t *tmp = ok ? malloc(chunk_sz) : NULL;
            if (ok && !tmp) ok = false;
            for (uint32_t c = 0; ok && c < chunks; c++) {
                const uint64_t off = (uint64_t)c * chunk_sz;
                const size_t len = section->image.size - off < chunk_sz ? (size_t)(section->image.size - off) : chunk_sz;
                if (nsdRead(&section->image, off, tmp, len)) { ok = false; break; }
                Sha sha;
                uint8_t digest[32];
                shaInit(&sha);
                shaUpdate(&sha, tmp, len);
                shaFinal(&sha, digest);
                if (memcmp(digest, cbuf + 0x40 + (size_t)c * 32u, 32) != 0) ok = false;
            }
            free(tmp);
        }
        free(cbuf);
        if (!ok) {
            printf("%s BAD: chunk hash mismatch\n", f->name);
            bad++;
        }
    }
    if (!nsdIsClean(nsd)) {
        printf("BAD: the file has bytes that don't belong to it\n");
        bad++;
    }
    if (bad) fprintf(stderr, "nsdtool: %d damaged\n", bad);
    return bad != 0;
}

static int textRead(void *ctx, uint64_t offset, void *out, size_t n) {
    memcpy(out, (const char *)ctx + offset, n);
    return 0;
}

// Dump hashes.
static bool recordText(const Nsd *nsd, const NsdRecord *r, char **text) {
    const int rc = nsdRecordText(nsd, r, text);
    return !rc || (complain("the hash", nsdError(rc)), false);
}

static void recordLabel(const NsdRecord *r, char out[96]) {
    snprintf(out, 96, "%016llx v%u %s for %s", (unsigned long long)r->id, r->version, recordType(r->type), platform(r));
}

static int hash(const Nsd *nsd, bool list) {
    for (uint32_t i = 0; i < nsd->record_count; i++) {
        const NsdRecord *r = &nsd->records[i];
        char *text, hex[65], label[96];
        uint8_t sha256[32];
        if (!recordText(nsd, r, &text)) return 1;
        const NsdSource source = {textRead, text, strlen(text)};
        const int rc = nsdHash(&source, sha256);
        if (rc) return complain("the hash", nsdError(rc));
        hashText(sha256, hex);
        recordLabel(r, label);
        printf("%s  %s\n", hex, label);
        if (list) printf("%s\n", text);
        free(text);
    }
    return 0;
}

// Prints the lines of a that b doesn't have.
static void linesOnlyIn(const char *a, const char *b, char mark) {
    for (const char *end; (end = strchr(a, '\n')); a = end + 1) {
        const size_t n = (size_t)(end - a) + 1;
        bool there = false;
        for (const char *p = b; p && *p && !there; p = strchr(p, '\n') + 1) there = !strncmp(p, a, n);
        if (!there) printf("  %c %.*s", mark, (int)n, a);
    }
}

// Compares what both files have. Something that only one has isn't a difference.
static int compare(const Nsd *a, const Nsd *b) {
    uint32_t different = 0, both = 0;
    for (int side = 0; side < 2; side++) {
        const Nsd *mine = side ? b : a, *theirs = side ? a : b;
        for (uint32_t i = 0; i < mine->record_count; i++) {
            const NsdRecord *r = &mine->records[i], *other = NULL;
            for (uint32_t k = 0; k < theirs->record_count; k++) {
                const NsdRecord *o = &theirs->records[k];
                if (o->id == r->id && o->version == r->version && o->type == r->type && o->platform == r->platform) other = o;
            }
            char label[96], *x, *y;
            recordLabel(r, label);
            if (!other) printf("only in %s  %s\n", side ? "the second" : "the first ", label);
            if (!other || side) continue;
            if (!recordText(mine, r, &x) || !recordText(theirs, other, &y)) return 1;
            const bool same = !strcmp(x, y);
            printf("%s  %s\n", same ? "the same          " : "DIFFERENT         ", label);
            if (!same) {
                linesOnlyIn(x, y, '-');
                linesOnlyIn(y, x, '+');
            }
            both++;
            different += !same;
            free(x);
            free(y);
        }
    }
    if (!both) fprintf(stderr, "nsdtool: the files have nothing in common to compare\n");
    return different || !both;
}

typedef struct {
    const NsdSource *image;
    const char *where;
} Listing;

static int listFile(void *ctx, const char *path, uint64_t offset, uint64_t size) {
    const Listing *l = ctx;
    NsdSlice slice;
    const NsdSource source = nsdSlice(&slice, *l->image, offset, size);
    uint8_t sha256[32];
    char hex[65];
    const int rc = nsdHash(&source, sha256);
    if (rc) return rc;
    hashText(sha256, hex);
    printf("%s %s %llu %s\n", l->where, hex, (unsigned long long)size, path);
    return NSD_OK;
}

// Lists every file in the sections of one content, or of all of them.
static int listFiles(const Nsd *nsd, const char *only) {
    bool found = !only;
    for (uint32_t r = 0; r < nsd->record_count; r++) {
        for (int i = -1; i < (int)nsd->records[r].count; i++) {
            const NsdId *of = i < 0 ? &nsd->records[r].meta : &nsd->records[r].contents[i].id;
            const NsdEntry *e = nsdFind(nsd, of);
            char id[33], where[64];
            nsdIdText(of, id);
            if (!e || (only && strcmp(only, id))) continue;
            found = true;
            for (uint32_t s = 0; s < e->ncd.section_count; s++) {
                const NcdSection *section = &e->ncd.sections[s];
                snprintf(where, sizeof where, "%s %u", id, section->index);
                Listing l = {&section->image, where};
                int rc = section->kind == NsdKind_Pfs0 ? NSD_OK : nsdRomFsCheck(&section->image);
                if (!rc && section->kind != NsdKind_Pfs0) rc = nsdRomFsEach(&section->image, listFile, &l);
                NsdPfs0 pfs0 = {0};
                if (!rc && section->kind == NsdKind_Pfs0) rc = nsdPfs0Open(&section->image, &pfs0);
                for (uint32_t k = 0; !rc && k < pfs0.count; k++) rc = listFile(&l, pfs0.files[k].name, pfs0.files[k].offset, pfs0.files[k].size);
                nsdPfs0Free(&pfs0);
                if (rc) return complain(where, nsdError(rc));
            }
        }
    }
    return found ? 0 : complain(only, "isn't the ID of a content in this file");
}

static bool copyOut(const char *path, const NsdSource *source) {
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_BINARY, 0644);
    if (fd < 0) return complain(path, strerror(errno)), false;
    const size_t room = 4u << 20;
    uint8_t *buffer = malloc(room);
    bool ok = buffer != NULL;
    for (uint64_t at = 0; ok && at < source->size;) {
        const size_t n = source->size - at < room ? (size_t)(source->size - at) : room;
        ok = !nsdRead(source, at, buffer, n) && !fileWrite((void *)(intptr_t)fd, at, buffer, n);
        at += n;
    }
    free(buffer);
    if (close(fd)) ok = false;
    return ok || (complain(path, "couldn't be written"), false);
}

static int extract(const Nsd *nsd, const char *folder) {
    if (mkdir(folder, 0755)) return complain(folder, strerror(errno));
    for (uint32_t i = 0; i < nsd->count; i++) {
        const NsdEntry *e = &nsd->entries[i];
        char id[33], path[PATH], file[PATH + 64];
        nsdIdText(&e->id, id);
        snprintf(path, sizeof path, "%s/%s%s", folder, id, e->meta ? ".cnmt" : "");
        if (mkdir(path, 0755)) return complain(path, strerror(errno));
        NsdSlice slice;
        const NsdSource raw = nsdSlice(&slice, e->ncd.source, 0, e->ncd.raw_size < NSD_PREFIX_SIZE ? e->ncd.raw_size : NSD_PREFIX_SIZE);
        snprintf(file, sizeof file, "%s/raw.%llu.bin", path, (unsigned long long)e->ncd.raw_size);
        if (!copyOut(file, &raw)) return 1;
        snprintf(file, sizeof file, "%s/codeinfo.bin", path);
        const NsdSource info = {textRead, (void *)(uintptr_t)e->code_info, NSD_CODE_INFO_SIZE};
        if (e->has_code_info && !copyOut(file, &info)) return 1;
        for (uint32_t s = 0; s < e->ncd.section_count; s++) {
            const NcdSection *section = &e->ncd.sections[s];
            snprintf(file, sizeof file, "%s/%u.%s", path, section->index,
                     section->kind == NsdKind_Pfs0 ? "pfs0" : "romfs");
            if (!copyOut(file, &section->image)) return 1;
        }
    }
    return 0;
}

// legacy add-sig -----------------------------------------------------------------------------------------------------

// A signature file is this, and then a content ID and its code info for each program. nsd-sigs writes it.
#define SIGNATURES "NSDSIGS1"
#define SIGNATURE_SIZE (16 + NSD_CODE_INFO_SIZE)

static int addSignatures(const uint8_t *list, size_t count, const char *path) {
    Nsd nsd;
    NsdSource source;
    char problem[256];
    if (!openFile(path, &source)) return 1;
    if (nsdOpen(&nsd, source, problem)) {
        close((int)(intptr_t)source.ctx);
        return complain(path, problem);
    }
    const uint32_t all = nsd.pfs0.count, contents = nsd.count;
    uint32_t at = 0, total = 0;  // at counts contents, which keep their order, and total code infos
    const char **names = calloc(2 * (size_t)all, sizeof *names);
    uint32_t *from = calloc(all, sizeof *from);
    const uint8_t **infos = calloc(all, sizeof *infos);
    char(*texts)[48] = calloc(all, sizeof *texts);
    uint32_t added = 0, missing = 0;
    int rc = names && from && infos && texts ? NSD_OK : NSD_MEMORY;
    printf("%s\n", path);
    for (uint32_t i = 0; !rc && i < all; i++) {
        NsdId id;
        const char *name = nsd.pfs0.files[i].name;
        if (!strcmp(name + 32, ".codeinfo")) continue;
        names[at] = name;
        from[at++] = i;
        const NsdEntry *e = nsdIdParse(name, &id) ? nsdFind(&nsd, &id) : NULL;
        if (!e || e->meta || e->content->type != NsdContent_Program) continue;
        const NsdRecord *of = NULL;
        for (uint32_t r = 0; r < nsd.record_count; r++)
            for (uint32_t c = 0; !of && c < nsd.records[r].count; c++)
                if (!memcmp(&nsd.records[r].contents[c].id, &id, sizeof id)) of = &nsd.records[r];
        const uint8_t *info = NULL;
        for (size_t k = 0; !info && k < count; k++)
            if (!memcmp(list + k * SIGNATURE_SIZE, &id, sizeof id)) info = list + k * SIGNATURE_SIZE + 16;
        const char *what = "added";
        if (e->has_code_info) what = "already there", info = e->code_info;
        else if (!info) what = "not in the signature file", missing++;
        else if (nsdCodeInfoCheck(&e->ncd.sections[0].image, info)) what = "in the signature file, but damaged", info = NULL, missing++;
        else added++;
        if (info) snprintf(texts[total], sizeof *texts, "%.32s.codeinfo", name), infos[total++] = info;
        printf("  %s v%u, program %u: %s\n", recordType(of->type), of->version, e->content->id_offset, what);
    }
    char partial[PATH];
    snprintf(partial, sizeof partial, "%s.partial", path);
    bool finished = false;
    if (!rc && added) {
        for (uint32_t i = 0; i < total; i++) names[contents + i] = texts[i];
        const int fd = open(partial, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0644);
        NsdWriter w;
        rc = fd < 0 ? NSD_IO : nsdWriterOpen(&w, (NsdSink){fileWrite, (void *)(intptr_t)fd}, names, contents + total, NSD_DEFAULT_EXPONENT, NSD_DEFAULT_LEVEL, 1);
        if (!rc) {
            for (uint32_t i = 0; !rc && i < contents; i++) {
                NsdSlice slice;
                const NsdSource entry = nsdSlice(&slice, source, nsd.pfs0.files[from[i]].offset, nsd.pfs0.files[from[i]].size);
                rc = nsdWriterCopy(&w, &entry);
            }
            for (uint32_t i = 0; !rc && i < total; i++) rc = nsdWriterAddCodeInfo(&w, infos[i]);
            if (!rc) rc = nsdWriterClose(&w);
            nsdWriterFree(&w);
        }
        if (fd >= 0 && close(fd) && !rc) rc = NSD_IO;
        Nsd again;
        NsdSource made;
        if (!rc && openFile(partial, &made)) {
            finished = !nsdOpen(&again, made, problem);
            if (finished) nsdClose(&again);
            close((int)(intptr_t)made.ctx);
        }
    }
    nsdClose(&nsd);
    close((int)(intptr_t)source.ctx);
    if (finished) finished = !rename(partial, path);
    if (added && !finished) unlink(partial);
    free(names);
    free(from);
    free(infos);
    free(texts);
    if (rc || (added && !finished)) return complain(path, rc ? nsdError(rc) : "couldn't be replaced");
    return missing != 0;
}

static int addSig(const char *signatures, char **paths, int count) {
    NsdSource source;
    if (!openFile(signatures, &source)) return 1;
    const size_t head = strlen(SIGNATURES), size = (size_t)source.size;
    uint8_t *data = source.size < 64u << 20 ? malloc(size + 1) : NULL;
    if (!data || size < head || (size - head) % SIGNATURE_SIZE || nsdRead(&source, 0, data, size) || memcmp(data, SIGNATURES, head))
        return complain(signatures, "isn't a signature file from nsd-sigs");
    close((int)(intptr_t)source.ctx);
    int bad = 0;
    for (int i = 0; i < count; i++) bad |= addSignatures(data + head, (size - head) / SIGNATURE_SIZE, paths[i]);
    free(data);
    return bad;
}

static int help(FILE *to) {
    fputs("usage: nsdtool <command> ...\n"
          "\n"
          "  info <file.nsd>                 List the base, updates and add-ons, and what each one holds\n"
          "  files <file.nsd> [content ID]   List every file in it, or in one content, with SHA-256 and size\n"
          "  verify <file.nsd>               Check that nothing in it is damaged\n"
          "  hash <file.nsd> [-v]            Print its dump hashes, which match for everyone with the same version\n"
          "  compare <file.nsd> <file.nsd>   Show where two dumps of a game differ\n"
          "  extract <file.nsd> <folder>     Unpack it into a new folder\n"
          "  pack <folder> <file.nsd>        Make an NSD from an unpacked folder\n"
          "\n"
          "  legacy add-sig <signatures.bin> <file.nsd>...\n"
          "                                  Add code signatures from nsd-sigs to dumps made before 1.1.0\n"
          "\n"
          "Options for hash:\n"
          "  -v           Also print the text each hash is made from\n"
          "\n"
          "Options for pack:\n"
          "  -w                    Store updates whole, not as patches over what they update\n"
          "  -l <level>            zstd level, 0 to 22 (default 3; 0 = uncompressed store-only)\n"
          "  -b <n>                Compress in blocks of 2^n bytes, 14 to 20 (default 18, which is 256 KiB)\n"
          "  -t <count>            Threads to use (default: one per core)\n"
          "  --store               Store blocks uncompressed (same as -l 0, 100%% v1-compatible)\n"
          "  --min-savings <pct>   Skip compressing blocks that shrink by less than <pct>%% (0-99)\n"
          "  --codec <name>        Block codec: zstd (default v1), lz4 (v3), or hybrid (v3)\n"
          "  --preset <name>       Preset: default, switch2 (-b 16 --min-savings 8 --manifest), store\n"
          "  --manifest            Write optional nsd.manifest fast-scan entry\n"
          "  --chash               Write optional <cid>_s<idx>.chash 1 MiB chunk SHA-256 sidecars\n"
          "  --file-order <path>   Reorder RomFS data layout using file paths listed in <path>\n"
          "\n"
          "Without options, packing the same contents always gives the same file, byte for byte.\n"
          "SPEC.md describes how an unpacked folder is laid out.\n", to);
    return to == stdout ? 0 : 2;
}

static int misused(const char *what, const char *why) {
    if (what) fprintf(stderr, "nsdtool: %s %s\n", what, why);
    fputs("Run nsdtool --help to see how to use it.\n", stderr);
    return 2;
}

static bool number(const char *text, int least, int most, int *out) {
    char *end;
    const long n = strtol(text, &end, 10);
    *out = (int)n;
    return end != text && !*end && n >= least && n <= most;
}

int main(int argc, char **argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif
    int exponent = NSD_DEFAULT_EXPONENT, level = NSD_DEFAULT_LEVEL, threads = processors();
    int min_savings = 0;
    uint8_t codec = NSD_NCZBLOCK_TYPE_ZSTD;
    bool patches = true, list = false, write_manifest = false, write_chash = false;
    const char *file_order_path = NULL;
    enum {
        OPT_STORE = 256,
        OPT_MIN_SAVINGS,
        OPT_CODEC,
        OPT_PRESET,
        OPT_MANIFEST,
        OPT_CHASH,
        OPT_FILE_ORDER,
    };
    static const struct option names[] = {
        {"help", no_argument, NULL, 'h'},
        {"store", no_argument, NULL, OPT_STORE},
        {"min-savings", required_argument, NULL, OPT_MIN_SAVINGS},
        {"codec", required_argument, NULL, OPT_CODEC},
        {"preset", required_argument, NULL, OPT_PRESET},
        {"manifest", no_argument, NULL, OPT_MANIFEST},
        {"chash", no_argument, NULL, OPT_CHASH},
        {"file-order", required_argument, NULL, OPT_FILE_ORDER},
        {0},
    };
    for (int c; (c = getopt_long(argc, argv, "hl:b:t:wv", names, NULL)) != -1;) {
        if (c == 'h') return help(stdout);
        else if (c == 'l' && !number(optarg, 0, 22, &level)) return misused("-l", "takes a level from 0 to 22");
        else if (c == 'b' && !number(optarg, NSD_MIN_EXPONENT, NSD_MAX_EXPONENT, &exponent)) return misused("-b", "takes a number from 14 to 20");
        else if (c == 't' && !number(optarg, 1, 1024, &threads)) return misused("-t", "takes a number of threads");
        else if (c == 'w') patches = false;
        else if (c == 'v') list = true;
        else if (c == OPT_STORE) level = 0;
        else if (c == OPT_MIN_SAVINGS && !number(optarg, 0, 99, &min_savings)) return misused("--min-savings", "takes a percent from 0 to 99");
        else if (c == OPT_CODEC) {
            if (!strcmp(optarg, "zstd")) codec = NSD_NCZBLOCK_TYPE_ZSTD;
            else if (!strcmp(optarg, "lz4")) codec = NSD_NCZBLOCK_TYPE_LZ4;
            else if (!strcmp(optarg, "hybrid")) codec = NSD_NCZBLOCK_TYPE_HYBRID;
            else return misused("--codec", "takes zstd, lz4, or hybrid");
        } else if (c == OPT_PRESET) {
            if (!strcmp(optarg, "default")) {
                exponent = NSD_DEFAULT_EXPONENT;
                level = NSD_DEFAULT_LEVEL;
                min_savings = 0;
                codec = NSD_NCZBLOCK_TYPE_ZSTD;
            } else if (!strcmp(optarg, "switch2")) {
                exponent = 16;
                level = NSD_DEFAULT_LEVEL;
                min_savings = 8;
                write_manifest = true;
            } else if (!strcmp(optarg, "store")) {
                exponent = 16;
                level = 0;
                min_savings = 0;
                write_manifest = true;
            } else {
                return misused("--preset", "takes default, switch2, or store");
            }
        } else if (c == OPT_MANIFEST) write_manifest = true;
        else if (c == OPT_CHASH) write_chash = true;
        else if (c == OPT_FILE_ORDER) file_order_path = optarg;
        else if (c == '?') return misused(NULL, NULL);  // getopt has said what is wrong
    }
    argc -= optind;
    argv += optind;
    if (!argc) return help(stderr);
    if (!strcmp(argv[0], "help")) return help(stdout);
    if (argc == 3 && !strcmp(argv[0], "pack")) {
        const PackOpts opts = {
            .exponent = (unsigned)exponent,
            .level = level,
            .threads = threads,
            .patches = patches,
            .codec = codec,
            .min_savings = (unsigned)min_savings,
            .write_manifest = write_manifest,
            .write_chash = write_chash,
            .file_order_path = file_order_path,
        };
        return pack(argv[1], argv[2], &opts);
    }
    if (!strcmp(argv[0], "legacy")) {
        if (argc < 4 || strcmp(argv[1], "add-sig")) return misused("legacy", "takes add-sig, a signature file and one or more NSDs");
        return addSig(argv[2], argv + 3, argc - 3);
    }
    const char *verb = argv[0], *only = NULL;
    if (argc == 3 && !strcmp(verb, "files")) only = argv[--argc];
    const bool one = !strcmp(verb, "info") || !strcmp(verb, "verify") || !strcmp(verb, "hash") || !strcmp(verb, "files");
    if (!one && strcmp(verb, "extract") && strcmp(verb, "compare") && strcmp(verb, "pack")) return misused(verb, "isn't a command");
    if (argc != (one ? 2 : 3)) return misused(verb, one ? "takes one NSD" : "takes two paths");
    Nsd nsd[2];
    const int files = !strcmp(verb, "compare") ? 2 : 1;
    for (int i = 0; i < files; i++) {
        NsdSource source;
        char problem[256];
        if (!openFile(argv[1 + i], &source)) return 1;
        if (nsdOpen(&nsd[i], source, problem)) return complain(argv[1 + i], problem);
    }
    const int rc = files == 2                ? compare(&nsd[0], &nsd[1])
                   : !strcmp(verb, "info")   ? info(nsd)
                   : !strcmp(verb, "verify") ? verify(nsd)
                   : !strcmp(verb, "hash")   ? hash(nsd, list)
                   : !strcmp(verb, "files")  ? listFiles(nsd, only)
                                             : extract(nsd, argv[2]);
    for (int i = 0; i < files; i++) nsdClose(&nsd[i]);
    return rc;
}
