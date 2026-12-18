// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The LZ4 entry points HelixScreen calls. LZ4 (BSD-2-Clause, v1.10) is the copy
// LVGL bundles and builds with LV_USE_LZ4_INTERNAL (lib/lvgl/src/libs/lz4);
// declaring the functions here keeps callers from pinning that private path.
// They keep their C linkage.
extern "C" {
int LZ4_compressBound(int inputSize);
int LZ4_sizeofState(void);
int LZ4_compress_fast_extState(void* state, const char* src, char* dst, int srcSize,
                               int dstCapacity, int acceleration);
int LZ4_decompress_safe(const char* src, char* dst, int compressedSize, int dstCapacity);
}
