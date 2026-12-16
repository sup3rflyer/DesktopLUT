// DesktopLUT - shared/dwm_hook_dxbc.h
// Pure C++ DXBC container checksum (modified MD5) and surgical LIBF chunk splicer for
// per-surface SDR 2.2 gamma in HDR (replacing dwmcore's BoostSDRLuminance lib_4_0 chunk
// inside its 115-function DXBC shader library while keeping all other 114 functions intact).
//
// Standalone: zero D3DCompiler or CRT-locale dependencies. Compiled into DwmHook.dll and tests.
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace dwm_dxbc {

inline uint32_t ReadU32LE(const uint8_t* p) {
    uint32_t v = 0;
    memcpy(&v, p, 4);
    return v;
}

inline void WriteU32LE(uint8_t* p, uint32_t v) {
    memcpy(p, &v, 4);
}

inline uint32_t RotL32(uint32_t x, uint32_t c) {
    return (x << c) | (x >> (32u - c));
}

inline void Md5ProcessBlock(uint32_t state[4], const uint8_t block[64]) {
    static const uint32_t kShift[64] = {
        7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
        5, 9,14,20, 5, 9,14,20, 5, 9,14,20, 5, 9,14,20,
        4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
        6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21
    };
    static const uint32_t kSin[64] = {
        0xd76aa478u,0xe8c7b756u,0x242070dbu,0xc1bdceeeu,0xf57c0fafu,0x4787c62au,0xa8304613u,0xfd469501u,
        0x698098d8u,0x8b44f7afu,0xffff5bb1u,0x895cd7beu,0x6b901122u,0xfd987193u,0xa679438eu,0x49b40821u,
        0xf61e2562u,0xc040b340u,0x265e5a51u,0xe9b6c7aau,0xd62f105du,0x02441453u,0xd8a1e681u,0xe7d3fbc8u,
        0x21e1cde6u,0xc33707d6u,0xf4d50d87u,0x455a14edu,0xa9e3e905u,0xfcefa3f8u,0x676f02d9u,0x8d2a4c8au,
        0xfffa3942u,0x8771f681u,0x6d9d6122u,0xfde5380cu,0xa4beea44u,0x4bdecfa9u,0xf6bb4b60u,0xbebfbc70u,
        0x289b7ec6u,0xeaa127fau,0xd4ef3085u,0x04881d05u,0xd9d4d039u,0xe6db99e5u,0x1fa27cf8u,0xc4ac5665u,
        0xf4292244u,0x432aff97u,0xab9423a7u,0xfc93a039u,0x655b59c3u,0x8f0ccc92u,0xffeff47du,0x85845dd1u,
        0x6fa87e4fu,0xfe2ce6e0u,0xa3014314u,0x4e0811a1u,0xf7537e82u,0xbd3af235u,0x2ad7d2bbu,0xeb86d391u
    };
    uint32_t M[16];
    for (int i = 0; i < 16; i++) M[i] = ReadU32LE(block + i * 4);
    uint32_t A = state[0], B = state[1], C = state[2], D = state[3];
    for (uint32_t i = 0; i < 64u; i++) {
        uint32_t F = 0, g = 0;
        if (i < 16u) { F = (B & C) | ((~B) & D); g = i; }
        else if (i < 32u) { F = (D & B) | ((~D) & C); g = (5u * i + 1u) & 15u; }
        else if (i < 48u) { F = B ^ C ^ D; g = (3u * i + 5u) & 15u; }
        else { F = C ^ (B | (~D)); g = (7u * i) & 15u; }
        F = F + A + kSin[i] + M[g];
        A = D; D = C; C = B;
        B = B + RotL32(F, kShift[i]);
    }
    state[0] += A; state[1] += B; state[2] += C; state[3] += D;
}

// Compute the exact DirectX DXBC modified-MD5 checksum over blob[20 .. size).
// Verified bit-exact across all rem < 56 and rem >= 56 cases against Windows 11 dwmcore.dll.
inline bool ComputeDxbcChecksum(const uint8_t* blob, size_t size, uint8_t outHash[16]) {
    // Reject null output, undersized containers, and sizes whose 32-bit bitLen = (size - 20) * 8 would wrap.
    if (!blob || !outHash || size < 32u || size > (0x1FFFFFFFu + 20u) || memcmp(blob, "DXBC", 4) != 0) return false;
    const uint8_t* body = blob + 20;
    const size_t n = size - 20u;
    const uint32_t bitLen = (uint32_t)(n * 8u);
    const uint32_t endTag = (uint32_t)((n << 1) | 1u);
    uint32_t state[4] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u };

    size_t pos = 0;
    while (pos + 64u <= n) {
        Md5ProcessBlock(state, body + pos);
        pos += 64u;
    }
    const size_t rem = n - pos;
    if (rem >= 56u) {
        uint8_t b1[64] = {};
        if (rem > 0u) memcpy(b1, body + pos, rem);
        b1[rem] = 0x80u;
        Md5ProcessBlock(state, b1);
        uint8_t b2[64] = {};
        WriteU32LE(b2 + 0, bitLen);
        WriteU32LE(b2 + 60, endTag);
        Md5ProcessBlock(state, b2);
    } else {
        uint8_t b1[64] = {};
        WriteU32LE(b1 + 0, bitLen);
        if (rem > 0u) memcpy(b1 + 4, body + pos, rem);
        b1[4u + rem] = 0x80u;
        WriteU32LE(b1 + 60, endTag);
        Md5ProcessBlock(state, b1);
    }
    for (int i = 0; i < 4; i++) WriteU32LE(outHash + i * 4, state[i]);
    return true;
}

// Check if a NUL-terminated exact string `needle` appears in `buf[0..len)` at a NUL boundary or offset
// (used to validate RDEF cbuffer name & LFS0 function name without matching substrings like "UnBoostSDRLuminance").
inline bool ContainsExactCString(const uint8_t* buf, size_t len, const char* needle) {
    const size_t nlen = strlen(needle);
    if (nlen == 0u || nlen + 1u > len) return false;
    for (size_t i = 0; i + nlen < len; i++) {
        if (buf[i] == (uint8_t)needle[0] &&
            memcmp(buf + i, needle, nlen) == 0 &&
            buf[i + nlen] == 0u) {
            // Ensure preceding byte (if within string table) is NUL or non-identifier so "UnBoostSDRLuminance" never matches.
            if (i == 0u) return true;
            const uint8_t prev = buf[i - 1u];
            const bool prevIsIdent = (prev >= 'A' && prev <= 'Z') || (prev >= 'a' && prev <= 'z') ||
                                     (prev >= '0' && prev <= '9') || prev == '_';
            if (!prevIsIdent) return true;
        }
    }
    return false;
}

// Verify a NUL-terminated exact string at `strOff` inside `buf[0..len)` without overflow.
inline bool MatchCStringAt(const uint8_t* buf, size_t len, size_t strOff, const char* expected) {
    if (!buf || !expected || strOff >= len) return false;
    const size_t elen = strlen(expected);
    if (elen >= len - strOff) return false;
    return memcmp(buf + strOff, expected, elen) == 0 && buf[strOff + elen] == 0u;
}

// Verify an RDEF chunk binds `expectedCBuffer` as a D3D_SIT_CBUFFER (type 0) at `expectedBindPoint`
// (if >= 0) and declares `expectedVarName` at `expectedVarOff` with size `expectedVarSize` (if non-null).
inline bool RdefMatchesCBufferAbi(const uint8_t* cdata, size_t csz,
                                  const char* expectedCBuffer, int expectedBindPoint,
                                  const char* expectedVarName, uint32_t expectedVarOff, uint32_t expectedVarSize) {
    if (!expectedCBuffer) return true;
    if (!cdata || csz < 28u) return false;
    const size_t cbCnt = ReadU32LE(cdata + 0u);
    const size_t cbOff = ReadU32LE(cdata + 4u);
    const size_t rbCnt = ReadU32LE(cdata + 8u);
    const size_t rbOff = ReadU32LE(cdata + 12u);
    if (rbCnt == 0u || rbCnt > 256u || cbCnt > 256u) return false;
    if (rbOff < 28u || rbOff > csz || rbCnt * 32u > csz - rbOff) return false;

    bool rbMatched = false;
    for (size_t i = 0; i < rbCnt; i++) {
        const size_t bo = rbOff + i * 32u;
        const size_t nameOff = ReadU32LE(cdata + bo + 0u);
        const uint32_t rtype = ReadU32LE(cdata + bo + 4u);   // 0 = D3D_SIT_CBUFFER
        const uint32_t bindPt = ReadU32LE(cdata + bo + 20u);
        if (rtype == 0u &&
            (expectedBindPoint < 0 || bindPt == (uint32_t)expectedBindPoint) &&
            MatchCStringAt(cdata, csz, nameOff, expectedCBuffer)) {
            rbMatched = true;
            break;
        }
    }
    if (!rbMatched) return false;
    if (!expectedVarName) return true;

    if (cbCnt == 0u || cbOff < 28u || cbOff > csz || cbCnt * 24u > csz - cbOff) return false;
    for (size_t i = 0; i < cbCnt; i++) {
        const size_t co = cbOff + i * 24u;
        const size_t nameOff = ReadU32LE(cdata + co + 0u);
        const size_t varCnt  = ReadU32LE(cdata + co + 4u);
        const size_t varOff  = ReadU32LE(cdata + co + 8u);
        if (!MatchCStringAt(cdata, csz, nameOff, expectedCBuffer)) continue;
        if (varCnt == 0u || varCnt > 256u || varOff < 28u || varOff > csz || varCnt * 40u > csz - varOff)
            return false;
        for (size_t v = 0; v < varCnt; v++) {
            const size_t vo = varOff + v * 40u;
            const size_t vNameOff = ReadU32LE(cdata + vo + 0u);
            const uint32_t vStart = ReadU32LE(cdata + vo + 4u);
            const uint32_t vSize  = ReadU32LE(cdata + vo + 8u);
            if (vStart == expectedVarOff && vSize == expectedVarSize &&
                MatchCStringAt(cdata, csz, vNameOff, expectedVarName)) {
                return true;
            }
        }
    }
    return false;
}

// Inspect an inner LIBF DXBC container and return true iff:
//   - it is a well-formed DXBC container (overflow-safe size_t bounds, no chunk-directory overlap)
//   - it has an LFS0 chunk exporting exact NUL-terminated `exportName` with exact ABI:
//     count == 2 (return value + 1 input), both float4 (D3D_SVT_FLOAT=3, D3D_SVC_VECTOR=1, 1x4, OUT=2 / IN=1)
//   - it has an RDEF chunk binding `expectedCBuffer` at `expectedBindPoint` with `expectedVarName` at offset 0 (4 B)
//   - it has an SHDR/SHEX chunk (lib_4_0), and when `rejectAon9` is true, no Aon9 (FL9) chunk.
inline bool InnerLibfMatchesTarget(const uint8_t* dxbc, size_t size,
                                   const char* exportName, const char* expectedCBuffer,
                                   bool rejectAon9,
                                   int expectedBindPoint = 2,
                                   const char* expectedVarName = "SDRBoost",
                                   uint32_t expectedVarOff = 0u,
                                   uint32_t expectedVarSize = 4u) {
    if (!dxbc || !exportName || size < 32u || memcmp(dxbc, "DXBC", 4) != 0) return false;
    const size_t totalSz = ReadU32LE(dxbc + 24u);
    const size_t nChunks = ReadU32LE(dxbc + 28u);
    if (totalSz < 32u || totalSz > size || nChunks == 0u || nChunks > 32u) return false;
    const size_t minChunkOff = 32u + nChunks * 4u;
    if (minChunkOff > totalSz) return false;

    bool hasLfs0Match = false;
    bool hasRdefMatch = false;
    bool hasShdr = false;
    for (size_t i = 0; i < nChunks; i++) {
        const size_t off = ReadU32LE(dxbc + 32u + i * 4u);
        if (off < minChunkOff || off > totalSz - 8u) return false;
        const size_t csz = ReadU32LE(dxbc + off + 4u);
        if (csz > totalSz - off - 8u) return false;
        const uint8_t* tag = dxbc + off;
        const uint8_t* cdata = dxbc + off + 8u;
        if (memcmp(tag, "Aon9", 4) == 0 && rejectAon9) return false;
        if (memcmp(tag, "SHDR", 4) == 0 || memcmp(tag, "SHEX", 4) == 0) hasShdr = true;
        if (memcmp(tag, "LFS0", 4) == 0) {
            // LFS0 layout: [0]=paramCount, [4]=tableOffset; each entry is 48 bytes:
            //   +0 NameOffset, +8 VarType (3=FLOAT), +12 VarClass (1=VECTOR), +16 Rows (1), +20 Cols (4), +28 Flags (2=OUT, 1=IN).
            if (csz >= 8u) {
                const size_t count  = ReadU32LE(cdata + 0u);
                const size_t tblOff = ReadU32LE(cdata + 4u);
                if (count == 2u && tblOff >= 8u && tblOff <= csz && count * 48u <= csz - tblOff) {
                    const size_t e0 = tblOff;
                    const size_t e1 = tblOff + 48u;
                    const size_t nameOff = ReadU32LE(cdata + e0 + 0u);
                    const bool retOk = (ReadU32LE(cdata + e0 + 8u)  == 3u &&   // D3D_SVT_FLOAT
                                        ReadU32LE(cdata + e0 + 12u) == 1u &&   // D3D_SVC_VECTOR
                                        ReadU32LE(cdata + e0 + 16u) == 1u &&   // 1 row
                                        ReadU32LE(cdata + e0 + 20u) == 4u &&   // 4 cols (float4)
                                        ReadU32LE(cdata + e0 + 28u) == 2u);    // D3D_PF_OUT
                    const bool argOk = (ReadU32LE(cdata + e1 + 8u)  == 3u &&   // D3D_SVT_FLOAT
                                        ReadU32LE(cdata + e1 + 12u) == 1u &&   // D3D_SVC_VECTOR
                                        ReadU32LE(cdata + e1 + 16u) == 1u &&   // 1 row
                                        ReadU32LE(cdata + e1 + 20u) == 4u &&   // 4 cols (float4)
                                        ReadU32LE(cdata + e1 + 28u) == 1u);    // D3D_PF_IN
                    if (retOk && argOk && MatchCStringAt(cdata, csz, nameOff, exportName)) {
                        hasLfs0Match = true;
                    }
                }
            }
        }
        if (memcmp(tag, "RDEF", 4) == 0) {
            if (RdefMatchesCBufferAbi(cdata, csz, expectedCBuffer, expectedBindPoint,
                                      expectedVarName, expectedVarOff, expectedVarSize)) {
                hasRdefMatch = true;
            }
        }
    }
    return hasLfs0Match && hasRdefMatch && hasShdr;
}

// Find the chunk index of the target LIBF inside an outer DXBC library container.
// Returns the chunk index (>= 0) iff exactly one LIBF chunk matches (and the container has a LIBH chunk),
// or -1 if not found / malformed / ambiguous.
inline int FindTargetLibfChunkIndex(const uint8_t* outer, size_t outerSize,
                                    const char* exportName, const char* expectedCBuffer,
                                    bool rejectAon9) {
    if (!outer || !exportName || outerSize < 36u || outerSize > (16u << 20)) return -1;
    if (memcmp(outer, "DXBC", 4) != 0) return -1;
    const size_t totalSz = ReadU32LE(outer + 24u);
    const size_t nChunks = ReadU32LE(outer + 28u);
    if (totalSz < 36u || totalSz > outerSize || nChunks < 2u || nChunks > 512u) return -1;
    const size_t minChunkOff = 32u + nChunks * 4u;
    if (minChunkOff > totalSz) return -1;

    bool hasLibh = false;
    int matchedIdx = -1;
    for (size_t i = 0; i < nChunks; i++) {
        const size_t off = ReadU32LE(outer + 32u + i * 4u);
        if (off < minChunkOff || off > totalSz - 8u) return -1;
        const size_t csz = ReadU32LE(outer + off + 4u);
        if (csz > totalSz - off - 8u) return -1;
        const uint8_t* tag = outer + off;
        if (memcmp(tag, "LIBH", 4) == 0) {
            hasLibh = true;
        } else if (memcmp(tag, "LIBF", 4) == 0) {
            if (InnerLibfMatchesTarget(outer + off + 8u, csz, exportName, expectedCBuffer, rejectAon9)) {
                if (matchedIdx >= 0) return -1;  // ambiguous
                matchedIdx = (int)i;
            }
        }
    }
    return hasLibh ? matchedIdx : -1;
}

// Compute the exact output byte size for splicing chunk `targetChunkIdx` with `replSize` bytes,
// and write the complete spliced DXBC container (with updated chunk offsets, totalSize, and DXBC MD5 checksum)
// into `dst` (caller-allocated, capacity >= `outSize`).
// Call with `dst == nullptr` first to query `outSize`.
inline bool SpliceLibfChunkIntoBuffer(const uint8_t* outer, size_t outerSize,
                                      int targetChunkIdx,
                                      const uint8_t* replLibf, size_t replSize,
                                      uint8_t* dst, size_t dstCap, size_t* outSize) {
    if (!outer || !replLibf || !outSize) return false;
    // Replacement LIBF must be a valid 4-byte-aligned DXBC container so subsequent chunk offsets stay DWORD-aligned.
    if (replSize < 36u || (replSize & 3u) != 0u || replSize > (16u << 20)) return false;
    if (memcmp(replLibf, "DXBC", 4) != 0) return false;
    if (outerSize < 36u || outerSize > (16u << 20) || memcmp(outer, "DXBC", 4) != 0) return false;
    const size_t totalSz = ReadU32LE(outer + 24u);
    const size_t nChunks = ReadU32LE(outer + 28u);
    if (totalSz < 36u || totalSz > outerSize || nChunks < 2u || nChunks > 512u) return false;
    if (targetChunkIdx < 0 || (size_t)targetChunkIdx >= nChunks) return false;
    const size_t headerBytes = 32u + nChunks * 4u;
    if (headerBytes > totalSz) return false;

    size_t needed = headerBytes;
    for (size_t i = 0; i < nChunks; i++) {
        const size_t off = ReadU32LE(outer + 32u + i * 4u);
        if (off < headerBytes || off > totalSz - 8u) return false;
        const size_t csz = ReadU32LE(outer + off + 4u);
        if (csz > totalSz - off - 8u) return false;
        const size_t useSz = ((int)i == targetChunkIdx) ? replSize : csz;
        if (useSz > (16u << 20) || needed > 0x7FFFFFFFu - (8u + useSz)) return false;
        needed += 8u + useSz;
    }
    *outSize = needed;
    if (!dst) return true;
    if (dstCap < needed) return false;

    memcpy(dst, "DXBC", 4);
    memset(dst + 4, 0, 16);
    WriteU32LE(dst + 20, ReadU32LE(outer + 20));   // version (1)
    WriteU32LE(dst + 24, (uint32_t)needed);
    WriteU32LE(dst + 28, (uint32_t)nChunks);

    size_t cursor = headerBytes;
    for (size_t i = 0; i < nChunks; i++) {
        const size_t origOff = ReadU32LE(outer + 32u + i * 4u);
        const uint32_t origSz = ReadU32LE(outer + origOff + 4u);
        WriteU32LE(dst + 32u + i * 4u, (uint32_t)cursor);
        memcpy(dst + cursor, outer + origOff, 4);  // chunk tag ("LIBF" / "LIBH" / etc.)
        if ((int)i == targetChunkIdx) {
            WriteU32LE(dst + cursor + 4u, (uint32_t)replSize);
            memcpy(dst + cursor + 8u, replLibf, replSize);
            cursor += 8u + replSize;
        } else {
            WriteU32LE(dst + cursor + 4u, origSz);
            if (origSz > 0u) memcpy(dst + cursor + 8u, outer + origOff + 8u, origSz);
            cursor += 8u + origSz;
        }
    }
    if (cursor != needed) return false;
    uint8_t hash[16] = {};
    if (!ComputeDxbcChecksum(dst, needed, hash)) return false;
    memcpy(dst + 4, hash, 16);
    return true;
}

// =================================================================================================
// SM4/SM5 Linked Pixel Shader (SHDR/SHEX) Surgical Rewriter for BoostSDRLuminance -> Gamma 2.2
// =================================================================================================
// dwmcore.dll links BoostSDRLuminance (lib_4_0) into per-permutation ps_4_0/ps_5_0 pixel shaders
// via D3DLinker and passes the final linked DXBC to ID3D11Device::CreatePixelShader. The rewriter
// below matches Microsoft's exact 15-instruction inlined BoostSDRLuminance block inside any
// SM4/SM5 pixel shader and replaces each occurrence with the relocated straight-line body from
// our precompiled Gamma 2.2 LIBF template (g_boostSdrGamma22LibfBytecode), rebuilding the full
// DXBC container and recomputing its modified-MD5 checksum with zero heap allocations.

static constexpr uint32_t kBoostSdrMaxMatches = 16u;
static constexpr size_t   kBoostSdrMaxPsBytes = (4u << 20);
static constexpr uint32_t kBoostSdrMaxTemps   = 4096u;

// Known exact IEEE-754 float32 bit patterns in Microsoft's BoostSDRLuminance block.
static constexpr uint32_t kMsBoostBitsZero     = 0x00000000u;  //  0.0f
static constexpr uint32_t kMsBoostBitsQuarter  = 0x3E800000u;  //  0.25f
static constexpr uint32_t kMsBoostBitsHalf     = 0x3F000000u;  //  0.50f
static constexpr uint32_t kMsBoostBitsNeg15787 = 0xBFCA12D7u;  // -1.5787f
static constexpr uint32_t kMsBoostBitsPos00256 = 0x3CD1B717u;  //  0.0256f
static constexpr uint32_t kMsBoostBitsNeg01020 = 0xBDD0E560u;  // -0.1020f
static constexpr uint32_t kMsBoostBitsPos08339 = 0x3F557A78u;  //  0.8339f
static constexpr uint32_t kMsBoostBitsOne      = 0x3F800000u;  //  1.0f

struct DxbcContainerInfo {
    size_t totalSize   = 0;
    size_t numChunks   = 0;
    size_t headerBytes = 0;
};

// Validate a DXBC container header and every chunk directory entry using overflow-safe size_t bounds.
inline bool ParseDxbcContainer(const uint8_t* dxbc, size_t len,
                               size_t maxBytes, size_t maxChunks,
                               DxbcContainerInfo* out) {
    if (!dxbc || !out || len < 32u || len > maxBytes) return false;
    if (memcmp(dxbc, "DXBC", 4) != 0) return false;
    const size_t totalSz = ReadU32LE(dxbc + 24u);
    const size_t nChunks = ReadU32LE(dxbc + 28u);
    if (totalSz < 32u || totalSz > len || nChunks == 0u || nChunks > maxChunks) return false;
    const size_t headerBytes = 32u + nChunks * 4u;
    if (headerBytes > totalSz) return false;

    for (size_t i = 0; i < nChunks; i++) {
        const size_t off = ReadU32LE(dxbc + 32u + i * 4u);
        if (off < headerBytes || off > totalSz - 8u) return false;
        const size_t csz = ReadU32LE(dxbc + off + 4u);
        if (csz > totalSz - off - 8u) return false;
    }

    out->totalSize   = totalSz;
    out->numChunks   = nChunks;
    out->headerBytes = headerBytes;
    return true;
}

namespace detail {

struct ShaderChunkView {
    size_t   chunkIdx    = 0;
    size_t   chunkOff    = 0;   // offset of chunk header ("SHDR"/"SHEX") within container
    size_t   dataOff     = 0;   // chunkOff + 8
    size_t   chunkSize   = 0;   // payload byte size
    uint32_t version     = 0;
    uint32_t totalDwords = 0;
};

inline bool FindUniqueShaderChunk(const uint8_t* dxbc, size_t len,
                                  size_t maxBytes, bool requirePixelShader,
                                  DxbcContainerInfo* outContainer,
                                  ShaderChunkView* outShader) {
    if (!outContainer || !outShader) return false;
    if (!ParseDxbcContainer(dxbc, len, maxBytes, 512u, outContainer)) return false;

    bool found = false;
    ShaderChunkView view{};
    for (size_t i = 0; i < outContainer->numChunks; i++) {
        const size_t off = ReadU32LE(dxbc + 32u + i * 4u);
        const uint8_t* tag = dxbc + off;
        if (memcmp(tag, "SHDR", 4) != 0 && memcmp(tag, "SHEX", 4) != 0) continue;
        if (found) return false;  // ambiguous duplicate shader chunk
        const size_t csz = ReadU32LE(dxbc + off + 4u);
        if (csz < 8u || (csz & 3u) != 0u) return false;
        const uint8_t* cdata = dxbc + off + 8u;
        const uint32_t ver = ReadU32LE(cdata + 0u);
        const uint32_t totalDw = ReadU32LE(cdata + 4u);
        if ((size_t)totalDw != csz / 4u) return false;

        const uint32_t progType = ver >> 16;
        const uint32_t majorVer = (ver >> 4) & 0xFu;
        if (majorVer != 4u && majorVer != 5u) return false;
        if (requirePixelShader) {
            if (progType != 0u) return false;       // 0 = Pixel Shader
        } else {
            if (progType != 0xFFF0u) return false;  // 0xFFF0 = lib_4_0 / lib_5_0 function
        }

        view.chunkIdx    = i;
        view.chunkOff    = off;
        view.dataOff     = off + 8u;
        view.chunkSize   = csz;
        view.version     = ver;
        view.totalDwords = totalDw;
        found = true;
    }
    if (!found) return false;
    *outShader = view;
    return true;
}

struct Sm4Operand {
    uint32_t offset      = 0;     // DWORD offset relative to instruction start
    uint32_t dwordCount  = 0;     // DWORDs consumed by this operand
    uint32_t token       = 0;     // primary operand token
    uint32_t extModifier = 0;     // 0=none, 1=NEG, 2=ABS, 3=ABSNEG (valid when !hasOtherExt)
    bool     hasExt      = false;
    bool     hasOtherExt = false;
    uint8_t  numComp     = 0;     // 0, 1 (1-comp), 2 (4-comp), 3 (N)
    uint8_t  selMode     = 0;     // 0=MASK, 1=SWIZZLE, 2=SELECT_1
    uint8_t  mask        = 0;     // 4-bit write mask
    uint8_t  swizzle     = 0;     // 8-bit 4x2 swizzle
    uint8_t  select1     = 0;     // 2-bit component select
    uint8_t  type        = 0;     // D3D10_SB_OPERAND_TYPE
    uint8_t  indexDim    = 0;     // 0..3
    uint32_t index[2]    = {};    // immediate 32-bit indices for dim 1 or 2
    uint32_t imm[4]      = {};    // immediate 32-bit literals for type==4
};

inline uint32_t ReadShdrDword(const uint8_t* shdrData, uint32_t idx) {
    return ReadU32LE(shdrData + (size_t)idx * 4u);
}

// Parse one non-relative SM4/SM5 operand inside an instruction at `instStart + relPos`.
// Rejects relative indexing, 64-bit immediates, 3D indexing, and any out-of-bounds read.
inline bool ParseSm4Operand(const uint8_t* shdrData, uint32_t instStart, uint32_t instLen,
                            uint32_t relPos, Sm4Operand* out) {
    if (!out || relPos >= instLen) return false;
    Sm4Operand op{};
    const uint32_t tok = ReadShdrDword(shdrData, instStart + relPos);
    op.offset   = relPos;
    op.token    = tok;
    op.numComp  = (uint8_t)(tok & 0x3u);
    op.selMode  = (uint8_t)((tok >> 2) & 0x3u);
    op.mask     = (uint8_t)((tok >> 4) & 0xFu);
    op.swizzle  = (uint8_t)((tok >> 4) & 0xFFu);
    op.select1  = (uint8_t)((tok >> 4) & 0x3u);
    op.type     = (uint8_t)((tok >> 12) & 0xFFu);
    op.indexDim = (uint8_t)((tok >> 20) & 0x3u);

    uint32_t cur = relPos + 1u;
    if ((tok & 0x80000000u) != 0u) {
        op.hasExt = true;
        uint32_t extCount = 0u;
        bool moreExt = true;
        while (moreExt) {
            if (cur >= instLen || extCount >= 4u) return false;
            const uint32_t extTok = ReadShdrDword(shdrData, instStart + cur++);
            extCount++;
            moreExt = (extTok & 0x80000000u) != 0u;
            const uint32_t extType = extTok & 0x3Fu;
            const uint32_t mod = (extTok >> 6) & 0xFFu;
            if (extCount == 1u && !moreExt && extType == 1u &&
                (extTok & 0xFFFFC000u) == 0u && mod <= 3u) {
                op.extModifier = mod;
            } else {
                op.hasOtherExt = true;
            }
        }
    }

    if (op.type == 4u) {  // D3D10_SB_OPERAND_TYPE_IMMEDIATE32
        if (op.indexDim != 0u || op.hasExt) return false;
        if (op.numComp == 1u) {
            if (cur + 1u > instLen) return false;
            op.imm[0] = ReadShdrDword(shdrData, instStart + cur++);
        } else if (op.numComp == 2u) {
            if (cur + 4u > instLen) return false;
            for (uint32_t k = 0; k < 4u; k++)
                op.imm[k] = ReadShdrDword(shdrData, instStart + cur++);
        } else {
            return false;
        }
    } else if (op.type == 5u) {  // IMMEDIATE64 unsupported
        return false;
    } else {
        if (op.indexDim > 2u) return false;
        for (uint32_t d = 0; d < op.indexDim; d++) {
            const uint32_t rep = (tok >> (22u + d * 3u)) & 0x7u;
            if (rep != 0u) return false;  // require IMMEDIATE32 index (no relative indexing)
            if (cur >= instLen) return false;
            op.index[d] = ReadShdrDword(shdrData, instStart + cur++);
        }
    }

    op.dwordCount = cur - relPos;
    *out = op;
    return true;
}

// Parse a straight-line non-extended instruction with exact `expectedOp`, `expectedControls`
// (bits [23:11] of opcode token, e.g. 0x2000 for _sat), and exact `expectedNumOps` operands.
inline bool ParseFixedInst(const uint8_t* shdrData, uint32_t totalDwords, uint32_t pos,
                           uint32_t expectedOp, uint32_t expectedControls, uint32_t expectedNumOps,
                           Sm4Operand outOps[4], uint32_t* outNextPos) {
    if (pos >= totalDwords || expectedNumOps > 4u) return false;
    const uint32_t tok = ReadShdrDword(shdrData, pos);
    const uint32_t op = tok & 0x7FFu;
    if (op == 0x35u || op != expectedOp) return false;  // 0x35 = D3D10_SB_OPCODE_CUSTOMDATA
    if ((tok & 0x80FFF800u) != expectedControls) return false;
    const uint32_t ilen = (tok >> 24) & 0x7Fu;
    if (ilen < 1u || ilen > totalDwords - pos) return false;

    uint32_t cur = 1u;
    for (uint32_t i = 0; i < expectedNumOps; i++) {
        if (!ParseSm4Operand(shdrData, pos, ilen, cur, &outOps[i])) return false;
        cur += outOps[i].dwordCount;
    }
    if (cur != ilen) return false;
    *outNextPos = pos + ilen;
    return true;
}

inline bool IsTempDstMask(const Sm4Operand& op, uint32_t reg, uint8_t mask) {
    return !op.hasExt && op.type == 0u && op.indexDim == 1u &&
           op.numComp == 2u && op.selMode == 0u && op.mask == mask &&
           ((op.token >> 8) & 0xFu) == 0u && op.index[0] == reg;
}

inline bool IsTempSrcSelect1(const Sm4Operand& op, uint32_t reg, uint8_t comp, bool expectNeg) {
    if (op.type != 0u || op.indexDim != 1u || op.numComp != 2u || op.selMode != 2u ||
        op.select1 != comp || ((op.token >> 6) & 0x3Fu) != 0u || op.index[0] != reg) {
        return false;
    }
    if (expectNeg) return op.hasExt && !op.hasOtherExt && op.extModifier == 1u;
    return !op.hasExt;
}

inline bool IsTempSrcSwizzle(const Sm4Operand& op, uint32_t reg, uint8_t activeMask,
                             uint8_t sx, uint8_t sy, uint8_t sz, uint8_t sw) {
    if (op.hasExt || op.type != 0u || op.indexDim != 1u || op.numComp != 2u ||
        op.selMode != 1u || op.index[0] != reg) {
        return false;
    }
    if ((activeMask & 1u) != 0u && ((op.swizzle >> 0) & 3u) != sx) return false;
    if ((activeMask & 2u) != 0u && ((op.swizzle >> 2) & 3u) != sy) return false;
    if ((activeMask & 4u) != 0u && ((op.swizzle >> 4) & 3u) != sz) return false;
    if ((activeMask & 8u) != 0u && ((op.swizzle >> 6) & 3u) != sw) return false;
    return true;
}

inline bool IsImmScalar(const Sm4Operand& op, uint32_t bits) {
    return !op.hasExt && op.type == 4u && op.indexDim == 0u && op.numComp == 1u && op.imm[0] == bits;
}

inline bool IsImmVec4(const Sm4Operand& op, uint32_t b0, uint32_t b1, uint32_t b2, uint32_t b3) {
    return !op.hasExt && op.type == 4u && op.indexDim == 0u && op.numComp == 2u &&
           op.imm[0] == b0 && op.imm[1] == b1 && op.imm[2] == b2 && op.imm[3] == b3;
}

inline bool ExpectedSrcIndexDim(uint8_t type, uint8_t* outDim) {
    switch (type) {
    case 0u:  // TEMP
    case 1u:  // INPUT
    case 9u:  // IMMEDIATE_CONSTANT_BUFFER
        *outDim = 1u;
        return true;
    case 3u:  // INDEXABLE_TEMP
    case 8u:  // CONSTANT_BUFFER
        *outDim = 2u;
        return true;
    default:
        return false;
    }
}

inline bool IsValidInWOperand(const Sm4Operand& op) {
    if (op.dwordCount == 0u || op.dwordCount > 6u) return false;
    if (op.type == 4u) {  // IMMEDIATE32 scalar (required for 1-component dst mask .w)
        return !op.hasExt && op.indexDim == 0u && op.numComp == 1u;
    }
    uint8_t expDim = 0u;
    if (!ExpectedSrcIndexDim(op.type, &expDim)) return false;
    if (op.indexDim != expDim || op.numComp != 2u || op.hasOtherExt) return false;
    if (op.selMode == 2u) return ((op.token >> 6) & 0x3Fu) == 0u;  // SELECT_1
    if (op.selMode == 1u) return true;                             // SWIZZLE
    return false;
}

inline bool IsValidInRgbOperand(const Sm4Operand& op, uint32_t rA, uint32_t rB) {
    if (op.dwordCount == 0u || op.dwordCount > 6u) return false;
    if (op.type == 4u) {  // IMMEDIATE32 4-vec (required for 3-component dst mask .xyz)
        return !op.hasExt && op.indexDim == 0u && op.numComp == 2u;
    }
    uint8_t expDim = 0u;
    if (!ExpectedSrcIndexDim(op.type, &expDim)) return false;
    if (op.indexDim != expDim || op.numComp != 2u || op.selMode != 1u || op.hasOtherExt) return false;
    // Guard against reading lanes already clobbered by [00] mov_sat rA.w or [01] lt rB.x before [02] div.
    const uint8_t l0 = (uint8_t)((op.swizzle >> 0) & 3u);
    const uint8_t l1 = (uint8_t)((op.swizzle >> 2) & 3u);
    const uint8_t l2 = (uint8_t)((op.swizzle >> 4) & 3u);
    if (op.type == 0u && op.index[0] == rA && (l0 == 3u || l1 == 3u || l2 == 3u)) return false;
    if (op.type == 0u && op.index[0] == rB && (l0 == 0u || l1 == 0u || l2 == 0u)) return false;
    return true;
}

// Straight-line ALU opcode -> exact operand count (0 if not an allowed straight-line template ALU opcode).
// Verified against d3dcompiler_47.dll (D3D10_SB_OPCODE_TYPE).
inline uint32_t StraightLineAluOperandCount(uint32_t op) {
    switch (op) {
    // 2 operands: dst, src0
    case 0x19u:  // EXP
    case 0x1Au:  // FRC
    case 0x2Fu:  // LOG
    case 0x36u:  // MOV
    case 0x40u:  // ROUND_NE
    case 0x41u:  // ROUND_NI
    case 0x42u:  // ROUND_PI
    case 0x43u:  // ROUND_Z
    case 0x44u:  // RSQ
    case 0x4Bu:  // SQRT
        return 2u;
    // 3 operands: dst, src0, src1
    case 0x00u:  // ADD
    case 0x01u:  // AND
    case 0x0Eu:  // DIV
    case 0x0Fu:  // DP2
    case 0x10u:  // DP3
    case 0x11u:  // DP4
    case 0x18u:  // EQ
    case 0x1Du:  // GE
    case 0x31u:  // LT
    case 0x33u:  // MIN
    case 0x34u:  // MAX
    case 0x38u:  // MUL
    case 0x39u:  // NE
    case 0x3Cu:  // OR
    case 0x57u:  // XOR
        return 3u;
    // 4 operands: dst, src0, src1, src2
    case 0x32u:  // MAD
    case 0x37u:  // MOVC
        return 4u;
    default:
        return 0u;
    }
}

struct BoostSdrTemplateInfo {
    const uint8_t* shdrData      = nullptr;
    uint32_t       totalDwords   = 0;
    uint32_t       tmplTemps     = 0;
    uint32_t       bodyStartDw   = 0;
    uint32_t       bodyEndDw     = 0;  // exclusive (points to final RET)
    uint32_t       bodyDwords    = 0;
    uint32_t       bodyInstCount = 0;
};

// Extract and strictly validate the straight-line body + DCL_TEMPS from our replacement LIBF DXBC.
// Rejects CUSTOMDATA, control flow, unexpected operand types, relative indexing, or missing RET.
inline bool ExtractBoostSdrTemplate(const uint8_t* replLibfDxbc, size_t replLibfSize,
                                    BoostSdrTemplateInfo* out) {
    if (!replLibfDxbc || !out) return false;
    DxbcContainerInfo cont{};
    ShaderChunkView shdr{};
    if (!FindUniqueShaderChunk(replLibfDxbc, replLibfSize, (1u << 20), false, &cont, &shdr))
        return false;

    const uint8_t* sd = replLibfDxbc + shdr.dataOff;
    const uint32_t totalDw = shdr.totalDwords;
    uint32_t pos = 2u;
    uint32_t dclTempsCount = 0u;
    uint32_t tmplTemps = 0u;

    // 1. Declaration preamble
    while (pos < totalDw) {
        const uint32_t tok = ReadShdrDword(sd, pos);
        const uint32_t op = tok & 0x7FFu;
        if (op == 0x35u) return false;  // reject CUSTOMDATA (0x35) in template
        if ((tok & 0x80000000u) != 0u) return false;
        const uint32_t ilen = (tok >> 24) & 0x7Fu;
        if (ilen == 0u || ilen > totalDw - pos) return false;

        if (op == 0x59u || op == 0x5Fu || op == 0x65u || op == 0x6Au) {
            // dcl_constantbuffer / dcl_input / dcl_output / dcl_globalFlags
            pos += ilen;
        } else if (op == 0x68u) {  // DCL_TEMPS
            if (ilen != 2u || (tok & 0x80FFF800u) != 0u) return false;
            tmplTemps = ReadShdrDword(sd, pos + 1u);
            dclTempsCount++;
            pos += 2u;
        } else {
            break;
        }
    }
    if (dclTempsCount != 1u || tmplTemps == 0u || tmplTemps > 64u) return false;

    // 2. Straight-line ALU body ending with final RET
    const uint32_t bodyStart = pos;
    uint32_t instCount = 0u;
    bool sawRet = false;
    while (pos < totalDw) {
        const uint32_t tok = ReadShdrDword(sd, pos);
        const uint32_t op = tok & 0x7FFu;
        if (op == 0x35u) return false;  // reject CUSTOMDATA (0x35)
        if ((tok & 0x80000000u) != 0u) return false;
        const uint32_t ilen = (tok >> 24) & 0x7Fu;
        if (ilen == 0u || ilen > totalDw - pos) return false;

        if (op == 0x3Eu) {  // RET
            if (ilen != 1u || (tok & 0x80FFF800u) != 0u) return false;
            if (pos + 1u != totalDw) return false;  // RET must be the final instruction
            sawRet = true;
            break;
        }

        const uint32_t numOps = StraightLineAluOperandCount(op);
        if (numOps == 0u) return false;
        // Only allow plain or _sat (bit 13) control bits on template ALU instructions.
        if ((tok & 0x80FFD800u) != 0u) return false;

        uint32_t cur = 1u;
        for (uint32_t k = 0; k < numOps; k++) {
            Sm4Operand operand{};
            if (!ParseSm4Operand(sd, pos, ilen, cur, &operand)) return false;
            if (operand.hasOtherExt) return false;
            switch (operand.type) {
            case 0u:  // TEMP r0..r(tmplTemps-1)
                if (operand.indexDim != 1u || operand.index[0] >= tmplTemps) return false;
                if (k == 0u && operand.hasExt) return false;
                break;
            case 1u:  // INPUT v0 (source only)
                if (k == 0u || operand.indexDim != 1u || operand.index[0] != 0u) return false;
                break;
            case 2u:  // OUTPUT o0 (dest only)
                if (k != 0u || operand.hasExt || operand.indexDim != 1u || operand.index[0] != 0u)
                    return false;
                break;
            case 4u:  // IMMEDIATE32 (source only)
                if (k == 0u || operand.hasExt || operand.indexDim != 0u ||
                    (operand.numComp != 1u && operand.numComp != 2u))
                    return false;
                break;
            case 8u:  // CONSTANT_BUFFER cb2[0].xxxx (source only)
                if (k == 0u || operand.hasExt || operand.indexDim != 2u ||
                    operand.index[0] != 2u || operand.index[1] != 0u ||
                    operand.numComp != 2u || operand.selMode != 1u || operand.swizzle != 0x00u)
                    return false;
                break;
            default:
                return false;  // reject any unexpected operand type
            }
            cur += operand.dwordCount;
        }
        if (cur != ilen) return false;
        pos += ilen;
        instCount++;
    }

    if (!sawRet || instCount == 0u || pos <= bodyStart) return false;
    out->shdrData      = sd;
    out->totalDwords   = totalDw;
    out->tmplTemps     = tmplTemps;
    out->bodyStartDw   = bodyStart;
    out->bodyEndDw     = pos;
    out->bodyDwords    = pos - bodyStart;
    out->bodyInstCount = instCount;
    return true;
}

// Number of leading destination operands for SM4/SM5 opcodes accepted by post-block liveness
// analysis (-1 = unsupported / control-flow loop / call -> fail closed while any lane is live).
// Verified against d3dcompiler_47.dll and dwmcore.dll's 115-function shader library. IMUL / UMUL (high, low) and
// UDIV (quotient, remainder) name TWO destinations, either of which may be `null`: counted as one, the second would
// pass for a source and the lanes the sources are read at would come from the wrong write mask.
inline int LivenessOpcodeDestCount(uint32_t op) {
    if (StraightLineAluOperandCount(op) > 0u) return 1;
    switch (op) {
    // 0 destinations (side-effect / forward control flow)
    case 0x0Du:  // DISCARD
    case 0x12u:  // ELSE
    case 0x15u:  // ENDIF
    case 0x1Fu:  // IF
    case 0x3Au:  // NOP
    case 0x3Eu:  // RET
        return 0;
    // 1 destination (integer ALU, conversions, derivatives, texture sampling/loads)
    case 0x0Bu:  // DERIV_RTX
    case 0x0Cu:  // DERIV_RTY
    case 0x1Bu:  // FTOI
    case 0x1Cu:  // FTOU
    case 0x1Eu:  // IADD
    case 0x20u:  // IEQ
    case 0x21u:  // IGE
    case 0x22u:  // ILT
    case 0x24u:  // IMAX
    case 0x25u:  // IMIN
    case 0x27u:  // INE
    case 0x28u:  // INEG
    case 0x29u:  // ISHL
    case 0x2Au:  // ISHR
    case 0x2Bu:  // ITOF
    case 0x2Du:  // LD
    case 0x3Bu:  // NOT
    case 0x45u:  // SAMPLE
    case 0x46u:  // SAMPLE_C
    case 0x47u:  // SAMPLE_C_LZ
    case 0x48u:  // SAMPLE_L
    case 0x49u:  // SAMPLE_D
    case 0x4Au:  // SAMPLE_B
    case 0x4Fu:  // ULT
    case 0x50u:  // UGE
    case 0x53u:  // UMAX
    case 0x54u:  // UMIN
    case 0x55u:  // USHR
    case 0x56u:  // UTOF
    case 0x7Au:  // DERIV_RTX_COARSE
    case 0x7Bu:  // DERIV_RTX_FINE
    case 0x7Cu:  // DERIV_RTY_COARSE
    case 0x7Du:  // DERIV_RTY_FINE
        return 1;
    // 2 destinations
    case 0x26u:  // IMUL (dstHI, dstLO)
    case 0x4Eu:  // UDIV (dstQUOT, dstREM)
    case 0x51u:  // UMUL (dstHI, dstLO)
        return 2;
    default:
        return -1;
    }
}

// The lanes a two-destination integer op reads its sources at: every lane either destination writes. A `null`
// destination (operand type 13) writes none; any other shape than a 4-component write mask counts as all four.
inline uint8_t TwoDestSourceLaneMask(const Sm4Operand& d0, const Sm4Operand& d1) {
    const Sm4Operand* const dst[2] = { &d0, &d1 };
    uint8_t lanes = 0u;
    for (const Sm4Operand* d : dst) {
        if (d->type == 13u) continue;  // D3D10_SB_OPERAND_TYPE_NULL
        if (d->numComp != 2u || d->selMode != 0u) return 0xFu;
        lanes |= d->mask;
    }
    return lanes != 0u ? lanes : (uint8_t)0xFu;
}

// Conservative post-block liveness check (M4): verify that every lane of `rA` (`unwrittenA`) and
// `rB` (`unwrittenB`) whose original write was removed by replacing the 15-instruction block is
// dead after `startPos` (never read by any subsequent instruction before being unconditionally
// overwritten at branchDepth == 0, or before reaching `ret`). Fails closed on any loop/call/
// unknown opcode or parse failure while any unwritten lane is still live.
inline bool AreTempLanesDeadAfterBlock(const uint8_t* shdrData, uint32_t totalDwords,
                                       uint32_t startPos, uint32_t rA, uint32_t rB,
                                       uint8_t unwrittenA, uint8_t unwrittenB) {
    uint8_t liveA = unwrittenA;
    uint8_t liveB = unwrittenB;
    if ((liveA | liveB) == 0u) return true;

    uint32_t branchDepth = 0u;
    uint32_t pos = startPos;
    while (pos < totalDwords) {
        const uint32_t tok = ReadShdrDword(shdrData, pos);
        const uint32_t op = tok & 0x7FFu;
        if (op == 0x35u) {  // D3D10_SB_OPCODE_CUSTOMDATA
            if (pos + 1u >= totalDwords) return false;
            const uint32_t clen = ReadShdrDword(shdrData, pos + 1u);
            if (clen < 2u || clen > totalDwords - pos) return false;
            pos += clen;
            continue;
        }
        const uint32_t ilen = (tok >> 24) & 0x7Fu;
        if (ilen == 0u || ilen > totalDwords - pos) return false;
        if (op == 0x3Eu) {  // RET
            if (branchDepth == 0u) return true;
            pos += ilen;
            continue;
        }

        const int numDests = LivenessOpcodeDestCount(op);
        if (numDests < 0) return false;

        // Skip 0..3 extended opcode tokens (e.g. sample(aoffimmi) or resource dim ext).
        uint32_t cur = 1u;
        uint32_t extTok = tok;
        uint32_t extCnt = 0u;
        while ((extTok & 0x80000000u) != 0u) {
            if (cur >= ilen || extCnt >= 4u) return false;
            extTok = ReadShdrDword(shdrData, pos + cur++);
            extCnt++;
        }

        Sm4Operand ops[8];
        uint32_t numOps = 0u;
        while (cur < ilen) {
            if (numOps >= 8u) return false;
            if (!ParseSm4Operand(shdrData, pos, ilen, cur, &ops[numOps])) return false;
            cur += ops[numOps].dwordCount;
            numOps++;
        }
        if ((int)numOps < numDests) return false;

        // Active source channel mask: DP2/3/4 use xy/xyz/xyzw; texture ops read all coord lanes
        // conservatively (0xF); vector ALU ops read the lanes selected by dst's 4-bit write mask (of both
        // destinations for IMUL / UMUL / UDIV).
        uint8_t srcLaneMask = 0xFu;
        if (op == 0x0Fu) srcLaneMask = 0x3u;       // DP2
        else if (op == 0x10u) srcLaneMask = 0x7u;  // DP3
        else if (op == 0x11u) srcLaneMask = 0xFu;  // DP4
        else if (op == 0x2Du || (op >= 0x45u && op <= 0x4Au)) srcLaneMask = 0xFu;  // LD / SAMPLE*
        else if (numDests == 2) srcLaneMask = TwoDestSourceLaneMask(ops[0], ops[1]);
        else if (numDests == 1 && ops[0].numComp == 2u && ops[0].selMode == 0u) srcLaneMask = ops[0].mask;

        // 1. Check all source operands for reads of any still-live unwritten lane of rA or rB.
        for (uint32_t k = (uint32_t)numDests; k < numOps; k++) {
            const Sm4Operand& s = ops[k];
            if (s.type != 0u || s.indexDim != 1u) continue;
            const uint32_t reg = s.index[0];
            if (reg != rA && reg != rB) continue;
            uint8_t readMask = 0u;
            if (s.numComp == 2u && s.selMode == 2u) {
                readMask = (uint8_t)(1u << (s.select1 & 3u));
            } else if (s.numComp == 2u && s.selMode == 1u) {
                for (uint8_t lane = 0; lane < 4u; lane++) {
                    if ((srcLaneMask & (1u << lane)) != 0u) {
                        const uint8_t comp = (uint8_t)((s.swizzle >> (lane * 2u)) & 3u);
                        readMask |= (uint8_t)(1u << comp);
                    }
                }
            } else {
                readMask = 0xFu;  // conservative fallback
            }
            if (reg == rA && (readMask & liveA) != 0u) return false;
            if (reg == rB && (readMask & liveB) != 0u) return false;
        }

        // 2. Kill lanes unconditionally overwritten by each dst (only outside conditional branches).
        for (uint32_t d = 0; branchDepth == 0u && d < (uint32_t)numDests; d++) {
            const Sm4Operand& dst = ops[d];
            if (dst.type != 0u || dst.indexDim != 1u || dst.numComp != 2u || dst.selMode != 0u) continue;
            if (dst.index[0] == rA) liveA &= (uint8_t)(~dst.mask);
            if (dst.index[0] == rB) liveB &= (uint8_t)(~dst.mask);
            if ((liveA | liveB) == 0u) return true;
        }

        // 3. Track forward conditional branch depth (never kills inside if/else).
        if (op == 0x1Fu) {
            branchDepth++;
        } else if (op == 0x15u) {
            if (branchDepth == 0u) return false;
            branchDepth--;
        } else if (op == 0x12u) {
            if (branchDepth == 0u) return false;
        }

        pos += ilen;
    }
    return false;  // reached end of stream without RET while unwritten lanes were still live
}

}  // namespace detail

// Captured register/operand binding of one matched 15-instruction Microsoft BoostSDRLuminance block.
struct MsBoostSdrMatch {
    uint32_t startDword    = 0;   // DWORD offset of instruction [0] inside SHDR/SHEX chunk data
    uint32_t endDword      = 0;   // DWORD offset immediately after instruction [14]
    uint32_t rA            = 0;   // local temp register A (rA != rB)
    uint32_t rB            = 0;   // local temp register B
    uint32_t inWWords[6]   = {};  // raw operand DWORDs for <inW>
    uint32_t inWCount      = 0;
    uint32_t inRgbWords[6] = {};  // raw operand DWORDs for <inRgb>
    uint32_t inRgbCount    = 0;
    uint8_t  inWType       = 0;
    uint32_t inWReg        = 0;
    uint8_t  inRgbType     = 0;
    uint32_t inRgbReg      = 0;
    uint32_t outWToken     = 0;
    uint32_t outWReg       = 0;
    uint8_t  outWType      = 0;
    uint32_t outRgbToken   = 0;
    uint32_t outRgbReg     = 0;
    uint8_t  outRgbType    = 0;
    uint32_t cbSlot        = 0;
    uint32_t cbReg         = 0;
    uint8_t  cbComp        = 0;   // 0=x, 1=y, 2=z, 3=w
};

// Fast prefilter for linked SM4/SM5 pixel shaders that may contain Microsoft's BoostSDRLuminance.
// Validates container bounds, SHDR/SHEX header, pixel shader type (0), SM4/SM5 major version, and
// scans for both signature float32 literals: 0.8339f (0x3F557A78) and -1.5787f (0xBFCA12D7).
// Note: our rewritten Gamma 2.2 PS contains +1.5787f (0x3FCA12D7) rather than -1.5787f, so it is
// also automatically fast-rejected (idempotent).
inline bool MayContainMsBoostSdrPs(const uint8_t* dxbc, size_t len) {
    if (!dxbc || len < 64u || len > kBoostSdrMaxPsBytes) return false;
    DxbcContainerInfo cont{};
    detail::ShaderChunkView shdr{};
    if (!detail::FindUniqueShaderChunk(dxbc, len, kBoostSdrMaxPsBytes, true, &cont, &shdr))
        return false;
    if (cont.totalSize < 64u) return false;

    const uint8_t* sd = dxbc + shdr.dataOff;
    bool hasPos08339 = false;
    bool hasNeg15787 = false;
    for (uint32_t i = 2u; i < shdr.totalDwords; i++) {
        const uint32_t w = ReadU32LE(sd + (size_t)i * 4u);
        if (w == kMsBoostBitsPos08339) {
            hasPos08339 = true;
            if (hasNeg15787) return true;
        } else if (w == kMsBoostBitsNeg15787) {
            hasNeg15787 = true;
            if (hasPos08339) return true;
        }
    }
    return false;
}

// Exact 15-instruction SM4/SM5 matcher for Microsoft's inlined BoostSDRLuminance block starting
// at DWORD offset `startPos` inside `shdrData[0 .. totalDwords * 4)`.
inline bool MatchMsBoostSdrBlock(const uint8_t* shdrData, uint32_t totalDwords,
                                 uint32_t startPos, MsBoostSdrMatch* out) {
    if (!shdrData || !out || startPos < 2u || startPos >= totalDwords) return false;
    using namespace detail;

    Sm4Operand ops[4];
    uint32_t pos = startPos;
    uint32_t nextPos = 0u;
    MsBoostSdrMatch m{};
    m.startDword = startPos;

    // [00] mov_sat rA.w, <inW>
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x36u, 0x00002000u, 2u, ops, &nextPos))
        return false;
    if (ops[0].hasExt || ops[0].type != 0u || ops[0].indexDim != 1u ||
        ops[0].numComp != 2u || ops[0].selMode != 0u || ops[0].mask != 0x8u ||
        ((ops[0].token >> 8) & 0xFu) != 0u)
        return false;
    const uint32_t rA = ops[0].index[0];
    if (!IsValidInWOperand(ops[1])) return false;
    m.rA = rA;
    m.inWCount = ops[1].dwordCount;
    m.inWType  = ops[1].type;
    m.inWReg   = (ops[1].indexDim >= 1u) ? ops[1].index[0] : 0u;
    for (uint32_t k = 0; k < m.inWCount; k++)
        m.inWWords[k] = ReadShdrDword(shdrData, pos + ops[1].offset + k);
    pos = nextPos;

    // [01] lt rB.x, l(0.0), rA.w
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x31u, 0u, 3u, ops, &nextPos))
        return false;
    if (ops[0].hasExt || ops[0].type != 0u || ops[0].indexDim != 1u ||
        ops[0].numComp != 2u || ops[0].selMode != 0u || ops[0].mask != 0x1u ||
        ((ops[0].token >> 8) & 0xFu) != 0u)
        return false;
    const uint32_t rB = ops[0].index[0];
    if (rA == rB) return false;
    if (!IsImmScalar(ops[1], kMsBoostBitsZero)) return false;
    if (!IsTempSrcSelect1(ops[2], rA, 3u, false)) return false;
    m.rB = rB;
    pos = nextPos;

    // [02] div rA.xyz, <inRgb>, rA.wwww
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x0Eu, 0u, 3u, ops, &nextPos))
        return false;
    if (!IsTempDstMask(ops[0], rA, 0x7u)) return false;
    if (!IsValidInRgbOperand(ops[1], rA, rB)) return false;
    if (!IsTempSrcSwizzle(ops[2], rA, 0x7u, 3u, 3u, 3u, 3u)) return false;
    m.inRgbCount = ops[1].dwordCount;
    m.inRgbType  = ops[1].type;
    m.inRgbReg   = (ops[1].indexDim >= 1u) ? ops[1].index[0] : 0u;
    for (uint32_t k = 0; k < m.inRgbCount; k++)
        m.inRgbWords[k] = ReadShdrDword(shdrData, pos + ops[1].offset + k);
    pos = nextPos;

    // [03] and rA.xyzw, rA.xyzw, rB.xxxx
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x01u, 0u, 3u, ops, &nextPos))
        return false;
    if (!IsTempDstMask(ops[0], rA, 0xFu)) return false;
    if (!IsTempSrcSwizzle(ops[1], rA, 0xFu, 0u, 1u, 2u, 3u)) return false;
    if (!IsTempSrcSwizzle(ops[2], rB, 0xFu, 0u, 0u, 0u, 0u)) return false;
    pos = nextPos;

    // [04] dp3 rB.x, rA.xzyx, l(0.25, 0.25, 0.50, 0.0)
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x10u, 0u, 3u, ops, &nextPos))
        return false;
    if (!IsTempDstMask(ops[0], rB, 0x1u)) return false;
    if (!IsTempSrcSwizzle(ops[1], rA, 0x7u, 0u, 2u, 1u, 0u)) return false;
    if (!IsImmVec4(ops[2], kMsBoostBitsQuarter, kMsBoostBitsQuarter, kMsBoostBitsHalf, kMsBoostBitsZero))
        return false;
    pos = nextPos;

    // [05] mul rB.y, rB.x, l(-1.5787)
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x38u, 0u, 3u, ops, &nextPos))
        return false;
    if (!IsTempDstMask(ops[0], rB, 0x2u)) return false;
    if (!IsTempSrcSelect1(ops[1], rB, 0u, false)) return false;
    if (!IsImmScalar(ops[2], kMsBoostBitsNeg15787)) return false;
    pos = nextPos;

    // [06] mad rB.x, rB.x, l(0.0256), l(-0.1020)
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x32u, 0u, 4u, ops, &nextPos))
        return false;
    if (!IsTempDstMask(ops[0], rB, 0x1u)) return false;
    if (!IsTempSrcSelect1(ops[1], rB, 0u, false)) return false;
    if (!IsImmScalar(ops[2], kMsBoostBitsPos00256)) return false;
    if (!IsImmScalar(ops[3], kMsBoostBitsNeg01020)) return false;
    pos = nextPos;

    // [07] mad rB.x, rB.x, rA.w, rB.y
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x32u, 0u, 4u, ops, &nextPos))
        return false;
    if (!IsTempDstMask(ops[0], rB, 0x1u)) return false;
    if (!IsTempSrcSelect1(ops[1], rB, 0u, false)) return false;
    if (!IsTempSrcSelect1(ops[2], rA, 3u, false)) return false;
    if (!IsTempSrcSelect1(ops[3], rB, 1u, false)) return false;
    pos = nextPos;

    // [08] add rB.x, rB.x, l(0.8339)
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x00u, 0u, 3u, ops, &nextPos))
        return false;
    if (!IsTempDstMask(ops[0], rB, 0x1u)) return false;
    if (!IsTempSrcSelect1(ops[1], rB, 0u, false)) return false;
    if (!IsImmScalar(ops[2], kMsBoostBitsPos08339)) return false;
    pos = nextPos;

    // [09] add rB.y, -rA.w, l(1.0)
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x00u, 0u, 3u, ops, &nextPos))
        return false;
    if (!IsTempDstMask(ops[0], rB, 0x2u)) return false;
    if (!IsTempSrcSelect1(ops[1], rA, 3u, true)) return false;
    if (!IsImmScalar(ops[2], kMsBoostBitsOne)) return false;
    pos = nextPos;

    // [10] mul rB.y, rA.w, rB.y
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x38u, 0u, 3u, ops, &nextPos))
        return false;
    if (!IsTempDstMask(ops[0], rB, 0x2u)) return false;
    if (!IsTempSrcSelect1(ops[1], rA, 3u, false)) return false;
    if (!IsTempSrcSelect1(ops[2], rB, 1u, false)) return false;
    pos = nextPos;

    // [11] mad_sat rA.w, rB.y, rB.x, rA.w
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x32u, 0x00002000u, 4u, ops, &nextPos))
        return false;
    if (!IsTempDstMask(ops[0], rA, 0x8u)) return false;
    if (!IsTempSrcSelect1(ops[1], rB, 1u, false)) return false;
    if (!IsTempSrcSelect1(ops[2], rB, 0u, false)) return false;
    if (!IsTempSrcSelect1(ops[3], rA, 3u, false)) return false;
    pos = nextPos;

    // [12] mul rA.xyz, rA.wwww, rA.xyzx
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x38u, 0u, 3u, ops, &nextPos))
        return false;
    if (!IsTempDstMask(ops[0], rA, 0x7u)) return false;
    if (!IsTempSrcSwizzle(ops[1], rA, 0x7u, 3u, 3u, 3u, 3u)) return false;
    if (!IsTempSrcSwizzle(ops[2], rA, 0x7u, 0u, 1u, 2u, 0u)) return false;
    pos = nextPos;

    // [13] mov <outW>, rA.w
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x36u, 0u, 2u, ops, &nextPos))
        return false;
    if (ops[0].hasExt || (ops[0].type != 0u && ops[0].type != 2u) ||
        ops[0].indexDim != 1u || ops[0].numComp != 2u || ops[0].selMode != 0u ||
        ((ops[0].token >> 8) & 0xFu) != 0u)
        return false;
    const uint8_t outWMask = ops[0].mask;
    if (outWMask != 0x1u && outWMask != 0x2u && outWMask != 0x4u && outWMask != 0x8u)
        return false;
    // outW must not clobber rA.xyz before [14] reads rA.xyzx.
    if (ops[0].type == 0u && ops[0].index[0] == rA && (outWMask & 0x7u) != 0u)
        return false;
    if (!IsTempSrcSelect1(ops[1], rA, 3u, false)) return false;
    m.outWToken = ops[0].token;
    m.outWReg   = ops[0].index[0];
    m.outWType  = ops[0].type;
    pos = nextPos;

    // [14] mul <outRgb>, rA.xyzx, cbSlot[cbReg].xxxx (or any broadcast scalar component)
    if (!ParseFixedInst(shdrData, totalDwords, pos, 0x38u, 0u, 3u, ops, &nextPos))
        return false;
    if (ops[0].hasExt || (ops[0].type != 0u && ops[0].type != 2u) ||
        ops[0].indexDim != 1u || ops[0].numComp != 2u || ops[0].selMode != 0u ||
        ops[0].mask != 0x7u || ((ops[0].token >> 8) & 0xFu) != 0u)
        return false;
    // outRgb must not overlap outW.
    if (ops[0].type == m.outWType && ops[0].index[0] == m.outWReg && (outWMask & 0x7u) != 0u)
        return false;
    if (!IsTempSrcSwizzle(ops[1], rA, 0x7u, 0u, 1u, 2u, 0u)) return false;
    if (ops[2].hasExt || ops[2].type != 8u || ops[2].indexDim != 2u ||
        ops[2].numComp != 2u || ops[2].selMode != 1u)
        return false;
    const uint8_t cbC0 = (uint8_t)((ops[2].swizzle >> 0) & 3u);
    const uint8_t cbC1 = (uint8_t)((ops[2].swizzle >> 2) & 3u);
    const uint8_t cbC2 = (uint8_t)((ops[2].swizzle >> 4) & 3u);
    if (cbC0 != cbC1 || cbC1 != cbC2) return false;
    if (ops[2].index[0] >= 15u || ops[2].index[1] >= 4096u) return false;

    m.outRgbToken = ops[0].token;
    m.outRgbReg   = ops[0].index[0];
    m.outRgbType  = ops[0].type;
    m.cbSlot      = ops[2].index[0];
    m.cbReg       = ops[2].index[1];
    m.cbComp      = cbC0;
    m.endDword    = nextPos;
    *out = m;
    return true;
}

inline bool MatchMsBoostSdrBlock(const uint32_t* words, uint32_t totalDwords,
                                 uint32_t startPos, MsBoostSdrMatch* out) {
    return MatchMsBoostSdrBlock(reinterpret_cast<const uint8_t*>(words), totalDwords, startPos, out);
}

// Confirm whether a linked SM4/SM5 pixel shader contains at least one exact 15-instruction
// Microsoft BoostSDRLuminance block (fast-filtered by MayContainMsBoostSdrPs).
inline bool HasMsBoostSdrPsBlock(const uint8_t* psDxbc, size_t psSize) {
    if (!MayContainMsBoostSdrPs(psDxbc, psSize)) return false;
    DxbcContainerInfo cont{};
    detail::ShaderChunkView shdr{};
    if (!detail::FindUniqueShaderChunk(psDxbc, psSize, kBoostSdrMaxPsBytes, true, &cont, &shdr))
        return false;

    const uint8_t* sd = psDxbc + shdr.dataOff;
    uint32_t pos = 2u;
    while (pos < shdr.totalDwords) {
        const uint32_t tok = detail::ReadShdrDword(sd, pos);
        const uint32_t op = tok & 0x7FFu;
        if (op == 0x35u) {  // D3D10_SB_OPCODE_CUSTOMDATA
            if (pos + 1u >= shdr.totalDwords) return false;
            const uint32_t clen = detail::ReadShdrDword(sd, pos + 1u);
            if (clen < 2u || clen > shdr.totalDwords - pos) return false;
            pos += clen;
            continue;
        }
        const uint32_t ilen = (tok >> 24) & 0x7Fu;
        if (ilen == 0u || ilen > shdr.totalDwords - pos) return false;

        MsBoostSdrMatch m{};
        if (MatchMsBoostSdrBlock(sd, shdr.totalDwords, pos, &m)) return true;
        pos += ilen;
    }
    return false;
}

// Surgically rewrite every matched Microsoft BoostSDRLuminance block inside a linked SM4/SM5 pixel
// shader DXBC container (`psDxbc`) using the relocated body extracted from `replLibfDxbc`
// (`g_boostSdrGamma22LibfBytecode`), preserving all other chunks and recomputing the DXBC checksum.
// Two-pass API: call with `dst == nullptr` to query `*outSize` (and optional `*outMatchCount`),
// then allocate and call again with `dst != nullptr` and `dstCap >= *outSize`.
// Returns false on any malformed input, unsupported shader structure, or zero matches.
inline bool RewriteLinkedBoostSdrPsIntoBuffer(const uint8_t* psDxbc, size_t psSize,
                                              const uint8_t* replLibfDxbc, size_t replLibfSize,
                                              uint8_t* dst, size_t dstCap, size_t* outSize,
                                              uint32_t* outMatchCount = nullptr) {
    if (outSize) *outSize = 0u;
    if (outMatchCount) *outMatchCount = 0u;
    if (!psDxbc || !replLibfDxbc || !outSize) return false;
    if (!MayContainMsBoostSdrPs(psDxbc, psSize)) return false;

    detail::BoostSdrTemplateInfo tmpl{};
    if (!detail::ExtractBoostSdrTemplate(replLibfDxbc, replLibfSize, &tmpl)) return false;

    DxbcContainerInfo cont{};
    detail::ShaderChunkView shdr{};
    if (!detail::FindUniqueShaderChunk(psDxbc, psSize, kBoostSdrMaxPsBytes, true, &cont, &shdr))
        return false;

    const uint8_t* sd = psDxbc + shdr.dataOff;
    const uint32_t origTotalDw = shdr.totalDwords;

    uint32_t dclTempsCount = 0u;
    uint32_t dclTempsPos   = 0u;
    uint32_t origTemps     = 0u;
    MsBoostSdrMatch matches[kBoostSdrMaxMatches];
    uint32_t matchCount = 0u;

    uint32_t pos = 2u;
    while (pos < origTotalDw) {
        const uint32_t tok = detail::ReadShdrDword(sd, pos);
        const uint32_t op = tok & 0x7FFu;
        if (op == 0x35u) {  // D3D10_SB_OPCODE_CUSTOMDATA
            if (pos + 1u >= origTotalDw) return false;
            const uint32_t clen = detail::ReadShdrDword(sd, pos + 1u);
            if (clen < 2u || clen > origTotalDw - pos) return false;
            pos += clen;
            continue;
        }
        const uint32_t ilen = (tok >> 24) & 0x7Fu;
        if (ilen == 0u || ilen > origTotalDw - pos) return false;

        if (op == 0x68u) {  // DCL_TEMPS
            if (ilen != 2u || (tok & 0x80FFF800u) != 0u) return false;
            dclTempsPos = pos;
            origTemps = detail::ReadShdrDword(sd, pos + 1u);
            dclTempsCount++;
            pos += 2u;
            continue;
        }

        MsBoostSdrMatch m{};
        if (MatchMsBoostSdrBlock(sd, origTotalDw, pos, &m)) {
            if (matchCount >= kBoostSdrMaxMatches) return false;
            matches[matchCount++] = m;
            pos = m.endDword;
            continue;
        }

        pos += ilen;
    }

    if (matchCount == 0u || dclTempsCount != 1u) return false;
    if (dclTempsPos + 2u > matches[0].startDword) return false;
    if (origTemps < 2u || origTemps > kBoostSdrMaxTemps) return false;
    if (origTemps + tmpl.tmplTemps + 2u > kBoostSdrMaxTemps) return false;

    // Validate all matched temp indices against origTemps and compute exact new SHDR/SHEX size.
    size_t removedDw = 0u;
    size_t addedDw   = 0u;
    for (uint32_t i = 0; i < matchCount; i++) {
        const MsBoostSdrMatch& m = matches[i];
        if (m.rA >= origTemps || m.rB >= origTemps) return false;
        if (m.inWType == 0u && m.inWReg >= origTemps) return false;
        if (m.inRgbType == 0u && m.inRgbReg >= origTemps) return false;
        if (m.outWType == 0u && m.outWReg >= origTemps) return false;
        if (m.outRgbType == 0u && m.outRgbReg >= origTemps) return false;
        if (m.endDword <= m.startDword) return false;

        // M4: ensure no subsequent instruction reads any lane of rA.xyzw / rB.xy whose write
        // was removed (lanes written by our epilogue <outW>/<outRgb> remain legitimately written).
        uint8_t unwrittenA = 0xFu;
        uint8_t unwrittenB = 0x3u;
        if (m.outWType == 0u && m.outWReg == m.rA) unwrittenA &= (uint8_t)(~((m.outWToken >> 4) & 0xFu));
        if (m.outWType == 0u && m.outWReg == m.rB) unwrittenB &= (uint8_t)(~((m.outWToken >> 4) & 0xFu));
        if (m.outRgbType == 0u && m.outRgbReg == m.rA) unwrittenA &= (uint8_t)(~((m.outRgbToken >> 4) & 0xFu));
        if (m.outRgbType == 0u && m.outRgbReg == m.rB) unwrittenB &= (uint8_t)(~((m.outRgbToken >> 4) & 0xFu));
        if (!detail::AreTempLanesDeadAfterBlock(sd, origTotalDw, m.endDword, m.rA, m.rB, unwrittenA, unwrittenB))
            return false;

        removedDw += (size_t)(m.endDword - m.startDword);
        // Prologue: mov rIn.xyz, <inRgb> (3 + inRgbCount) + mov rIn.w, <inW> (3 + inWCount)
        // Body: tmpl.bodyDwords
        // Epilogue: mov <outW>, rOut.w (5) + mov <outRgb>, rOut.xyzx (5)
        addedDw += 16u + (size_t)m.inRgbCount + (size_t)m.inWCount + (size_t)tmpl.bodyDwords;
    }
    if (removedDw > (size_t)origTotalDw) return false;
    const size_t newShdrDwordsSz = (size_t)origTotalDw - removedDw + addedDw;
    if (newShdrDwordsSz < 2u || newShdrDwordsSz > (kBoostSdrMaxPsBytes / 4u)) return false;
    const uint32_t newShdrDwords = (uint32_t)newShdrDwordsSz;
    const size_t newShdrBytes = (size_t)newShdrDwords * 4u;

    size_t needed = cont.headerBytes;
    for (size_t i = 0; i < cont.numChunks; i++) {
        const size_t off = ReadU32LE(psDxbc + 32u + i * 4u);
        const size_t csz = ReadU32LE(psDxbc + off + 4u);
        const size_t useSz = (i == shdr.chunkIdx) ? newShdrBytes : csz;
        if (useSz > (8u << 20) || needed > (8u << 20) - (8u + useSz)) return false;
        needed += 8u + useSz;
    }

    *outSize = needed;
    if (outMatchCount) *outMatchCount = matchCount;
    if (!dst) return true;
    if (dstCap < needed) return false;

    const uint32_t baseTemp = origTemps;
    const uint32_t rIn      = origTemps + tmpl.tmplTemps;
    const uint32_t rOut     = origTemps + tmpl.tmplTemps + 1u;
    const uint32_t newTemps = origTemps + tmpl.tmplTemps + 2u;

    memcpy(dst, "DXBC", 4);
    memset(dst + 4, 0, 16);
    WriteU32LE(dst + 20u, ReadU32LE(psDxbc + 20u));  // DXBC version (1)
    WriteU32LE(dst + 24u, (uint32_t)needed);
    WriteU32LE(dst + 28u, (uint32_t)cont.numChunks);

    size_t cursor = cont.headerBytes;
    for (size_t i = 0; i < cont.numChunks; i++) {
        const size_t origOff = ReadU32LE(psDxbc + 32u + i * 4u);
        const uint32_t origSz = ReadU32LE(psDxbc + origOff + 4u);
        WriteU32LE(dst + 32u + i * 4u, (uint32_t)cursor);
        memcpy(dst + cursor, psDxbc + origOff, 4);  // preserve exact chunk tag (SHDR/SHEX/RDEF/...)

        if (i != shdr.chunkIdx) {
            WriteU32LE(dst + cursor + 4u, origSz);
            if (origSz > 0u) memcpy(dst + cursor + 8u, psDxbc + origOff + 8u, origSz);
            cursor += 8u + origSz;
            continue;
        }

        WriteU32LE(dst + cursor + 4u, (uint32_t)newShdrBytes);
        uint8_t* outShdr = dst + cursor + 8u;
        uint32_t outDw = 0u;
        auto emitDw = [&](uint32_t w) {
            WriteU32LE(outShdr + (size_t)outDw * 4u, w);
            outDw++;
        };

        emitDw(shdr.version);
        emitDw(newShdrDwords);

        uint32_t srcDw = 2u;
        for (uint32_t mi = 0; mi < matchCount; mi++) {
            const MsBoostSdrMatch& m = matches[mi];
            // Copy untouched prefix before match `mi` (patching DCL_TEMPS count on the way).
            while (srcDw < m.startDword) {
                uint32_t w = detail::ReadShdrDword(sd, srcDw);
                if (srcDw == dclTempsPos + 1u) w = newTemps;
                emitDw(w);
                srcDw++;
            }

            // 1. Prologue: mov rIn.xyz, <inRgb>
            emitDw(((3u + m.inRgbCount) << 24) | 0x36u);
            emitDw(0x00100072u);  // TEMP, MASK .xyz, 1D imm32
            emitDw(rIn);
            for (uint32_t k = 0; k < m.inRgbCount; k++) emitDw(m.inRgbWords[k]);

            // 2. Prologue: mov rIn.w, <inW>
            emitDw(((3u + m.inWCount) << 24) | 0x36u);
            emitDw(0x00100082u);  // TEMP, MASK .w, 1D imm32
            emitDw(rIn);
            for (uint32_t k = 0; k < m.inWCount; k++) emitDw(m.inWWords[k]);

            // 3. Relocated straight-line template body
            const uint32_t cbBroadcastSwiz =
                (uint32_t)m.cbComp | ((uint32_t)m.cbComp << 2) |
                ((uint32_t)m.cbComp << 4) | ((uint32_t)m.cbComp << 6);
            uint32_t tPos = tmpl.bodyStartDw;
            while (tPos < tmpl.bodyEndDw) {
                const uint32_t instTok = detail::ReadShdrDword(tmpl.shdrData, tPos);
                const uint32_t instOp  = instTok & 0x7FFu;
                const uint32_t instLen = (instTok >> 24) & 0x7Fu;
                const uint32_t numOps  = detail::StraightLineAluOperandCount(instOp);
                emitDw(instTok);

                uint32_t cur = 1u;
                for (uint32_t oi = 0; oi < numOps; oi++) {
                    detail::Sm4Operand operand{};
                    if (!detail::ParseSm4Operand(tmpl.shdrData, tPos, instLen, cur, &operand))
                        return false;
                    const uint32_t extWords = operand.hasExt ? 1u : 0u;
                    switch (operand.type) {
                    case 0u:  // TEMP rK -> r(baseTemp + K)
                        emitDw(operand.token);
                        if (extWords) emitDw(detail::ReadShdrDword(tmpl.shdrData, tPos + operand.offset + 1u));
                        emitDw(baseTemp + operand.index[0]);
                        break;
                    case 1u:  // INPUT v0 -> TEMP rIn
                        emitDw(operand.token & ~0x000FF000u);
                        if (extWords) emitDw(detail::ReadShdrDword(tmpl.shdrData, tPos + operand.offset + 1u));
                        emitDw(rIn);
                        break;
                    case 2u:  // OUTPUT o0 -> TEMP rOut
                        emitDw(operand.token & ~0x000FF000u);
                        if (extWords) emitDw(detail::ReadShdrDword(tmpl.shdrData, tPos + operand.offset + 1u));
                        emitDw(rOut);
                        break;
                    case 4u:  // IMMEDIATE32 verbatim
                        for (uint32_t k = 0; k < operand.dwordCount; k++)
                            emitDw(detail::ReadShdrDword(tmpl.shdrData, tPos + operand.offset + k));
                        break;
                    case 8u:  // CONSTANT_BUFFER cb2[0].xxxx -> cbSlot[cbReg].<c><c><c><c>
                        emitDw((operand.token & ~0x00000FF0u) | (cbBroadcastSwiz << 4));
                        emitDw(m.cbSlot);
                        emitDw(m.cbReg);
                        break;
                    default:
                        return false;
                    }
                    cur += operand.dwordCount;
                }
                tPos += instLen;
            }

            // 4. Epilogue: mov <outW>, rOut.w
            emitDw((5u << 24) | 0x36u);
            emitDw(m.outWToken);
            emitDw(m.outWReg);
            emitDw(0x0010003Au);  // TEMP, SELECT_1 .w, 1D imm32
            emitDw(rOut);

            // 5. Epilogue: mov <outRgb>, rOut.xyzx
            emitDw((5u << 24) | 0x36u);
            emitDw(m.outRgbToken);
            emitDw(m.outRgbReg);
            emitDw(0x00100246u);  // TEMP, SWIZZLE .xyzx, 1D imm32
            emitDw(rOut);

            srcDw = m.endDword;
        }

        // Copy untouched suffix after final match.
        while (srcDw < origTotalDw) {
            emitDw(detail::ReadShdrDword(sd, srcDw));
            srcDw++;
        }
        if (outDw != newShdrDwords) return false;
        cursor += 8u + newShdrBytes;
    }

    if (cursor != needed) return false;
    uint8_t hash[16] = {};
    if (!ComputeDxbcChecksum(dst, needed, hash)) return false;
    memcpy(dst + 4, hash, 16);
    return true;
}

}  // namespace dwm_dxbc
