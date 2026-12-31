// SPDX-License-Identifier: MIT
// Part 1 of Super Mario Party Jamboree's dump: Jamboree TV's program, which can only be read while it runs. The file is a PFS0 with the
// program's entry exactly as an NSD holds it, and its code info if it has one.
#pragma once

#include "../../lib/nsd.h"

typedef struct {
    NsdSource file;
    NsdPfs0 pfs0;
    NsdSlice slice;
    NsdSource entry;  // to give nsdWriterCopy
    Ncd ncd;
    uint8_t build[32];  // its main module's build ID
    bool has_code_info;
    uint8_t code_info[NSD_CODE_INFO_SIZE];
} Part;

// Checks that it is this content's: its size and its first raw bytes are the console's. A Part must not move while it is open.
int partOpen(Part *p, NsdSource file, const NsdId *id, uint64_t raw_size, const uint8_t prefix[NSD_PREFIX_SIZE]);
void partClose(Part *p);
