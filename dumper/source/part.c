// SPDX-License-Identifier: MIT
#include "part.h"

#include <stdlib.h>
#include <string.h>

static bool named(const NsdFile *file, const NsdId *id, const char *ending) {
    char text[33];
    nsdIdText(id, text);
    return !strncmp(file->name, text, 32) && !strcmp(file->name + 32, ending);
}

static int check(Part *p, const NsdId *id, uint64_t raw_size, const uint8_t prefix[NSD_PREFIX_SIZE]) {
    if (p->pfs0.count < 1 || p->pfs0.count > 2 || !named(&p->pfs0.files[0], id, ".ncd")) return NSD_DAMAGED;
    p->entry = nsdSlice(&p->slice, p->file, p->pfs0.files[0].offset, p->pfs0.files[0].size);
    int rc = ncdOpen(&p->ncd, p->entry);
    if (rc) return rc;
    uint8_t *own = malloc(NSD_PREFIX_SIZE);
    rc = own ? ncdReadPrefix(&p->ncd, own) : NSD_MEMORY;
    if (!rc && (p->ncd.raw_size != raw_size || memcmp(own, prefix, raw_size < NSD_PREFIX_SIZE ? (size_t)raw_size : NSD_PREFIX_SIZE))) rc = NSD_DAMAGED;
    free(own);
    if (rc) return rc;

    const NcdSection *code = &p->ncd.sections[0];
    if (!p->ncd.section_count || code->index) return NSD_DAMAGED;
    if (code->kind != NsdKind_Pfs0) return p->ncd.section_count == 1 && p->pfs0.count == 1 ? NSD_OK : NSD_DAMAGED;  // not a program
    NsdPfs0 files;
    if ((rc = nsdPfs0Open(&code->image, &files))) return rc;
    rc = NSD_DAMAGED;
    for (uint32_t i = 0; i < files.count; i++)
        if (!strcmp(files.files[i].name, "main") && files.files[i].size >= 0x60)
            rc = nsdRead(&code->image, files.files[i].offset + 0x40, p->build, sizeof p->build);
    nsdPfs0Free(&files);
    if (rc || p->pfs0.count == 1) return rc;

    const NsdFile *info = &p->pfs0.files[1];
    if (!named(info, id, ".codeinfo") || info->size != NSD_CODE_INFO_SIZE) return NSD_DAMAGED;
    if ((rc = nsdRead(&p->file, info->offset, p->code_info, NSD_CODE_INFO_SIZE))) return rc;
    p->has_code_info = true;
    return nsdCodeInfoCheck(&code->image, p->code_info);
}

int partOpen(Part *p, NsdSource file, const NsdId *id, uint64_t raw_size, const uint8_t prefix[NSD_PREFIX_SIZE]) {
    memset(p, 0, sizeof *p);
    p->file = file;
    int rc = nsdPfs0Open(&p->file, &p->pfs0);
    if (rc) return rc;
    rc = check(p, id, raw_size, prefix);
    if (rc) partClose(p);
    return rc;
}

void partClose(Part *p) {
    if (p->ncd.state) ncdClose(&p->ncd);
    nsdPfs0Free(&p->pfs0);
    memset(p, 0, sizeof *p);
}
