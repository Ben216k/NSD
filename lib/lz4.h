// SPDX-License-Identifier: MIT
// Self-contained standard LZ4 raw block compressor and bounds-checked decompressor.
#pragma once

#include <stddef.h>
#include <stdint.h>

// Upper bound on compressed block size for an input of `src_size` bytes.
size_t nsdLz4CompressBound(size_t src_size);

// Compresses `src_size` bytes from `src` into `dst` (capacity `dst_cap`).
// Returns compressed byte count, or 0 if compression failed or exceeded `dst_cap`.
size_t nsdLz4Compress(const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_cap);

// Decompresses a raw LZ4 block of `src_size` bytes into `dst` (capacity `dst_cap`).
// Returns decompressed byte count, or -1 on malformed input or output overflow.
int64_t nsdLz4DecompressSafe(const uint8_t *src, size_t src_size, uint8_t *dst, size_t dst_cap);
