// SPDX-License-Identifier: MIT
// Standard LZ4 raw block codec (no framing), zero external dependencies.
#include "lz4.h"

#include <string.h>

#define HASH_LOG  14
#define HASH_SIZE (1u << HASH_LOG)
#define MINMATCH  4
#define MFLIMIT   12
#define LASTLIT   5

static inline uint32_t rd32u(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static inline uint32_t hash4(uint32_t v) {
    return (v * 2654435761u) >> (32 - HASH_LOG);
}

size_t nsdLz4CompressBound(size_t src_size) {
    return src_size + src_size / 255u + 16u;
}

static uint8_t *emitLen(uint8_t *op, uint8_t *oend, size_t len) {
    while (len >= 255u) {
        if (op >= oend) return NULL;
        *op++ = 255u;
        len -= 255u;
    }
    if (op >= oend) return NULL;
    *op++ = (uint8_t)len;
    return op;
}

size_t nsdLz4Compress(const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_cap) {
    if (!src_size) return 0;
    if (dst_cap == 0) return 0;

    uint32_t table[HASH_SIZE];
    memset(table, 0, sizeof table);

    const uint8_t *ip = src;
    const uint8_t *anchor = src;
    const uint8_t *const iend = src + src_size;
    const uint8_t *const mflimit = src_size > MFLIMIT ? iend - MFLIMIT : src;
    const uint8_t *const matchlimit = src_size > LASTLIT ? iend - LASTLIT : src;

    uint8_t *op = dst;
    uint8_t *const oend = dst + dst_cap;

    if (src_size >= MFLIMIT + 1) {
        table[hash4(rd32u(ip))] = 0;
        ip++;

        while (ip < mflimit) {
            const uint32_t h = hash4(rd32u(ip));
            const uint32_t pos = (uint32_t)(ip - src);
            const uint32_t ref_pos = table[h];
            table[h] = pos;

            const uint8_t *ref = src + ref_pos;
            const size_t dist = (size_t)(pos - ref_pos);
            if (dist == 0 || dist > 0xFFFFu || rd32u(ref) != rd32u(ip)) {
                ip++;
                continue;
            }

            // Found a match of at least 4 bytes.
            const size_t lit_len = (size_t)(ip - anchor);
            if (op >= oend) return 0;
            uint8_t *const token = op++;

            if (lit_len >= 15u) {
                *token = 0xF0u;
                op = emitLen(op, oend, lit_len - 15u);
                if (!op) return 0;
            } else {
                *token = (uint8_t)(lit_len << 4);
            }

            if ((size_t)(oend - op) < lit_len + 2u) return 0;
            memcpy(op, anchor, lit_len);
            op += lit_len;

            // Emit 16-bit little-endian offset.
            *op++ = (uint8_t)(dist & 0xFFu);
            *op++ = (uint8_t)((dist >> 8) & 0xFFu);

            // Extend match.
            ip += MINMATCH;
            ref += MINMATCH;
            const uint8_t *const mstart = ip;
            while (ip < matchlimit && *ip == *ref) {
                ip++;
                ref++;
            }
            const size_t match_extra = (size_t)(ip - mstart);
            if (match_extra >= 15u) {
                *token |= 0x0Fu;
                op = emitLen(op, oend, match_extra - 15u);
                if (!op) return 0;
            } else {
                *token |= (uint8_t)match_extra;
            }

            anchor = ip;
            if (ip < mflimit) {
                table[hash4(rd32u(ip - 2))] = (uint32_t)((ip - 2) - src);
            }
        }
    }

    // Emit final literals sequence.
    const size_t last_lit = (size_t)(iend - anchor);
    if (op >= oend) return 0;
    if (last_lit >= 15u) {
        *op++ = 0xF0u;
        op = emitLen(op, oend, last_lit - 15u);
        if (!op) return 0;
    } else {
        *op++ = (uint8_t)(last_lit << 4);
    }
    if ((size_t)(oend - op) < last_lit) return 0;
    memcpy(op, anchor, last_lit);
    op += last_lit;

    return (size_t)(op - dst);
}

int64_t nsdLz4DecompressSafe(const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_cap) {
    const uint8_t *ip = src;
    const uint8_t *const iend = src + src_size;
    uint8_t *op = dst;
    uint8_t *const oend = dst + dst_cap;

    if (!src_size) return dst_cap == 0 ? 0 : -1;

    while (ip < iend) {
        const uint8_t token = *ip++;
        size_t lit_len = (size_t)(token >> 4);
        if (lit_len == 15u) {
            uint8_t s;
            do {
                if (ip >= iend) return -1;
                s = *ip++;
                lit_len += s;
            } while (s == 255u);
        }

        if (lit_len > (size_t)(iend - ip) || lit_len > (size_t)(oend - op)) return -1;
        if (lit_len) {
            memcpy(op, ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }
        if (ip >= iend) break;

        if ((size_t)(iend - ip) < 2u) return -1;
        const size_t offset = (size_t)ip[0] | ((size_t)ip[1] << 8);
        ip += 2;
        if (offset == 0 || offset > (size_t)(op - dst)) return -1;

        size_t match_len = (size_t)(token & 0x0Fu) + MINMATCH;
        if ((token & 0x0Fu) == 15u) {
            uint8_t s;
            do {
                if (ip >= iend) return -1;
                s = *ip++;
                match_len += s;
            } while (s == 255u);
        }
        if (match_len > (size_t)(oend - op)) return -1;

        const uint8_t *match = op - offset;
        if (offset >= match_len) {
            memcpy(op, match, match_len);
            op += match_len;
        } else {
            for (size_t i = 0; i < match_len; i++) op[i] = match[i];
            op += match_len;
        }
    }

    return (int64_t)(op - dst);
}
