// DesktopLUT - dwm_hook_lut_bin.h
// The staged 3D LUT the host hands DwmHook.dll: "<left>_<top>[_hdr].dlut" in the hook's luts\ folder. The host parses
// the user's file (LoadLUT) and writes its floats as they are, so the DLL reads them back with one fread: no float
// formatting on the host, no text parse inside dwm.exe, and the values are the host's bit for bit.
//
//   offset 0   8 bytes   magic "DLUTBIN1" (no terminator)
//   offset 8   uint32    lutSize N, 2..128
//   offset 12  uint32    reserved, 0
//   offset 16  N^3 x 4 IEEE-754 float32 (little-endian), RGBA, R fastest, then G, then B: LoadLUT's layout, the
//              DLL's rawLut and the D3D11 3D texture's. Every RGB value is finite, every alpha exactly 1.0f.
//
// The file is exactly 16 + N^3 * 16 bytes; anything else is refused. A file that does not start with the magic is a
// text .cube (the DLL's older input), still read by the DLL's text parser.
//
// Header-only, no allocation, no destructors: the DLL includes it (shared/dwm_hook_paths.h has the same rules).

#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define DLUT_BIN_MAGIC        "DLUTBIN1"
#define DLUT_BIN_MAGIC_BYTES  8
#define DLUT_BIN_MIN_SIZE     2u
#define DLUT_BIN_MAX_SIZE     128u
#define DLUT_BIN_EXT_W        L".dlut"
#define DLUT_BIN_EXT_A        ".dlut"

struct DlutBinHeader {
    char     magic[DLUT_BIN_MAGIC_BYTES];
    uint32_t lutSize;
    uint32_t reserved;
};
static_assert(sizeof(DlutBinHeader) == 16, "DlutBinHeader is the on-disk header: 16 bytes");
static_assert(sizeof(float) == 4, "the payload is IEEE-754 float32");

// True when the first DLUT_BIN_MAGIC_BYTES bytes at p are the magic.
inline bool DlutBinHasMagic(const void* p) {
    return memcmp(p, DLUT_BIN_MAGIC, DLUT_BIN_MAGIC_BYTES) == 0;
}

// Payload bytes for an N^3 LUT; 0 when N is outside 2..128 (no overflow: 128^3 * 16 = 32 MiB).
inline size_t DlutBinPayloadBytes(uint32_t lutSize) {
    if (lutSize < DLUT_BIN_MIN_SIZE || lutSize > DLUT_BIN_MAX_SIZE) return 0;
    return (size_t)lutSize * lutSize * lutSize * 4u * sizeof(float);
}

// The whole file's size for an N^3 LUT; 0 when N is outside 2..128.
inline size_t DlutBinFileBytes(uint32_t lutSize) {
    const size_t payload = DlutBinPayloadBytes(lutSize);
    return payload ? sizeof(DlutBinHeader) + payload : 0;
}

inline void DlutBinInitHeader(DlutBinHeader* h, uint32_t lutSize) {
    memcpy(h->magic, DLUT_BIN_MAGIC, DLUT_BIN_MAGIC_BYTES);
    h->lutSize = lutSize;
    h->reserved = 0;
}

// Magic, size range and the reserved word (a later format takes a new magic, never a reserved value).
inline bool DlutBinHeaderValid(const DlutBinHeader* h) {
    return DlutBinHasMagic(h->magic) && h->reserved == 0 && DlutBinPayloadBytes(h->lutSize) != 0;
}
